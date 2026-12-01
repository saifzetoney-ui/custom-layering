// xbox-compat.exe: inspection and run tools over the layer. Port of src/main.rs.
#include "core/d3d12_translate.h"
#include "core/loader.h"
#include "core/text.h"
#include "core/tls.h"
#include "core/xrefs.h"
#include "core/shader.h"
#include "shader/bindings.h"
#include "shader/dxc.h"
#include "shader/hlsl.h"
#include "shader/ir.h"
#include "shader/rdna2.h"

#include <windows.h>

#include <fcntl.h>
#include <io.h>

#include <filesystem>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <bit>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

void inspect(const std::filesystem::path& path, bool show_symbols) {
    xc::pe::FileSource file(path.wstring());
    const xc::pe::Image image = xc::pe::read(file);
    const char* architecture = image.machine == 0x8664   ? "x86-64"
                               : image.machine == 0x014c ? "x86"
                               : image.machine == 0xaa64 ? "ARM64"
                                                         : "unknown";
    xc::println("File: {}", xc::narrow(path.wstring()));
    xc::println("Architecture: {} (0x{:04x})", architecture, image.machine);
    xc::println("Format: {}", image.is_pe32_plus ? "PE32+" : "PE32");
    xc::println("Entry point RVA: 0x{:x}", image.entry);
    xc::println("Image size: {} bytes", image.image_size);
    xc::println("Preferred image base: 0x{:x}", image.image_base);
    xc::println("Headers: {} bytes", image.headers_size);
    if (image.relocations)
        xc::println("Base relocations: RVA 0x{:x}, {} bytes", image.relocations->first, image.relocations->second);
    xc::println("Sections ({}):", image.sections.size());
    for (const auto& section : image.sections)
        xc::println("  \"{}\" RVA 0x{:08x}, {} bytes in memory, {} bytes on disk", section.name,
                    section.address, section.virtual_size, section.raw_size);
    std::size_t symbols = 0;
    for (const auto& library : image.imports) symbols += library.symbols.size();
    xc::println("Static imports ({} symbols across {} libraries):", symbols, image.imports.size());
    for (const auto& library : image.imports) {
        xc::println("  {} ({})", library.name, library.symbols.size());
        if (!show_symbols) continue;
        xc::println("    Import tables: lookup RVA 0x{:x}, address RVA 0x{:x}", library.lookup_table,
                    library.address_table);
        for (const auto& symbol : library.symbols) xc::println("    {}", xc::pe::symbol_text(symbol));
    }
}

// Runs the game in a launcher process with no TLS of its own, so the game
// image gets TLS index 0, and waits for it.
int game_run(const std::filesystem::path& path) {
    const std::filesystem::path folder = xc::tls::module_folder();
    const std::filesystem::path layer = folder / L"xbox_compat_layer.dll";
    const std::filesystem::path launcher = folder / L"xbox_compat_launcher.exe";
    if (!std::filesystem::exists(layer)) xc::fail(xc::narrow(layer.wstring()) + " is missing; build the library");
    const std::filesystem::path run_dir = folder / L"game-run";
    SetEnvironmentVariableW(L"XBOX_COMPAT_LAYER", layer.c_str());
    SetEnvironmentVariableW(L"XBOX_COMPAT_GAME", std::filesystem::absolute(path).c_str());
    SetEnvironmentVariableW(L"XBOX_COMPAT_RUN_DIR", run_dir.c_str());

    std::wstring command = L"\"" + launcher.wstring() + L"\"";
    STARTUPINFOW startup{sizeof startup};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup,
                        &process))
        xc::fail_last_error("Game run failed");
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (code == 0) return 0;
    xc::eprintln("Game process exited with 0x{:08x}", code);
    return 1;
}

