#include "shader/dxc.h"

#include "core/config.h"

#include <windows.h>
#include <wrl/client.h>

#include <dxcapi.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <fstream>
#include <mutex>

namespace xc::shader::dxc {

namespace {

using Microsoft::WRL::ComPtr;

struct Library {
    std::filesystem::path folder;
    DxcCreateInstanceProc create = nullptr;
};

std::filesystem::path module_folder() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&module_folder), &self);
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(self, path, MAX_PATH);
    return std::filesystem::path(path).parent_path();
}

// Candidate folders: configured, next to the layer, then the newest Windows SDK.
std::vector<std::filesystem::path> candidates() {
    std::vector<std::filesystem::path> out;
    if (const std::string configured = config::get_string("Shaders", "DxcPath", ""); !configured.empty())
        out.emplace_back(configured);
    out.push_back(module_folder());
    std::error_code error;
    const std::filesystem::path kits = L"C:\\Program Files (x86)\\Windows Kits\\10\\bin";
    std::vector<std::filesystem::path> versions;
    for (const auto& entry : std::filesystem::directory_iterator(kits, error))
        if (entry.is_directory() && entry.path().filename().wstring().starts_with(L"10.")) versions.push_back(entry.path());
    std::sort(versions.rbegin(), versions.rend());
    for (const auto& version : versions) out.push_back(version / L"x64");
    return out;
}

const Library& library() {
    static const Library loaded = [] {
        Library lib;
        for (const auto& folder : candidates()) {
            const auto dll = folder / L"dxcompiler.dll";
            if (!std::filesystem::exists(dll) || !std::filesystem::exists(folder / L"dxil.dll")) continue;
            // dxcompiler.dll finds dxil.dll (the signer) in its own folder.
            HMODULE module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!module) continue;
            lib.create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
            if (!lib.create) continue;
            lib.folder = folder;
            break;
        }
        return lib;
    }();
    return loaded;
}

}  // namespace

const std::filesystem::path& folder() { return library().folder; }

namespace {

Result compile_here(const std::string& source, const wchar_t* entry, const wchar_t* profile) {
    Result result;
    const Library& lib = library();
    if (!lib.create) {
        result.messages = "dxcompiler.dll and dxil.dll were not found (Windows SDK, [Shaders] DxcPath, or next to the layer)";
        return result;
    }
    thread_local ComPtr<IDxcCompiler3> compiler;
    thread_local ComPtr<IDxcUtils> utils;
    if (!compiler && FAILED(lib.create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        result.messages = "DxcCreateInstance(CLSID_DxcCompiler) failed";
        return result;
    }
    if (!utils && FAILED(lib.create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))) {
        result.messages = "DxcCreateInstance(CLSID_DxcUtils) failed";
        return result;
    }
    const DxcBuffer buffer{source.data(), source.size(), DXC_CP_UTF8};
    // -O3; HLSL 2021; no row-major ambiguity; strip nothing the runtime needs.
    const wchar_t* args[] = {L"-E", entry, L"-T", profile, L"-HV", L"2021", L"-O3", L"-Qstrip_debug", L"-Qstrip_reflect"};
    ComPtr<IDxcResult> output;
    if (FAILED(compiler->Compile(&buffer, args, static_cast<UINT32>(std::size(args)), nullptr, IID_PPV_ARGS(&output)))) {
        result.messages = "IDxcCompiler3::Compile failed";
        return result;
    }
    ComPtr<IDxcBlobUtf8> errors;
    if (SUCCEEDED(output->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors && errors->GetStringLength())
        result.messages.assign(errors->GetStringPointer(), errors->GetStringLength());
    HRESULT status = E_FAIL;
    output->GetStatus(&status);
    if (FAILED(status)) return result;
    ComPtr<IDxcBlob> object;
    if (FAILED(output->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) || !object) return result;
    const auto* bytes = static_cast<const std::uint8_t*>(object->GetBufferPointer());
    result.dxil.assign(bytes, bytes + object->GetBufferSize());
    result.ok = true;
    return result;
}

}  // namespace

// DXC recurses deeply on large generated functions; the calling thread (a
// title thread, or a std::thread) may have a 1 MiB stack. Each compile runs on
// a thread with a 256 MiB stack reservation.
Result compile(const std::string& source, const wchar_t* entry, const wchar_t* profile) {
    struct Job {
        const std::string* source;
        const wchar_t* entry;
        const wchar_t* profile;
        Result result;
    } job{&source, entry, profile, {}};
    HANDLE thread = CreateThread(
        nullptr, 256u << 20,
        [](void* arg) -> DWORD {
            auto* j = static_cast<Job*>(arg);
            j->result = compile_here(*j->source, j->entry, j->profile);
            return 0;
        },
        &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) return compile_here(source, entry, profile);
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return std::move(job.result);
}

Result compile_isolated(const std::string& source, const wchar_t* entry, const wchar_t* profile) {
    Result result;
    const std::filesystem::path tool = module_folder() / L"xbox-compat.exe";
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    static std::atomic<std::uint32_t> counter{0};
    const std::filesystem::path base = std::filesystem::path(temp) /
        std::format(L"xbox-compat-{}-{}", GetCurrentProcessId(), counter.fetch_add(1));
    const auto in = base.wstring() + L".hlsl", out = base.wstring() + L".dxil", log = base.wstring() + L".dxil.txt";
    std::ofstream(in, std::ios::binary) << source;
    std::wstring command = std::format(L"\"{}\" dxc-compile \"{}\" \"{}\" {} {}", tool.wstring(), in, out, entry, profile);
    // Close the compiler job with the layer so a crash or force stop leaves
    // no DXC child running in the background.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SIZE_T attribute_bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
    std::vector<std::uint8_t> attribute_storage(attribute_bytes);
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    const bool initialized = attribute_bytes && InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_bytes);
    // Assign the job at process creation. A separate assignment after
    // CreateProcess leaves a suspended process behind if the parent exits.
    const bool configured = initialized && job &&
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) &&
        UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, nullptr, nullptr);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    const bool started = configured && CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process);
    const DWORD start_error = started ? ERROR_SUCCESS : GetLastError();
    if (initialized) DeleteProcThreadAttributeList(attributes);
    if (!started) {
        if (job) CloseHandle(job);
        result.messages = std::format("could not start isolated dxc-compile (Win32 {})", start_error);
        std::error_code ignored;
        std::filesystem::remove(in, ignored);
        return result;
    }
    const auto timeout = static_cast<DWORD>(std::clamp<std::int64_t>(config::get_int("Shaders", "DxcTimeoutMs", 20000), 1000, 120000));
    DWORD code = 1;
    const DWORD wait = WaitForSingleObject(process.hProcess, timeout);
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(process.hProcess, &code);
    } else {
        result.messages = wait == WAIT_TIMEOUT ? std::format("dxc-compile timed out after {} ms", timeout) :
                                                 "waiting for dxc-compile failed";
        TerminateJobObject(job, 1);
        WaitForSingleObject(process.hProcess, 1000);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);
    const auto slurp = [](const std::wstring& path) {
        std::ifstream f(path, std::ios::binary);
        return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    if (result.messages.empty()) {
        const auto text = slurp(log);
        result.messages.assign(text.begin(), text.end());
    }
    if (code == 0) result.dxil = slurp(out), result.ok = !result.dxil.empty();
    else if (result.messages.empty()) result.messages = std::format("dxc-compile exited with {:#x}", code);
    std::error_code ignored;
    std::filesystem::remove(in, ignored), std::filesystem::remove(out, ignored), std::filesystem::remove(log, ignored);
    return result;
}

}  // namespace xc::shader::dxc
