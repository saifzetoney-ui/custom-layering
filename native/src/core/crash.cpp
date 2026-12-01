#include "core/crash.h"

#include "core/text.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <set>

namespace xc::crash {

namespace {

constexpr std::uint32_t kMaxReports = 8;
constexpr std::size_t kMaxFrames = 24;

std::atomic<std::uintptr_t> g_base{0};
std::atomic<std::size_t> g_size{0};
std::atomic<std::uint64_t> g_preferred{0};
std::atomic<std::uint32_t> g_reports{0};
std::atomic<bool> g_continue_asserts{false};
std::mutex g_asserts_lock;
std::set<std::uintptr_t> g_asserts;

const char* name(DWORD code) {
    switch (code) {
        case 0xC0000005: return "access violation";
        case 0xC000001D: return "illegal instruction";
        case 0xC0000096: return "privileged instruction";
        case 0xC0000094: return "integer divide by zero";
        case 0xC0000095: return "integer overflow";
        case 0xC00000FD: return "stack overflow";
        case 0xC0000025: return "noncontinuable exception";
        case 0x80000003: return "breakpoint";
        case 0xE06D7363: return "C++ exception";
        default: return nullptr;
    }
}

// Return addresses up the thread's stack, starting at the context's Rip.
std::vector<std::uintptr_t> walk(CONTEXT context) {
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    std::vector<std::uintptr_t> frames;
    while (frames.size() < kMaxFrames && context.Rip != 0) {
        frames.push_back(context.Rip);
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
        if (!entry) {
            // A leaf function: the return address is at rsp.
            const ULONG_PTR rsp = context.Rsp;
            if (rsp < low || rsp + 8 > high) break;
            context.Rip = *reinterpret_cast<const DWORD64*>(rsp);
            context.Rsp += 8;
        } else {
            void* data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry, &context, &data, &frame, nullptr);
        }
        if (context.Rsp < low || context.Rsp >= high) break;
    }
    return frames;
}

LONG CALLBACK handler(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    CONTEXT& context = *info->ContextRecord;
    const DWORD code = record.ExceptionCode;
    if (code == 0x80000003 && g_continue_asserts.load()) {
        const std::uintptr_t address = context.Rip;
        const std::uintptr_t base = g_base.load();
        const bool inside = address >= base && address - base < g_size.load();
        if (inside && *reinterpret_cast<const std::uint8_t*>(address) == 0xcc) {
            bool first;
            {
                std::lock_guard guard(g_asserts_lock);
                first = g_asserts.insert(address).second;
            }
            if (first) {
                std::string from;
                const auto frames = walk(context);
                for (std::size_t i = 1; i < frames.size() && i <= 3; ++i) {
                    if (!from.empty()) from += " <- ";
                    from += describe(frames[i]);
                }
                eprintln("Assert at {} continued; from {}", describe(address), from);
            }
            context.Rip += 1;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    const char* text = name(code);
    if (!text || g_reports.fetch_add(1) >= kMaxReports) return EXCEPTION_CONTINUE_SEARCH;

    std::string line = std::format("Exception 0x{:08x} ({}) at {}", code, text,
                                   describe(reinterpret_cast<std::uintptr_t>(record.ExceptionAddress)));
    if (code == 0xC0000005 && record.NumberParameters >= 2) {
        const char* access = "access";
        switch (record.ExceptionInformation[0]) {
            case 0: access = "read"; break;
            case 1: access = "write"; break;
            case 8: access = "execute"; break;
        }
        line += std::format("; {} of 0x{:x}", access, record.ExceptionInformation[1]);
    }
    eprintln("{}", line);
    eprintln("  rax={:x} rcx={:x} rdx={:x} r8={:x} r9={:x} rsp={:x}", context.Rax, context.Rcx, context.Rdx,
             context.R8, context.R9, context.Rsp);
    const auto frames = walk(context);
    for (std::size_t i = 0; i < frames.size(); ++i) eprintln("  #{:<2} {}", i, describe(frames[i]));
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void install(std::uintptr_t base, std::size_t size, std::uint64_t preferred_base, bool continue_asserts) {
    g_continue_asserts.store(continue_asserts);
    g_base.store(base);
    g_size.store(size);
    g_preferred.store(preferred_base);
    AddVectoredExceptionHandler(1, handler);
}

traps::ImageInfo image_info() { return {g_base.load(), g_size.load(), g_preferred.load()}; }

__declspec(noinline) std::vector<std::string> callers(std::size_t skip, std::size_t count) {
    CONTEXT context{};
    RtlCaptureContext(&context);
    // Frame 0 is this function, frame 1 the one asking.
    const auto frames = walk(context);
    std::vector<std::string> out;
    for (std::size_t i = 2 + skip; i < frames.size() && out.size() < count; ++i) out.push_back(describe(frames[i]));
    return out;
}

std::string describe(std::uintptr_t address) {
    const std::uintptr_t base = g_base.load();
    if (address >= base && address - base < g_size.load()) {
        const std::uintptr_t rva = address - base;
        return std::format("image+0x{:x} (0x{:x} at the preferred base)", rva, g_preferred.load() + rva);
    }
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &module)) {
        wchar_t path[MAX_PATH];
        const DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
        std::wstring_view text(path, len);
        const auto slash = text.find_last_of(L'\\');
        if (slash != std::wstring_view::npos) text.remove_prefix(slash + 1);
        return std::format("{}+0x{:x}", narrow(text), address - reinterpret_cast<std::uintptr_t>(module));
    }
    return std::format("0x{:x}", address);
}

}  // namespace xc::crash