// Decodes and lifts every dumped native program in a folder (.dxil parts, or
// bare .bin programs taken as wave64) and reports how much of the corpus the
// RDNA2 decoder and the SSA lift cover, and which instructions it uses.
int shader_stats(const std::filesystem::path& folder) {
    namespace r = xc::shader::rdna2;
    std::map<std::pair<int, std::uint32_t>, std::pair<std::uint64_t, std::uint64_t>> usage;  // (enc, op) -> (count, programs)
    std::uint64_t programs = 0, clean = 0, instructions = 0, invalid = 0, bytes = 0;
    std::uint64_t blocks = 0, phis = 0, values = 0, verify_failures = 0;
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> stages;  // stage -> (programs, lifted)
    std::map<std::string, std::pair<std::uint64_t, std::string>> errors;    // lift error -> (programs, example)
    std::string first_verify;
    std::map<std::uint16_t, std::pair<std::uint64_t, std::string>> stray;  // unexpected CS entry register -> (programs, example)
    std::map<std::string, std::pair<std::uint64_t, std::string>> bindings, unresolved;
    std::vector<xc::shader::Program> found;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        const auto extension = entry.path().extension();
        if (extension != L".bin" && extension != L".dxil") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        found.clear();
        if (extension == L".dxil") {
            if (const char* error = xc::shader::native_programs(raw, found)) {
                xc::eprintln("{}: {}", xc::narrow(entry.path().filename().wstring()), error);
                continue;
            }
        } else {
            found.push_back({"??", 64, raw});
            const std::string name = xc::narrow(entry.path().filename().wstring());
            found.back().stage = name.starts_with("CS") ? "CS" : name.starts_with("PS") ? "PS" : name.starts_with("VS") ? "VS" : "MS";
        }
        for (const auto& program : found) {
            if (program.code.size() % 4) continue;
            std::vector<std::uint32_t> words(program.code.size() / 4);
            std::memcpy(words.data(), program.code.data(), program.code.size());
            const auto decoded = r::decode_all(words, true);
            ++programs;
            bytes += program.code.size();
            auto& stage = stages[program.stage];
            ++stage.first;
            std::uint64_t bad = 0;
            std::map<std::pair<int, std::uint32_t>, bool> seen;
            for (const auto& ins : decoded) {
                ++instructions;
                if (ins.encoding == r::Encoding::Invalid) ++bad;
                const auto key = std::pair{static_cast<int>(ins.encoding), ins.opcode};
                auto& slot = usage[key];
                ++slot.first;
                if (!seen[key]) ++slot.second, seen[key] = true;
            }
            invalid += bad;
            const bool ended = !decoded.empty() && decoded.back().encoding == r::Encoding::Sopp &&
                               decoded.back().opcode == r::kSoppEndpgm;
            if (bad == 0 && ended) ++clean;

            xc::shader::ir::Program lifted;
            xc::shader::ir::Error error;
            xc::shader::ir::Options options{.wave64 = program.wave_size == 64, .vgprs = program.vgprs};
            if (std::string_view(program.stage) == "VS") {
                if (const auto inputs = xc::shader::vs_inputs(program)) {
                    options.fetch_call = true;
                    for (const auto& input : *inputs)
                        if (input.mask)
                            options.fetch_writes.push_back({static_cast<std::uint16_t>(xc::shader::rdna2::kVgpr0 + input.vgpr),
                                                            static_cast<std::uint16_t>(std::bit_width(input.mask))});
                }
            }
            if (!xc::shader::ir::lift(words, options, lifted, error)) {
                auto& slot = errors[error.what];
                if (slot.first++ == 0)
                    slot.second = std::format("{} {} @{:#x}", xc::narrow(entry.path().filename().wstring()), program.stage, error.offset);
                continue;
            }
            if (const std::string problem = xc::shader::ir::verify(lifted); !problem.empty()) {
                if (verify_failures++ == 0) first_verify = problem;
                continue;
            }
            ++stage.second;
            // Entry registers against what the hardware sets up. For compute,
            // COMPUTE_PGM_RSRC2 (stage data +0x24) gives the user SGPR count
            // (bits 5:1), workgroup id x/y/z (bits 7-9), thread group info
            // (bit 10) and the thread id VGPRs (bits 12:11).
            if (std::string_view(program.stage) == "CS" && program.stage_data.size() >= 0x28) {
                std::uint32_t rsrc2 = 0;
                std::memcpy(&rsrc2, program.stage_data.data() + 0x24, 4);
                const std::uint32_t user = rsrc2 >> 1 & 31;
                const std::uint32_t system = (rsrc2 >> 7 & 1) + (rsrc2 >> 8 & 1) + (rsrc2 >> 9 & 1) + (rsrc2 >> 10 & 1);
                const std::uint32_t threads = (rsrc2 >> 11 & 3) + 1;
                // Inputs reached by a real read (or a phi), not only kept as an old value.
                // Scalars only: vector values merge through EXEC, so an undefined
                // old VGPR can legitimately reach lanes that never use it.
                std::vector<std::uint8_t> used(lifted.values, 0);
                for (const auto& ref : lifted.refs)
                    if (!ref.keep) used[ref.value] = 1;
                for (const auto& input : lifted.inputs) {
                    if (!used[input.value] || input.reg >= xc::shader::rdna2::kVgpr0) continue;
                    const auto reg = input.reg;
                    const bool expected = reg < user + system || reg == xc::shader::rdna2::kExec ||
                                          reg == xc::shader::rdna2::kExec + 1 ||
                                          (reg >= xc::shader::rdna2::kVgpr0 && reg < xc::shader::rdna2::kVgpr0 + threads);
                    if (!expected) {
                        auto& slot = stray[reg];
                        if (slot.first++ == 0) slot.second = xc::narrow(entry.path().filename().wstring());
                    }
                }
            }
            for (const auto& site : xc::shader::bind::resolve(lifted, program)) {
                auto& tally = bindings[std::format("{:<3} {:<15} {:<24}{}{}", program.stage, xc::shader::bind::operand_name(site.operand),
                                                   xc::shader::bind::kind_name(site.kind),
                                                   site.kind == xc::shader::bind::Kind::Table ? (site.matched ? " matched" : " UNMATCHED") : "",
                                                   site.patched ? " patched" : "")];
                ++tally.first;
                if (site.reason) {
                    auto& why = unresolved[std::format("{} {}: {}", program.stage, xc::shader::bind::operand_name(site.operand), site.reason)];
                    if (why.first++ == 0)
                        why.second = std::format("{} @{:#x}", xc::narrow(entry.path().filename().wstring()), lifted.code[site.inst].offset);
                }
            }
            blocks += lifted.blocks.size();
            for (const auto& block : lifted.blocks) phis += block.phis.size();
            values += lifted.values;
        }
    }
    xc::println("programs: {} ({} KiB), cleanly decoded to s_endpgm: {} ({:.1f}%)", programs, bytes / 1024, clean,
                programs ? 100.0 * clean / programs : 0.0);
    std::uint64_t lifted_total = 0;
    for (const auto& [stage, n] : stages) {
        xc::println("  {}: {} programs, lifted to SSA: {} ({:.1f}%)", stage, n.first, n.second, 100.0 * n.second / n.first);
        lifted_total += n.second;
    }
    xc::println("lifted: {} ({:.1f}%), blocks: {}, phis: {}, values: {}, verify failures: {}{}", lifted_total,
                programs ? 100.0 * lifted_total / programs : 0.0, blocks, phis, values, verify_failures,
                first_verify.empty() ? "" : " (first: " + first_verify + ")");
    xc::println("CS scalars read directly on entry outside COMPUTE_PGM_RSRC2's setup: {}", stray.size());
    for (const auto& [reg, n] : stray)
        xc::println("  {}{}: {} programs (e.g. {})", reg >= 256 ? "v" : reg == 128 ? "scc" : "s", reg >= 256 ? reg - 256 : reg == 128 ? 0 : reg,
                    n.first, n.second);
    xc::println("descriptor and address operands by origin:");
    for (const auto& [what, n] : bindings) xc::println("  {} {:>8}", what, n.first);
    std::vector<std::pair<std::string, std::pair<std::uint64_t, std::string>>> reasons(unresolved.begin(), unresolved.end());
    std::sort(reasons.begin(), reasons.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    for (const auto& [what, n] : reasons) xc::println("  unresolved {:>8}: {} (e.g. {})", n.first, what, n.second);
    std::vector<std::pair<std::string, std::pair<std::uint64_t, std::string>>> by_count(errors.begin(), errors.end());
    std::sort(by_count.begin(), by_count.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    for (const auto& [what, n] : by_count) xc::println("  not lifted: {:>5} programs: {} (e.g. {})", n.first, what, n.second);
    xc::println("instructions: {}, invalid: {}, distinct (encoding, opcode): {}", instructions, invalid, usage.size());
    std::vector<std::pair<std::pair<int, std::uint32_t>, std::pair<std::uint64_t, std::uint64_t>>> sorted(usage.begin(),
                                                                                                        usage.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    for (const auto& [key, counts] : sorted) {
        const auto encoding = static_cast<r::Encoding>(key.first);
        const char* name = r::mnemonic(encoding, key.second);
        xc::println("  {:<8} {:#06x} {:<28} {:>9} uses in {:>5} programs", r::encoding_name(encoding), key.second,
                    name ? name : "", counts.first, counts.second);
    }
    return 0;
}

// Prints the decoded instructions of each native program in a dumped part.
int shader_dump(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<xc::shader::Program> found;
    if (const char* error = xc::shader::native_programs(raw, found)) xc::fail(error);
    for (const auto& program : found) {
        xc::println("; {} wave{} vgprs {} ({} bytes)", program.stage, program.wave_size, program.vgprs, program.code.size());
        std::vector<std::uint32_t> words(program.code.size() / 4);
        std::memcpy(words.data(), program.code.data(), words.size() * 4);
        for (const auto& ins : xc::shader::rdna2::decode_all(words, true)) xc::println("{}", xc::shader::rdna2::to_string(ins));
        for (const auto& p : program.layout)
            xc::println("; root slot {} type {} user data {} sgprs {} table offset {} base register {}", p.slot, p.type, p.user_data,
                        p.sgprs, p.table_offset, p.base_register);
        for (const auto& u : program.used)
            xc::println("; used kind {} root {} slot {} table offset {} lower bound {} stride {} dwords {}", u.kind, u.root, u.slot,
                        u.table_offset, u.lower_bound, u.stride, u.dwords);
        xc::shader::ir::Program lifted;
        xc::shader::ir::Error error;
        xc::shader::ir::Options options{.wave64 = program.wave_size == 64, .vgprs = program.vgprs};
        if (std::string_view(program.stage) == "VS")
            if (const auto inputs = xc::shader::vs_inputs(program)) {
                options.fetch_call = true;
                for (const auto& input : *inputs)
                    if (input.mask)
                        options.fetch_writes.push_back({static_cast<std::uint16_t>(xc::shader::rdna2::kVgpr0 + input.vgpr),
                                                        static_cast<std::uint16_t>(std::bit_width(input.mask))});
            }
        if (!xc::shader::ir::lift(words, options, lifted, error)) {
            xc::println("; not lifted at {:#x}: {}", error.offset, error.what);
            continue;
        }
        static constexpr const char* kOrigins[] = {"user", "system", "const", "load", "pc", "computed", "merge"};
        for (const auto& site : xc::shader::bind::resolve(lifted, program)) {
            std::string origins;
            for (std::uint8_t k = 0; k < site.dwords; ++k) {
                const auto& s = site.sources[k];
                const auto at = s.inst != xc::shader::ir::kNone ? lifted.code[s.inst].offset : 0u;
                origins += std::format(" {}", kOrigins[static_cast<int>(s.origin)]);
                if (s.origin == xc::shader::bind::Origin::UserData) origins += std::format("[{}]", s.index);
                if (s.origin == xc::shader::bind::Origin::Constant) origins += std::format("[{:#x}]", s.constant);
                if (s.origin == xc::shader::bind::Origin::Load) origins += std::format("[{:#x}.{}]", at, s.index);
                if (s.origin == xc::shader::bind::Origin::Computed) origins += std::format("[{:#x}]", at);
            }
            xc::println("; site {:#06x} {}: {} slot {} offset {} reg {}{}{}{} |{}", lifted.code[site.inst].offset,
                        xc::shader::bind::operand_name(site.operand), xc::shader::bind::kind_name(site.kind), site.slot, site.offset,
                        site.reg, site.matched ? " matched" : "", site.patched ? " patched" : "",
                        site.reason ? std::string(" (") + site.reason + ")" : "", origins);
        }
    }
    return 0;
}

// The lift options for a dumped program (VS fetch call from its input table).
xc::shader::ir::Options lift_options(const xc::shader::Program& program) {
    xc::shader::ir::Options options{.wave64 = program.wave_size == 64, .vgprs = program.vgprs};
    if (std::string_view(program.stage) == "VS")
        if (const auto inputs = xc::shader::vs_inputs(program)) {
            options.fetch_call = true;
            for (const auto& input : *inputs)
                if (input.mask)
                    options.fetch_writes.push_back({static_cast<std::uint16_t>(xc::shader::rdna2::kVgpr0 + input.vgpr),
                                                    static_cast<std::uint16_t>(std::bit_width(input.mask))});
        }
    return options;
}

std::vector<xc::shader::Program> read_part(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<xc::shader::Program> found;
    if (const char* error = xc::shader::native_programs(raw, found)) xc::fail(error);
    return found;
}

std::vector<std::uint32_t> words_of(const xc::shader::Program& program) {
    std::vector<std::uint32_t> words(program.code.size() / 4);
    std::memcpy(words.data(), program.code.data(), words.size() * 4);
    return words;
}

// Lowers the compute program of one part to HLSL and compiles it.
int shader_hlsl(const std::filesystem::path& path, const std::filesystem::path& out) {
    for (const auto& program : read_part(path)) {
        if (std::string_view(program.stage) != "CS") continue;
        xc::shader::ir::Program lifted;
        xc::shader::ir::Error error;
        if (!xc::shader::ir::lift(words_of(program), lift_options(program), lifted, error)) xc::fail(error.what);
        xc::shader::hlsl::Output lowered;
        if (!xc::shader::hlsl::lower_compute(lifted, program, lowered))
            xc::fail(std::format("{:#x}: {}", lowered.error_offset, lowered.error));
        std::ofstream(out, std::ios::binary) << lowered.source;
        const auto compiled = xc::shader::dxc::compile(lowered.source, L"main", L"cs_6_7");
        xc::println("{}: {} bytes of HLSL; DXC {}", xc::narrow(out.wstring()), lowered.source.size(), compiled.ok ? "ok" : "failed");
        if (!compiled.messages.empty()) xc::println("{}", compiled.messages);
        return compiled.ok ? 0 : 1;
    }
    xc::fail("no compute program in the part");
}

// Lowers and compiles every compute program in a folder of dumped parts.
int shader_compile(const std::filesystem::path& folder, std::size_t limit) {
    std::vector<std::filesystem::path> parts;
    for (const auto& entry : std::filesystem::directory_iterator(folder))
        if (entry.path().extension() == L".dxil") parts.push_back(entry.path());
    std::sort(parts.begin(), parts.end());
    if (limit && parts.size() > limit) parts.resize(limit);
    struct Tally {
        std::uint64_t count = 0;
        std::string example;
    };
    std::mutex lock;
    std::map<std::string, Tally> lowering, compiling;
    std::uint64_t programs = 0, lowered_ok = 0, compiled_ok = 0;
    double total_ms = 0, worst_ms = 0;
    std::string worst;
    std::atomic<std::size_t> next{0};
    const auto failures = folder.parent_path() / L"shader-failures";
    std::filesystem::create_directories(failures);
    const auto work = [&] {
        for (std::size_t i; (i = next++) < parts.size();) {
            std::vector<xc::shader::Program> found;
            try {
                found = read_part(parts[i]);
            } catch (const std::exception&) {
                continue;
            }
            for (const auto& program : found) {
                if (std::string_view(program.stage) != "CS") continue;
                const std::string name = xc::narrow(parts[i].filename().wstring());
                xc::shader::ir::Program lifted;
                xc::shader::ir::Error error;
                xc::shader::hlsl::Output lowered;
                const bool lifted_ok = xc::shader::ir::lift(words_of(program), lift_options(program), lifted, error);
                const bool lower_ok = lifted_ok && xc::shader::hlsl::lower_compute(lifted, program, lowered);
                if (!lower_ok) {
                    std::lock_guard guard(lock);
                    ++programs;
                    auto& t = lowering[lifted_ok ? lowered.error : error.what];
                    if (t.count++ == 0) t.example = std::format("{} @{:#x}", name, lifted_ok ? lowered.error_offset : error.offset);
                    continue;
                }
                const auto start = std::chrono::steady_clock::now();
                const auto compiled = xc::shader::dxc::compile(lowered.source, L"main", L"cs_6_7");
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                std::lock_guard guard(lock);
                ++programs, ++lowered_ok;
                total_ms += ms;
                if (ms > worst_ms) worst_ms = ms, worst = name;
                if (compiled.ok) {
                    ++compiled_ok;
                    continue;
                }
                // The first error line, without its source position.
                std::string first = compiled.messages.substr(0, compiled.messages.find('\n'));
                if (const auto at = first.find("error:"); at != std::string::npos) first = first.substr(at);
                auto& t = compiling[first];
                if (t.count++ == 0) {
                    t.example = name;
                    std::ofstream(failures / (name + ".hlsl"), std::ios::binary) << lowered.source;
                    std::ofstream(failures / (name + ".txt"), std::ios::binary) << compiled.messages;
                }
            }
        }
    };
    // DXC recurses deeply on large generated functions: give each worker a
    // 256 MiB stack reservation rather than std::thread's 1 MiB.
    const unsigned count = std::max(1u, std::thread::hardware_concurrency());
    std::vector<HANDLE> threads;
    using Work = std::remove_const_t<decltype(work)>;
    for (unsigned t = 0; t < count; ++t)
        threads.push_back(CreateThread(nullptr, 256u << 20,
                                       [](void* arg) -> DWORD {
                                           (*static_cast<const Work*>(arg))();
                                           return 0;
                                       },
                                       const_cast<Work*>(&work), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    WaitForMultipleObjects(static_cast<DWORD>(threads.size()), threads.data(), TRUE, INFINITE);
    for (HANDLE t : threads) CloseHandle(t);
    xc::println("DXC: {}", xc::narrow(xc::shader::dxc::folder().wstring()));
    xc::println("compute programs: {}, lowered: {} ({:.1f}%), compiled: {} ({:.1f}%)", programs, lowered_ok,
                programs ? 100.0 * lowered_ok / programs : 0.0, compiled_ok, programs ? 100.0 * compiled_ok / programs : 0.0);
    xc::println("compile time: {:.1f} s total across {} threads, {:.0f} ms mean, {:.0f} ms worst ({})", total_ms / 1000, count,
                lowered_ok ? total_ms / lowered_ok : 0.0, worst_ms, worst);
    const auto report = [](const char* what, const std::map<std::string, Tally>& tallies) {
        std::vector<std::pair<std::string, Tally>> sorted(tallies.begin(), tallies.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
        for (const auto& [why, t] : sorted) xc::println("  {} {:>5}: {} (e.g. {})", what, t.count, why, t.example);
    };
    report("not lowered", lowering);
    report("DXC failed ", compiling);
    return 0;
}

// Fills the layer's translation cache from a folder of dumped parts, in parallel.
int shader_cache(const std::filesystem::path& folder, const std::filesystem::path& cache) {
    std::vector<std::filesystem::path> parts;
    for (const auto& entry : std::filesystem::directory_iterator(folder))
        if (entry.path().extension() == L".dxil") parts.push_back(entry.path());
    std::filesystem::create_directories(cache);
    std::atomic<std::size_t> next{0}, cached{0}, failed{0};
    const auto work = [&] {
        for (std::size_t i; (i = next++) < parts.size();) {
            std::ifstream in(parts[i], std::ios::binary);
            const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::vector<xc::shader::Program> found;
            if (xc::shader::native_programs(raw, found) ||
                std::none_of(found.begin(), found.end(), [](const auto& p) { return std::string_view(p.stage) == "CS"; }))
                continue;
            std::string why;
            if (xc::d3d12x::prewarm_compute(raw, cache, why)) ++cached;
            else ++failed;
        }
    };
    using Work = std::remove_const_t<decltype(work)>;
    const unsigned count = std::max(1u, std::thread::hardware_concurrency());
    std::vector<HANDLE> threads;
    for (unsigned t = 0; t < count; ++t)
        threads.push_back(CreateThread(nullptr, 256u << 20,
                                       [](void* arg) -> DWORD {
                                           (*static_cast<const Work*>(arg))();
                                           return 0;
                                       },
                                       const_cast<Work*>(&work), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    WaitForMultipleObjects(static_cast<DWORD>(threads.size()), threads.data(), TRUE, INFINITE);
    for (HANDLE t : threads) CloseHandle(t);
    xc::println("compute shaders cached: {}, not translatable: {} ({})", cached.load(), failed.load(), xc::narrow(cache.wstring()));
    return 0;
}

// The layer's out-of-process compile: HLSL file in, DXIL file out (messages
// beside it as <out>.txt). Exit 0 on success.
int dxc_compile(const std::filesystem::path& in, const std::filesystem::path& out, const std::wstring& entry, const std::wstring& profile) {
    std::ifstream file(in, std::ios::binary);
    const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto result = xc::shader::dxc::compile(source, entry.c_str(), profile.c_str());
    std::ofstream(out.wstring() + L".txt", std::ios::binary) << result.messages;
    if (!result.ok) return 1;
    std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(result.dxil.data()), static_cast<std::streamsize>(result.dxil.size()));
    return 0;
}

// Disassembles the stages of a dumped DeserializeGraphicsPipelineStateX
// description (game-run\pipelines\<n>.bin, see d3d12_pipeline.cpp).
int pipeline_dump(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.size() < 33 * 8) xc::fail("short description dump");
    std::size_t at = 33 * 8;
    std::vector<std::vector<std::uint8_t>> parts;
    for (int i = 0; i < 16 && at + 8 <= raw.size(); ++i) {
        std::uint64_t size = 0;
        std::memcpy(&size, raw.data() + at, 8);
        at += 8;
        parts.emplace_back(raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(at + size, raw.size())));
        at += size;
    }
    static constexpr const char* kStages[] = {"PS", "VS", "GS", "ES", "HS", "LS", "FS"};
    for (int s = 0; s < 7; ++s) {
        const auto& code = parts[2 + 2 * s];
        const auto& meta = parts[3 + 2 * s];
        if (code.empty()) continue;
        xc::println("; {} code {} bytes, metadata {} bytes", kStages[s], code.size(), meta.size());
        std::vector<std::uint32_t> words(code.size() / 4);
        std::memcpy(words.data(), code.data(), words.size() * 4);
        for (const auto& ins : xc::shader::rdna2::decode_all(words, true)) xc::println("{}", xc::shader::rdna2::to_string(ins));
    }
    return 0;
}

// Reads a dumped description (game-run\pipelines\<n>.bin) into its parts.
struct DumpedDescription {
    std::vector<std::uint8_t> raw;
    std::vector<std::pair<std::size_t, std::size_t>> spans;  // (offset, size) of the 16 parts
    xc::shader::GraphicsParts parts() const {
        const auto at = [&](int i) { return std::span<const std::uint8_t>(raw.data() + spans[i].first, spans[i].second); };
        xc::shader::GraphicsParts p{at(0), at(1), {}, {}};
        for (int s = 0; s < 7; ++s) p.code[s] = at(2 + 2 * s), p.meta[s] = at(3 + 2 * s);
        return p;
    }
};
DumpedDescription read_description(const std::filesystem::path& path) {
    DumpedDescription d;
    std::ifstream in(path, std::ios::binary);
    d.raw.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::size_t at = 33 * 8;
    for (int i = 0; i < 16; ++i) {
        std::uint64_t size = 0;
        if (at + 8 <= d.raw.size()) std::memcpy(&size, d.raw.data() + at, 8);
        at += 8;
        const std::size_t clamped = at <= d.raw.size() ? std::min<std::size_t>(size, d.raw.size() - at) : 0;
        d.spans.push_back({std::min(at, d.raw.size()), clamped});
        at += size;
    }
    return d;
}

// Lowers and compiles the vertex and pixel stages of dumped graphics pipelines.
int pipeline_compile(const std::filesystem::path& folder, const std::filesystem::path& keep) {
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(folder))
        if (entry.path().extension() == L".bin") files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    std::mutex lock;
    std::map<std::string, std::pair<std::uint64_t, std::string>> failures;
    std::uint64_t pipelines = 0, both = 0;
    std::atomic<std::size_t> next{0};
    std::filesystem::create_directories(keep);
    const auto note = [&](const std::string& why, const std::string& name) {
        std::lock_guard guard(lock);
        auto& f = failures[why];
        if (f.first++ == 0) f.second = name;
    };
    const auto work = [&] {
        for (std::size_t i; (i = next++) < files.size();) {
            const auto d = read_description(files[i]);
            const auto parts = d.parts();
            const std::string name = xc::narrow(files[i].filename().wstring());
            {
                std::lock_guard guard(lock);
                ++pipelines;
            }
            std::string outputs[2];
            std::vector<std::uint32_t> params;
            bool ok = true;
            for (const int stage : {xc::shader::kStageVs, xc::shader::kStagePs}) {
                if (parts.code[stage].empty()) continue;
                xc::shader::Program program;
                if (const char* error = xc::shader::description_stage(parts, stage, program)) {
                    note(std::string(program.stage ? program.stage : "?") + ": " + error, name), ok = false;
                    break;
                }
                std::vector<std::uint32_t> words(program.code.size() / 4);
                std::memcpy(words.data(), program.code.data(), words.size() * 4);
                xc::shader::ir::Program lifted;
                xc::shader::ir::Error error;
                if (!xc::shader::ir::lift(words, {.wave64 = program.wave_size == 64, .vgprs = program.vgprs}, lifted, error)) {
                    note(std::format("{} lift: {}", program.stage, error.what), name), ok = false;
                    break;
                }
                xc::shader::hlsl::GraphicsInfo info{xc::shader::description_ps_input_ena(parts), params};
                xc::shader::hlsl::Output lowered;
                if (!xc::shader::hlsl::lower_graphics(lifted, program, info, lowered)) {
                    note(std::format("{} lowering: {}", program.stage, lowered.error), name), ok = false;
                    break;
                }
                if (stage == xc::shader::kStageVs) params = lowered.contract.params;
                const auto compiled = xc::shader::dxc::compile_isolated(lowered.source, L"main", stage == xc::shader::kStageVs ? L"vs_6_6" : L"ps_6_6");
                if (!compiled.ok) {
                    std::string first = compiled.messages.substr(0, compiled.messages.find('\n'));
                    if (const auto at = first.find("error:"); at != std::string::npos) first = first.substr(at);
                    note(std::format("{} DXC: {}", program.stage, first), name), ok = false;
                    std::ofstream(keep / (name + "." + program.stage + ".hlsl"), std::ios::binary) << lowered.source;
                    std::ofstream(keep / (name + "." + program.stage + ".txt"), std::ios::binary) << compiled.messages;
                    break;
                }
            }
            if (ok) {
                std::lock_guard guard(lock);
                ++both;
            }
        }
    };
    using Work = std::remove_const_t<decltype(work)>;
    const unsigned count = std::max(1u, std::thread::hardware_concurrency());
    std::vector<HANDLE> threads;
    for (unsigned t = 0; t < count; ++t)
        threads.push_back(CreateThread(nullptr, 256u << 20,
                                       [](void* arg) -> DWORD {
                                           (*static_cast<const Work*>(arg))();
                                           return 0;
                                       },
                                       const_cast<Work*>(&work), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    WaitForMultipleObjects(static_cast<DWORD>(threads.size()), threads.data(), TRUE, INFINITE);
    for (HANDLE t : threads) CloseHandle(t);
    xc::println("graphics pipelines: {}, vertex and pixel stages compiled: {} ({:.1f}%)", pipelines, both,
                pipelines ? 100.0 * both / pipelines : 0.0);
    std::vector<std::pair<std::string, std::pair<std::uint64_t, std::string>>> sorted(failures.begin(), failures.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    for (const auto& [why, n] : sorted) xc::println("  {:>4}: {} (e.g. {})", n.first, why, n.second);
    return 0;
}

int usage() {
    xc::eprint(
        "Usage: xbox-compat inspect <executable> [--symbols]\n"
        "       xbox-compat loader-smoke\n"
        "       xbox-compat game-dry-run <executable>\n"
        "       xbox-compat game-run <executable>\n"
        "       xbox-compat import-xrefs <executable> <library>\n"
        "       xbox-compat shader-stats <folder of dumped .bin programs>\n");
    return 2;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // LF line endings, as the Rust tool writes them.
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    const std::vector<std::wstring> args(argv + 1, argv + argc);
    const auto is = [&](std::size_t count, const wchar_t* command) { return args.size() == count && args[0] == command; };
    try {
        if (is(2, L"inspect")) return inspect(args[1], false), 0;
        if (is(3, L"inspect") && args[2] == L"--symbols") return inspect(args[1], true), 0;
        if (is(1, L"loader-smoke")) return xc::loader::smoke(), 0;
        if (is(2, L"game-dry-run")) return xc::loader::dry_run(args[1]), 0;
        if (is(2, L"game-run")) return game_run(args[1]);
        if (is(2, L"shader-stats")) return shader_stats(args[1]);
        if (is(2, L"shader-dump")) return shader_dump(args[1]);
        if (is(2, L"pipeline-dump")) return pipeline_dump(args[1]);
        if (is(3, L"pipeline-compile")) return pipeline_compile(args[1], args[2]);
        if (is(3, L"shader-hlsl")) return shader_hlsl(args[1], args[2]);
        if (is(2, L"shader-compile")) return shader_compile(args[1], 0);
        if (is(3, L"shader-cache")) return shader_cache(args[1], args[2]);
        if (is(5, L"dxc-compile")) return dxc_compile(args[1], args[2], args[3], args[4]);
        if (is(3, L"shader-compile")) return shader_compile(args[1], std::stoul(args[2]));
        if (is(3, L"import-xrefs")) {
            xc::pe::FileSource file(args[1]);
            xc::xrefs::report(file, xc::narrow(args[2]));
            return 0;
        }
    } catch (const std::exception& error) {
        const std::wstring& command = args[0];
        const char* what = command == L"inspect"        ? "Inspection failed"
                           : command == L"loader-smoke" ? "Loader smoke test failed"
                           : command == L"game-dry-run" ? "Game dry run failed"
                           : command == L"import-xrefs" ? "Import scan failed"
                                                        : "Game run failed";
        xc::eprintln("{}: {}", what, error.what());
        return 1;
    }
    return usage();
}
