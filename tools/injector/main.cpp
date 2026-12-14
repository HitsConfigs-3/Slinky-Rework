/**
 * slinky_injector - command-line loader for libslinky.dll.
 *
 * The GUI front end lives in gui_main.cpp and shares injector_core.cpp. This file
 * only parses arguments and prints results.
 *
 * Build:  cmake --build build --target slinky_injector
 * Usage:
 *   slinky_injector.exe --list
 *   slinky_injector.exe --pid 1234
 *   slinky_injector.exe --process javaw.exe --wait 60
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "injector_core.hpp"

namespace {

using slinky::injector::ProcessInfo;

void print_processes(const std::vector<ProcessInfo>& list) {
    if (list.empty()) {
        std::printf("no matching processes\n");
        return;
    }
    std::printf("%8s  %-24s  %-4s  %s\n", "PID", "PROCESS", "JVM", "WINDOW");
    for (const ProcessInfo& p : list) {
        const wchar_t* jvm = p.jvm == slinky::injector::ModuleState::Present
                                 ? L"yes"
                                 : (p.jvm == slinky::injector::ModuleState::Absent ? L"no"
                                                                                  : L"?");
        std::printf("%8lu  %-24ls  %-4ls  %ls\n",
                    p.pid,
                    p.exe_name.c_str(),
                    jvm,
                    p.window_title.empty() ? L"-" : p.window_title.c_str());
    }
}

void print_usage() {
    std::printf(
        "slinky_injector - load libslinky.dll into a running JVM\n"
        "\n"
        "  --list                 list candidate processes (javaw.exe / java.exe)\n"
        "  --pid <n>              inject into an explicit PID\n"
        "  --process <name.exe>   process name to match (default: javaw.exe + java.exe)\n"
        "  --dll <path>           DLL to load (default: libslinky.dll next to this exe)\n"
        "  --wait <seconds>       wait for the process to appear, then inject\n"
        "\n"
        "Examples:\n"
        "  slinky_injector.exe --list\n"
        "  slinky_injector.exe --pid 4321\n"
        "  slinky_injector.exe --process javaw.exe --wait 60\n"
        "\n"
        "There is also a windowed loader: Slinky Rework.exe\n");
}

} // namespace

int main() {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        std::fprintf(stderr, "error: CommandLineToArgvW failed (%lu)\n", GetLastError());
        return 2;
    }

    bool list_only = false;
    bool have_pid = false;
    DWORD pid = 0;
    std::vector<std::wstring> process_filters = {L"javaw.exe", L"java.exe"};
    std::wstring dll_path;
    int wait_seconds = 0;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        const bool has_value = (i + 1) < argc;

        if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            print_usage();
            LocalFree(argv);
            return 0;
        }
        if (arg == L"--list") {
            list_only = true;
        } else if (arg == L"--pid" && has_value) {
            pid = static_cast<DWORD>(wcstoul(argv[++i], nullptr, 10));
            have_pid = true;
        } else if (arg == L"--process" && has_value) {
            process_filters.assign(1, slinky::injector::to_lower(argv[++i]));
        } else if (arg == L"--dll" && has_value) {
            dll_path = argv[++i];
        } else if (arg == L"--wait" && has_value) {
            wait_seconds = static_cast<int>(wcstol(argv[++i], nullptr, 10));
        } else {
            std::fprintf(stderr, "error: unknown or incomplete argument: %ls\n", arg.c_str());
            print_usage();
            LocalFree(argv);
            return 2;
        }
    }

    LocalFree(argv);

    if (dll_path.empty()) {
        dll_path = (std::filesystem::path(slinky::injector::executable_directory()) /
                    L"libslinky.dll")
                       .wstring();
    }

    if (list_only) {
        print_processes(slinky::injector::enumerate_processes(process_filters));
        return 0;
    }

    if (have_pid) {
        const auto result = slinky::injector::inject_dll(pid, dll_path);
        std::printf("%ls\n", result.message.c_str());
        return result.ok ? 0 : 1;
    }

    std::vector<ProcessInfo> candidates =
        slinky::injector::enumerate_processes(process_filters);

    for (int elapsed = 0; candidates.empty() && elapsed < wait_seconds; ++elapsed) {
        Sleep(1000);
        candidates = slinky::injector::enumerate_processes(process_filters);
    }

    if (candidates.empty()) {
        std::fprintf(stderr, "error: no matching java process found\n");
        return 1;
    }

    if (candidates.size() > 1) {
        std::fprintf(stderr,
                     "error: %llu matching processes; pick one with --pid\n\n",
                     static_cast<unsigned long long>(candidates.size()));
        print_processes(candidates);
        return 1;
    }

    const auto result = slinky::injector::inject_dll(candidates.front().pid, dll_path);
    std::printf("%ls\n", result.message.c_str());
    return result.ok ? 0 : 1;
}
