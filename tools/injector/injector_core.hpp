/**
 * Shared injection core for the OpenSlinky loader tools.
 *
 * Used by both the command-line injector and the GUI injector. Keep this file free
 * of UI and console output: it returns data and messages, the front ends decide how
 * to present them.
 */

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <string>
#include <vector>

namespace slinky::injector {

/// Result of looking for a module inside another process. `Unknown` means the
/// process could not be inspected (exited, or access denied); callers must not
/// treat it as "absent".
enum class ModuleState {
    Unknown,
    Present,
    Absent,
};

struct ProcessInfo {
    DWORD pid = 0;
    std::wstring exe_name;
    std::wstring window_title;
    ModuleState jvm = ModuleState::Unknown;
};

struct InjectResult {
    bool ok = false;
    std::wstring message;
};

std::wstring to_lower(std::wstring value);

std::wstring executable_directory();

std::vector<ProcessInfo> enumerate_processes(const std::vector<std::wstring>& filters_lower);

ModuleState module_state(DWORD pid, const std::wstring& dll_name);

bool module_loaded(DWORD pid, const std::wstring& dll_name);

InjectResult inject_dll(DWORD pid, const std::wstring& dll_path);

} // namespace slinky::injector
