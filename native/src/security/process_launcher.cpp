#include "jarvis/security/process_launcher.hpp"

#include <tlhelp32.h>

#include <cwctype>
#include <filesystem>

namespace jarvis::security {
namespace {

struct CloseEnumContext {
    DWORD target_pid{0};
    bool posted_any{false};
};

BOOL CALLBACK enum_windows_close_proc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<CloseEnumContext*>(lparam);
    DWORD win_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &win_pid);
    if (win_pid == ctx->target_pid && ::IsWindowVisible(hwnd)) {
        ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
        ctx->posted_any = true;
    }
    return TRUE;
}

std::wstring quote_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    for (wchar_t ch : arg) {
        if (ch == L'"') {
            out += L"\\\"";
        } else {
            out.push_back(ch);
        }
    }
    out += L"\"";
    return out;
}

std::wstring to_lower_wide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

}  // namespace

std::wstring ProcessLauncher::resolve_executable_path(const std::wstring& executable) {
    std::error_code ec;
    const std::filesystem::path p(executable);
    if (p.is_absolute() && std::filesystem::exists(p, ec)) {
        return std::filesystem::weakly_canonical(p, ec).wstring();
    }

    std::wstring buf(MAX_PATH, L'\0');
    const DWORD len = ::SearchPathW(
        nullptr,
        executable.c_str(),
        L".exe",
        static_cast<DWORD>(buf.size()),
        buf.data(),
        nullptr);
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        return buf;
    }
    return executable;
}

std::wstring ProcessLauncher::build_command_line(
    const std::wstring& executable,
    const std::vector<std::wstring>& argv) {
    std::wstring cmd = quote_arg(executable);
    for (const auto& arg : argv) {
        cmd.push_back(L' ');
        cmd += quote_arg(arg);
    }
    return cmd;
}

LaunchResult ProcessLauncher::launch(
    const std::wstring& executable,
    const std::vector<std::wstring>& argv,
    bool wait_for_exit,
    DWORD timeout_ms) {
    LaunchResult result{};
    const std::wstring resolved_exe = resolve_executable_path(executable);
    std::wstring cmd = build_command_line(resolved_exe, argv);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = ::CreateProcessW(
        resolved_exe.c_str(),
        cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_SUSPENDED,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!created) {
        return result;
    }

    if (!sandbox_.assign(pi.hProcess)) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return result;
    }

    result.launched = true;
    result.pid = pi.dwProcessId;
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);

    if (wait_for_exit) {
        const DWORD wait_res = ::WaitForSingleObject(pi.hProcess, timeout_ms);
        if (wait_res == WAIT_TIMEOUT) {
            result.timed_out = true;
            ::TerminateProcess(pi.hProcess, 1);
        } else {
            ::GetExitCodeProcess(pi.hProcess, &result.exit_code);
        }
    }

    ::CloseHandle(pi.hProcess);
    return result;
}

std::vector<DWORD> ProcessLauncher::find_pids_by_name(std::wstring_view exe_name) const {
    std::vector<DWORD> pids;
    const std::wstring target = to_lower_wide(exe_name);
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return pids;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (::Process32FirstW(snap, &entry)) {
        do {
            if (to_lower_wide(entry.szExeFile) == target) {
                pids.push_back(entry.th32ProcessID);
            }
        } while (::Process32NextW(snap, &entry));
    }

    ::CloseHandle(snap);
    return pids;
}

CloseOutcome ProcessLauncher::close_gracefully_or_escalate(DWORD pid, DWORD wait_ms) const {
    HANDLE proc = ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return CloseOutcome::ProcessNotFound;
    }

    CloseEnumContext ctx{pid, false};
    ::EnumWindows(enum_windows_close_proc, reinterpret_cast<LPARAM>(&ctx));

    const DWORD wait_res = ::WaitForSingleObject(proc, wait_ms);
    ::CloseHandle(proc);

    if (wait_res == WAIT_OBJECT_0) {
        return CloseOutcome::ClosedCleanly;
    }
    return CloseOutcome::EscalateTier2Confirm;
}

CloseOutcome ProcessLauncher::close_app_by_name_or_escalate(
    std::wstring_view exe_name,
    DWORD wait_ms) const {
    const std::vector<DWORD> pids = find_pids_by_name(exe_name);
    if (pids.empty()) {
        return CloseOutcome::ProcessNotFound;
    }
    for (DWORD pid : pids) {
        if (close_gracefully_or_escalate(pid, wait_ms) == CloseOutcome::EscalateTier2Confirm) {
            return CloseOutcome::EscalateTier2Confirm;
        }
    }
    return CloseOutcome::ClosedCleanly;
}

bool ProcessLauncher::force_terminate_confirmed(DWORD pid) const {
    HANDLE proc = ::OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (proc == nullptr) {
        return false;
    }
    const BOOL terminated = ::TerminateProcess(proc, 1);
    ::CloseHandle(proc);
    return terminated != FALSE;
}

}  // namespace jarvis::security
