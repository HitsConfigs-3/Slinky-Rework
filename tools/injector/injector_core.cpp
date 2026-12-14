#include "injector_core.hpp"

#include <tlhelp32.h>

#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <utility>

namespace slinky::injector {
namespace {

struct WindowSearch {
    DWORD pid = 0;
    std::wstring title;
};

BOOL CALLBACK find_window_proc(HWND hwnd, LPARAM param) {
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    if (owner != search->pid || !IsWindowVisible(hwnd)) {
        return TRUE;
    }
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) {
        return TRUE;
    }
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, title.data(), len + 1);
    if (copied <= 0) {
        return TRUE;
    }
    title.resize(static_cast<size_t>(copied));
    search->title = title;
    return FALSE; // first visible titled window is enough
}

std::wstring window_title_for(DWORD pid) {
    WindowSearch search;
    search.pid = pid;
    EnumWindows(&find_window_proc, reinterpret_cast<LPARAM>(&search));
    return search.title;
}

std::wstring hex32(DWORD value) {
    wchar_t buffer[16] = {};
    std::swprintf(buffer, 16, L"0x%08lx", value);
    return buffer;
}

} // namespace

std::wstring to_lower(std::wstring value) {
    for (wchar_t& c : value) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    return value;
}

std::wstring executable_directory() {
    wchar_t buffer[MAX_PATH * 4] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buffer,
                                         static_cast<DWORD>(sizeof(buffer) / sizeof(wchar_t)));
    if (len == 0 || len >= sizeof(buffer) / sizeof(wchar_t)) {
        return L".";
    }
    return std::filesystem::path(buffer).parent_path().wstring();
}

std::vector<ProcessInfo> enumerate_processes(const std::vector<std::wstring>& filters_lower) {
    std::vector<ProcessInfo> result;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return result;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    if (Process32FirstW(snapshot, &entry)) {
        do {
            std::wstring name = entry.szExeFile;
            if (!filters_lower.empty()) {
                const std::wstring lower = to_lower(name);
                bool match = false;
                for (const std::wstring& filter : filters_lower) {
                    if (lower == filter) {
                        match = true;
                        break;
                    }
                }
                if (!match) {
                    continue;
                }
            }
            ProcessInfo info;
            info.pid = entry.th32ProcessID;
            info.exe_name = std::move(name);
            info.window_title = window_title_for(info.pid);
            info.jvm = module_state(info.pid, L"jvm.dll");
            result.push_back(std::move(info));
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return result;
}

ModuleState module_state(DWORD pid, const std::wstring& dll_name) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return ModuleState::Unknown;
    }

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    const std::wstring want = to_lower(dll_name);
    ModuleState state = ModuleState::Absent;

    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (to_lower(entry.szModule) == want) {
                state = ModuleState::Present;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return state;
}

bool module_loaded(DWORD pid, const std::wstring& dll_name) {
    return module_state(pid, dll_name) == ModuleState::Present;
}

InjectResult inject_dll(DWORD pid, const std::wstring& dll_path) {
    InjectResult result;

    std::error_code ec;
    if (!std::filesystem::exists(dll_path, ec)) {
        result.message = L"DLL not found: " + dll_path;
        return result;
    }

    HANDLE process = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
            PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE,
        pid);

    if (process == nullptr) {
        result.message = L"OpenProcess failed (" + std::to_wstring(GetLastError()) +
                         L"). Same-user target? Run elevated if needed.";
        return result;
    }

    BOOL target_wow64 = FALSE;
    if (IsWow64Process(process, &target_wow64) && target_wow64) {
        result.message = L"PID " + std::to_wstring(pid) +
                         L" is a 32-bit process; libslinky.dll is x64.";
        CloseHandle(process);
        return result;
    }

    // libslinky initializes against the JVM that is already loaded in the target.
    // Injecting into a launcher, a helper or a stale PID loads the DLL into a
    // process with no jvm.dll, and the client then reports "Initialization
    // failed: 1000" from inside the game. Refuse up front with a clear reason.
    if (module_state(pid, L"jvm.dll") == ModuleState::Absent) {
        result.message =
            L"PID " + std::to_wstring(pid) +
            L" has no jvm.dll loaded, so it is not a running JVM. Inject into the "
            L"javaw.exe whose window shows the game, not the launcher.";
        CloseHandle(process);
        return result;
    }

    const SIZE_T bytes = (dll_path.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE,
                                  PAGE_READWRITE);
    if (remote == nullptr) {
        result.message = L"VirtualAllocEx failed (" + std::to_wstring(GetLastError()) + L")";
        CloseHandle(process);
        return result;
    }

    if (WriteProcessMemory(process, remote, dll_path.c_str(), bytes, nullptr) == FALSE) {
        result.message = L"WriteProcessMemory failed (" + std::to_wstring(GetLastError()) + L")";
    } else {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        // The two-step cast through void* keeps GCC's -Wcast-function-type quiet;
        // GetProcAddress returns an untyped FARPROC.
        auto load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            reinterpret_cast<void*>(GetProcAddress(kernel32, "LoadLibraryW")));

        if (load_library == nullptr) {
            result.message = L"Could not resolve LoadLibraryW";
        } else {
            HANDLE thread = CreateRemoteThread(process, nullptr, 0, load_library, remote, 0,
                                               nullptr);
            if (thread == nullptr) {
                result.message = L"CreateRemoteThread failed (" +
                                 std::to_wstring(GetLastError()) + L")";
            } else {
                const DWORD wait = WaitForSingleObject(thread, 15000);
                if (wait != WAIT_OBJECT_0) {
                    result.message = L"Remote LoadLibrary did not finish (" +
                                     std::to_wstring(wait) + L")";
                } else {
                    // Thread exit codes are 32-bit, so an HMODULE above 4 GB could
                    // truncate to zero. Verify through the module list instead.
                    const std::wstring dll_name =
                        std::filesystem::path(dll_path).filename().wstring();

                    if (module_loaded(pid, dll_name)) {
                        result.ok = true;
                        result.message = L"Injected into PID " + std::to_wstring(pid) +
                                         L": " + dll_path;
                    } else {
                        DWORD module_handle = 0;
                        GetExitCodeThread(thread, &module_handle);
                        result.message = dll_name + L" is not present in PID " +
                                         std::to_wstring(pid) + L" after LoadLibrary (exit code " +
                                         hex32(module_handle) +
                                         L"; missing dependency or blocked)";
                    }
                }
                CloseHandle(thread);
            }
        }
    }

    VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    CloseHandle(process);
    return result;
}

} // namespace slinky::injector
