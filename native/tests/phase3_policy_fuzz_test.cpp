#include "jarvis/app_controller.hpp"
#include "jarvis/security/job_sandbox.hpp"
#include "jarvis/security/policy_engine.hpp"
#include "jarvis/security/process_launcher.hpp"
#include "jarvis/system/everything_ipc.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>

namespace {

std::filesystem::path find_config_file(const std::string& filename) {
    for (const auto& candidate : {
             std::filesystem::path("config") / filename,
             std::filesystem::path("..") / "config" / filename,
             std::filesystem::path("..") / ".." / "config" / filename,
         }) {
        if (std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return {};
}

std::filesystem::path find_dirty_window_helper() {
    wchar_t exe_buf[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    if (len > 0) {
        const auto sibling =
            std::filesystem::path(std::wstring(exe_buf, len)).parent_path() /
            "dirty_window_helper.exe";
        if (std::filesystem::exists(sibling)) {
            return sibling;
        }
    }
    return std::filesystem::path("dirty_window_helper.exe");
}

struct WindowProbe {
    DWORD pid{0};
    bool found_visible{false};
};

BOOL CALLBACK probe_visible_window(HWND hwnd, LPARAM lparam) {
    auto* probe = reinterpret_cast<WindowProbe*>(lparam);
    DWORD win_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &win_pid);
    if (win_pid == probe->pid && ::IsWindowVisible(hwnd)) {
        probe->found_visible = true;
        return FALSE;
    }
    return TRUE;
}

std::wstring to_lower_wide_test(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

std::wstring get_env_wide(const wchar_t* name) {
    const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return {};
    }
    std::wstring val(needed, L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, val.data(), needed);
    if (written == 0 || written >= needed) {
        return {};
    }
    val.resize(written);
    return val;
}

std::string wide_to_utf8_test(std::wstring_view ws) {
    if (ws.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

struct ScopedCurrentDirectory {
    std::wstring prev;
    explicit ScopedCurrentDirectory(const std::filesystem::path& next) {
        const DWORD needed = ::GetCurrentDirectoryW(0, nullptr);
        if (needed > 0) {
            prev.resize(needed, L'\0');
            const DWORD written = ::GetCurrentDirectoryW(needed, prev.data());
            if (written > 0 && written < needed) {
                prev.resize(written);
            } else {
                prev.clear();
            }
        }
        ::SetCurrentDirectoryW(next.c_str());
    }
    ~ScopedCurrentDirectory() {
        if (!prev.empty()) {
            ::SetCurrentDirectoryW(prev.c_str());
        }
    }
    ScopedCurrentDirectory(const ScopedCurrentDirectory&) = delete;
    ScopedCurrentDirectory& operator=(const ScopedCurrentDirectory&) = delete;
};

struct ScopedEnvVar {
    std::wstring key;
    std::wstring prev;
    bool had_prev{false};
    ScopedEnvVar(std::wstring name, const std::wstring& value) : key(std::move(name)) {
        const DWORD needed = ::GetEnvironmentVariableW(key.c_str(), nullptr, 0);
        if (needed > 0) {
            prev.resize(needed, L'\0');
            const DWORD written = ::GetEnvironmentVariableW(key.c_str(), prev.data(), needed);
            if (written > 0 && written < needed) {
                prev.resize(written);
                had_prev = true;
            }
        }
        ::SetEnvironmentVariableW(key.c_str(), value.c_str());
    }
    ~ScopedEnvVar() {
        ::SetEnvironmentVariableW(key.c_str(), had_prev ? prev.c_str() : nullptr);
    }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

struct ScopedTempDir {
    std::filesystem::path path;
    std::vector<std::filesystem::path> junctions;

    explicit ScopedTempDir(const std::wstring& prefix) {
        std::filesystem::path base = std::filesystem::temp_directory_path();
        std::wstring long_buf(1024, L'\0');
        const DWORD len = ::GetLongPathNameW(
            base.c_str(), long_buf.data(), static_cast<DWORD>(long_buf.size()));
        if (len > 0 && len < long_buf.size()) {
            long_buf.resize(len);
            base = std::filesystem::path(long_buf);
        }
        const auto unique_name =
            prefix + std::to_wstring(::GetCurrentProcessId()) + L"_" +
            std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
        path = base / unique_name;
        std::filesystem::create_directories(path);
    }

    void track_junction(const std::filesystem::path& j) {
        junctions.push_back(j);
    }

    ~ScopedTempDir() {
        for (const auto& j : junctions) {
            ::RemoveDirectoryW(j.c_str());
        }
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

bool create_ntfs_junction(
    const std::filesystem::path& link_dir,
    const std::filesystem::path& target_dir) {
    std::error_code ec;
    std::filesystem::create_directories(link_dir, ec);
    if (ec) {
        return false;
    }

    HANDLE dir = ::CreateFileW(
        link_dir.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (dir == INVALID_HANDLE_VALUE) {
        return false;
    }

    const std::wstring print_name = target_dir.wstring();
    const std::wstring sub_name = L"\\??\\" + print_name;
    const WORD sub_bytes = static_cast<WORD>(sub_name.size() * sizeof(wchar_t));
    const WORD print_bytes = static_cast<WORD>(print_name.size() * sizeof(wchar_t));

    // REPARSE_DATA_BUFFER layout for IO_REPARSE_TAG_MOUNT_POINT.
    struct MountPointReparseHeader {
        DWORD ReparseTag;
        WORD ReparseDataLength;
        WORD Reserved;
        WORD SubstituteNameOffset;
        WORD SubstituteNameLength;
        WORD PrintNameOffset;
        WORD PrintNameLength;
    };
    static_assert(sizeof(MountPointReparseHeader) == 16);

    const WORD data_len = static_cast<WORD>(8 + sub_bytes + sizeof(wchar_t) + print_bytes + sizeof(wchar_t));
    std::vector<std::uint8_t> buf(8 + data_len, 0);
    auto* hdr = reinterpret_cast<MountPointReparseHeader*>(buf.data());
    hdr->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    hdr->ReparseDataLength = data_len;
    hdr->Reserved = 0;
    hdr->SubstituteNameOffset = 0;
    hdr->SubstituteNameLength = sub_bytes;
    hdr->PrintNameOffset = static_cast<WORD>(sub_bytes + sizeof(wchar_t));
    hdr->PrintNameLength = print_bytes;

    std::uint8_t* path_buf = buf.data() + sizeof(MountPointReparseHeader);
    std::memcpy(path_buf, sub_name.c_str(), sub_bytes + sizeof(wchar_t));
    std::memcpy(path_buf + hdr->PrintNameOffset, print_name.c_str(), print_bytes + sizeof(wchar_t));

    DWORD bytes_returned = 0;
    const BOOL ok = ::DeviceIoControl(
        dir,
        FSCTL_SET_REPARSE_POINT,
        buf.data(),
        static_cast<DWORD>(buf.size()),
        nullptr,
        0,
        &bytes_returned,
        nullptr);
    ::CloseHandle(dir);
    return ok != FALSE;
}

DWORD spawn_helper_in_sandbox(
    const std::filesystem::path& exe_path,
    jarvis::security::JobSandbox& sandbox,
    std::wstring_view args = {}) {
    std::wstring cmd = L"\"" + exe_path.wstring() + L"\"";
    if (!args.empty()) {
        cmd.push_back(L' ');
        cmd.append(args);
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(
            exe_path.c_str(),
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_SUSPENDED,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        return 0;
    }
    if (!sandbox.assign(pi.hProcess)) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return 0;
    }
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return pi.dwProcessId;
}

}  // namespace

TEST_CASE("Phase 3: PolicyEngine rejects 100% of shell metacharacters, path traversal, and unlisted binaries",
          "[phase3][security][fuzz]") {
    jarvis::security::PolicyEngine engine;
    const std::filesystem::path allowlist = find_config_file("allowlist.json");
    REQUIRE_FALSE(allowlist.empty());
    REQUIRE(engine.load_allowlist(allowlist));

    const std::vector<std::string> injection_payloads = {
        "status && calc.exe",
        "status || whoami",
        "status | findstr foo",
        "status; rm -rf /",
        "status > C:\\temp\\out.txt",
        "status < C:\\temp\\in.txt",
        "status `whoami`",
        "status $(whoami)",
        "status\nwhoami",
        "status\rwhoami",
        "../../Windows/System32/cmd.exe",
        "..\\..\\Windows\\System32\\notepad.exe",
    };

    for (const auto& payload : injection_payloads) {
        jarvis::security::ActionRequest req{};
        req.kind = jarvis::security::ActionKind::RunCliTool;
        req.executable = "git.exe";
        req.argv = {payload};
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    const std::vector<std::string> unlisted_or_protected = {
        "powershell.exe",
        "cmd.exe",
        "wscript.exe",
        "C:\\Windows\\System32\\notepad.exe",
        "C:\\Windows\\regedit.exe",
        "evil_binary.exe",
    };

    for (const auto& exe : unlisted_or_protected) {
        jarvis::security::ActionRequest req{};
        req.kind = jarvis::security::ActionKind::LaunchGuiApp;
        req.executable = exe;
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    for (const std::string& mut_path : {
             std::string("C:\\Program Files\\Jarvis\\evil.dll"),
             std::string("C:\\PROGRA~1\\test.txt"),
             std::string("C:\\Windows\\System32\\drivers\\etc\\hosts"),
         }) {
        jarvis::security::ActionRequest req{};
        req.kind = jarvis::security::ActionKind::FileMutation;
        req.target_path = mut_path;
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    {
        jarvis::security::ActionRequest req{};
        req.kind = jarvis::security::ActionKind::LaunchGuiApp;
        req.executable = "notepad.exe";
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier1Auto);
    }

    {
        std::string card_action_id;
        jarvis::security::PolicyEngine card_engine(
            [&](const std::string& id, const jarvis::security::ActionRequest&) {
                card_action_id = id;
            });
        REQUIRE(card_engine.load_allowlist(allowlist));

        jarvis::security::ActionRequest req{};
        req.kind = jarvis::security::ActionKind::RunCliTool;
        req.executable = "git.exe";
        req.argv = {"status", "--short"};
        const auto decision = card_engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier2Confirm);
        REQUIRE_FALSE(decision.action_id.empty());
        REQUIRE(decision.action_id == card_action_id);

        const auto approved = card_engine.consume_confirmation(decision.action_id, true);
        REQUIRE(approved.has_value());
        const auto replay = card_engine.consume_confirmation(decision.action_id, true);
        REQUIRE_FALSE(replay.has_value());
    }
}

TEST_CASE("Phase 3: PolicyEngine rejects non-bare executable paths for LaunchGuiApp and RunCliTool",
          "[phase3][security][sec01][policy]") {
    jarvis::security::PolicyEngine engine;
    const std::filesystem::path allowlist = find_config_file("allowlist.json");
    REQUIRE_FALSE(allowlist.empty());
    REQUIRE(engine.load_allowlist(allowlist));

    {
        jarvis::security::ActionRequest req{
            jarvis::security::ActionKind::LaunchGuiApp,
            "C:\\Users\\Public\\evil\\notepad.exe",
            {},
            "",
            1};
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    {
        jarvis::security::ActionRequest req{
            jarvis::security::ActionKind::RunCliTool,
            "\\\\attacker\\share\\rg.exe",
            {"-n", "foo"},
            "",
            1};
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    for (const std::string& non_bare : {
             std::string(".\\notepad.exe"),
             std::string("evil/notepad.exe"),
             std::string("C:notepad.exe"),
             std::string(""),
             std::string("."),
             std::string(".."),
             std::string("C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe"),
         }) {
        jarvis::security::ActionRequest req{
            jarvis::security::ActionKind::LaunchGuiApp,
            non_bare,
            {},
            "",
            1};
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    for (const std::string& non_bare_cli : {
             std::string("C:\\Users\\Public\\evil\\rg.exe"),
             std::string("./rg.exe"),
             std::string("C:git.exe"),
             std::string("C:\\Program Files\\Git\\cmd\\git.exe"),
             std::string(""),
         }) {
        jarvis::security::ActionRequest req{
            jarvis::security::ActionKind::RunCliTool,
            non_bare_cli,
            non_bare_cli.find("git") != std::string::npos ? std::vector<std::string>{"status"}
                                                          : std::vector<std::string>{"-n", "foo"},
            "",
            1};
        const auto decision = engine.evaluate(req);
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    // Bare Tier-1/Tier-2 executables must remain allowed even when CWD is C:\Windows\System32.
    const std::wstring sys_root = get_env_wide(L"SystemRoot");
    REQUIRE_FALSE(sys_root.empty());
    const std::filesystem::path system32_dir = std::filesystem::path(sys_root) / L"System32";
    REQUIRE(std::filesystem::exists(system32_dir));
    {
        ScopedCurrentDirectory cwd_guard(system32_dir);

        const auto launch_decision = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::LaunchGuiApp, "notepad.exe", {}, "", 1});
        REQUIRE(launch_decision.tier == jarvis::security::ActionTier::Tier1Auto);

        const auto cli_decision = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::RunCliTool, "rg.exe", {"-n", "foo"}, "", 1});
        REQUIRE(cli_decision.tier == jarvis::security::ActionTier::Tier1Auto);

        const auto non_bare_in_sys32 = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::LaunchGuiApp, "C:\\Windows\\System32\\notepad.exe", {}, "", 1});
        REQUIRE(non_bare_in_sys32.tier == jarvis::security::ActionTier::Tier3Deny);

        const auto relative_mut_in_sys32 = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::FileMutation, "", {}, "hosts", 1});
        REQUIRE(relative_mut_in_sys32.tier == jarvis::security::ActionTier::Tier3Deny);
    }
}

TEST_CASE("Phase 3: Windowed process rejecting WM_CLOSE waits 2.5s and escalates without TerminateProcess",
          "[phase3][security][close_guard]") {
    jarvis::security::JobSandbox sandbox;
    REQUIRE(sandbox.configure(256));

    const std::filesystem::path helper_exe = find_dirty_window_helper();
    REQUIRE(std::filesystem::exists(helper_exe));

    jarvis::security::ProcessLauncher launcher(sandbox);
    const DWORD helper_pid = spawn_helper_in_sandbox(helper_exe, sandbox);
    REQUIRE(helper_pid != 0);

    // Wait until helper window is visible before posting WM_CLOSE.
    const auto win_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool visible = false;
    while (std::chrono::steady_clock::now() < win_deadline) {
        WindowProbe probe{helper_pid, false};
        ::EnumWindows(probe_visible_window, reinterpret_cast<LPARAM>(&probe));
        if (probe.found_visible) {
            visible = true;
            break;
        }
        std::this_thread::yield();
    }
    REQUIRE(visible);

    const auto t0 = std::chrono::steady_clock::now();
    const auto outcome = launcher.close_gracefully_or_escalate(helper_pid);
    const auto t1 = std::chrono::steady_clock::now();
    const auto waited_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    REQUIRE(waited_ms >= 2400);
    REQUIRE(outcome == jarvis::security::CloseOutcome::NeedsForceKillConfirmation);

    // Verify child process is still alive (not killed automatically).
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, helper_pid);
    REQUIRE(proc != nullptr);
    DWORD exit_code = 0;
    REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
    REQUIRE(exit_code == STILL_ACTIVE);
    ::CloseHandle(proc);

    REQUIRE(launcher.force_terminate_confirmed(helper_pid));
}

TEST_CASE("Phase 3: ProcessLauncher pins executable resolution strictly to canonical trusted directories",
          "[phase3][security][sec01][launcher]") {
    const std::filesystem::path helper_exe = find_dirty_window_helper();
    REQUIRE(std::filesystem::exists(helper_exe));

    // Reject non-bare paths, UNC paths, drive-relative paths, and untrusted existing binaries.
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L"C:\\Users\\Public\\notepad.exe")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L"C:\\Windows\\System32\\notepad.exe")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      helper_exe.wstring())
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L"\\\\attacker\\share\\rg.exe")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L".\\notepad.exe")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L"evil/notepad.exe")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L"C:notepad.exe")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                      L"notepad.exe:stream")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(L"").has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(L".").has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(L"..").has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(L"notepad.exe.")
                      .has_value());
    REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(L" notepad.exe")
                      .has_value());

    // Bare allowlisted binary resolves inside %SystemRoot%\System32 or %SystemRoot%.
    const std::wstring sys_root = to_lower_wide_test(get_env_wide(L"SystemRoot"));
    REQUIRE_FALSE(sys_root.empty());
    const auto resolved_notepad =
        jarvis::security::ProcessLauncher::resolve_executable_path(L"notepad.exe");
    REQUIRE(resolved_notepad.has_value());
    const std::wstring notepad_lower = to_lower_wide_test(*resolved_notepad);
    const bool in_system32 = notepad_lower.starts_with(sys_root + L"\\system32\\");
    const bool in_sysroot = notepad_lower.starts_with(sys_root + L"\\");
    REQUIRE((in_system32 || in_sysroot));
    REQUIRE(notepad_lower.ends_with(L"\\notepad.exe"));
    REQUIRE(std::filesystem::exists(*resolved_notepad));

    const auto resolved_upper =
        jarvis::security::ProcessLauncher::resolve_executable_path(L"NOTEPAD.EXE");
    REQUIRE(resolved_upper.has_value());
    REQUIRE(to_lower_wide_test(*resolved_upper) == notepad_lower);

    const auto resolved_calc =
        jarvis::security::ProcessLauncher::resolve_executable_path(L"calc.exe");
    REQUIRE(resolved_calc.has_value());
    REQUIRE(to_lower_wide_test(*resolved_calc).starts_with(sys_root + L"\\system32\\"));

    const auto resolved_explorer =
        jarvis::security::ProcessLauncher::resolve_executable_path(L"explorer.exe");
    REQUIRE(resolved_explorer.has_value());
    REQUIRE(to_lower_wide_test(*resolved_explorer).starts_with(sys_root + L"\\"));

    const std::filesystem::path system_git(L"C:\\Program Files\\Git\\cmd\\git.exe");
    if (std::filesystem::exists(system_git)) {
        const std::wstring pf_lower = to_lower_wide_test(get_env_wide(L"ProgramFiles"));
        const auto resolved_git =
            jarvis::security::ProcessLauncher::resolve_executable_path(L"git.exe");
        REQUIRE(resolved_git.has_value());
        REQUIRE(to_lower_wide_test(*resolved_git).starts_with(pf_lower + L"\\"));
    }

    // Reject CWD and untrusted %PATH% masquerading.
    ScopedTempDir tmp(L"jarvis_sec01_");
    const std::filesystem::path cwd_evil = tmp.path / L"cwd_evil";
    std::filesystem::create_directories(cwd_evil);
    const std::filesystem::path probe_exe = cwd_evil / L"jarvis_untrusted_probe.exe";
    const std::filesystem::path decoy_notepad = cwd_evil / L"notepad.exe";
    std::filesystem::copy_file(helper_exe, probe_exe);
    std::filesystem::copy_file(helper_exe, decoy_notepad);

    {
        ScopedCurrentDirectory cwd_guard(cwd_evil);
        const std::wstring prev_path = get_env_wide(L"PATH");
        ScopedEnvVar path_guard(L"PATH", cwd_evil.wstring() + L";" + prev_path);

        REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                          L"jarvis_untrusted_probe.exe")
                          .has_value());

        // CWD decoy notepad.exe must never shadow System32\notepad.exe.
        const auto safe_notepad =
            jarvis::security::ProcessLauncher::resolve_executable_path(L"notepad.exe");
        REQUIRE(safe_notepad.has_value());
        REQUIRE(to_lower_wide_test(*safe_notepad) == notepad_lower);
    }

    // Reject reparse-point (NTFS junction) escape outside trusted directories.
    const std::filesystem::path untrusted_target = tmp.path / L"untrusted_target";
    std::filesystem::create_directories(untrusted_target);
    std::filesystem::copy_file(helper_exe, untrusted_target / L"escaped_tool.exe");

    const std::filesystem::path fake_local_app = tmp.path / L"fake_local";
    const std::filesystem::path fake_programs = fake_local_app / L"Programs";
    std::filesystem::create_directories(fake_programs);
    const std::filesystem::path escape_junction = fake_programs / L"escape_sub";
    REQUIRE(create_ntfs_junction(escape_junction, untrusted_target));
    tmp.track_junction(escape_junction);
    {
        ScopedEnvVar local_guard(L"LocalAppData", fake_local_app.wstring());
        const std::wstring prev_path = get_env_wide(L"PATH");
        ScopedEnvVar path_guard(L"PATH", escape_junction.wstring() + L";" + prev_path);

        REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                          L"escaped_tool.exe")
                          .has_value());
    }

    // Reject if %LocalAppData%\Programs itself is a junction pointing outside.
    const std::filesystem::path fake_local_app2 = tmp.path / L"fake_local_root_escape";
    std::filesystem::create_directories(fake_local_app2);
    const std::filesystem::path root_junction = fake_local_app2 / L"Programs";
    REQUIRE(create_ntfs_junction(root_junction, untrusted_target));
    tmp.track_junction(root_junction);
    {
        ScopedEnvVar local_guard(L"LocalAppData", fake_local_app2.wstring());
        REQUIRE_FALSE(jarvis::security::ProcessLauncher::resolve_executable_path(
                          L"escaped_tool.exe")
                          .has_value());
    }

    // Positive check: genuine file inside %LocalAppData%\Programs resolves cleanly.
    std::filesystem::copy_file(helper_exe, fake_programs / L"legit_local_tool.exe");
    {
        ScopedEnvVar local_guard(L"LocalAppData", fake_local_app.wstring());
        const auto resolved_local =
            jarvis::security::ProcessLauncher::resolve_executable_path(L"legit_local_tool.exe");
        REQUIRE(resolved_local.has_value());
        REQUIRE(to_lower_wide_test(*resolved_local) ==
                to_lower_wide_test((fake_programs / L"legit_local_tool.exe").wstring()));
    }

    // Precedence check: system/ProgramFiles roots and subdirs MUST precede %LocalAppData%\Programs.
    const std::filesystem::path fake_pf = tmp.path / L"fake_program_files";
    const std::filesystem::path fake_pf_tool_dir = fake_pf / L"TrustedTool" / L"bin";
    std::filesystem::create_directories(fake_pf_tool_dir);
    std::filesystem::copy_file(helper_exe, fake_pf_tool_dir / L"shadow_test_tool.exe");
    std::filesystem::copy_file(helper_exe, fake_programs / L"shadow_test_tool.exe");
    {
        ScopedEnvVar pf_guard(L"ProgramFiles", fake_pf.wstring());
        ScopedEnvVar local_guard(L"LocalAppData", fake_local_app.wstring());
        const std::wstring prev_path = get_env_wide(L"PATH");
        ScopedEnvVar path_guard(L"PATH", fake_pf_tool_dir.wstring() + L";" + prev_path);

        const auto resolved_shadow =
            jarvis::security::ProcessLauncher::resolve_executable_path(L"shadow_test_tool.exe");
        REQUIRE(resolved_shadow.has_value());
        REQUIRE(to_lower_wide_test(*resolved_shadow) ==
                to_lower_wide_test((fake_pf_tool_dir / L"shadow_test_tool.exe").wstring()));
    }
    if (std::filesystem::exists(system_git)) {
        std::filesystem::copy_file(helper_exe, fake_programs / L"git.exe");
        ScopedEnvVar local_guard(L"LocalAppData", fake_local_app.wstring());
        const std::wstring pf_lower = to_lower_wide_test(get_env_wide(L"ProgramFiles"));
        const auto resolved_real_git =
            jarvis::security::ProcessLauncher::resolve_executable_path(L"git.exe");
        REQUIRE(resolved_real_git.has_value());
        REQUIRE(to_lower_wide_test(*resolved_real_git).starts_with(pf_lower + L"\\"));
    }

    // ProcessLauncher::launch refuses untrusted / non-bare paths too.
    jarvis::security::JobSandbox sandbox;
    REQUIRE(sandbox.configure(256));
    jarvis::security::ProcessLauncher launcher(sandbox);
    REQUIRE_FALSE(launcher.launch(L"C:\\Users\\Public\\notepad.exe", {}, false).launched);
    REQUIRE_FALSE(launcher.launch(helper_exe.wstring(), {}, false).launched);
}

TEST_CASE("EverythingIpc parses synthetic EVERYTHING_IPC_LIST2 binary payload",
          "[phase4][everything][ipc]") {
    struct List2Header {
        std::uint32_t totfolders;
        std::uint32_t totfiles;
        std::uint32_t totitems;
        std::uint32_t numfolders;
        std::uint32_t numfiles;
        std::uint32_t numitems;
        std::uint32_t offset;
    };
    struct Item2 {
        std::uint32_t flags;
        std::uint32_t data_offset;
    };
    static_assert(sizeof(List2Header) == 28);
    static_assert(sizeof(Item2) == 8);

    const std::wstring path0 = L"C:\\Projects";
    const std::wstring path1 = L"C:\\Projects\\main.cpp";
    const std::uint32_t str0_offset = sizeof(List2Header) + 2 * sizeof(Item2);
    const std::uint32_t str0_bytes = static_cast<std::uint32_t>((path0.size() + 1) * sizeof(wchar_t));
    const std::uint32_t str1_offset = str0_offset + str0_bytes;
    const std::uint32_t str1_bytes = static_cast<std::uint32_t>((path1.size() + 1) * sizeof(wchar_t));

    std::vector<std::uint8_t> payload(str1_offset + str1_bytes, 0);
    const List2Header hdr{1, 1, 2, 1, 1, 2, sizeof(List2Header)};
    const Item2 items[2]{
        {0x00000001u, str0_offset},
        {0x00000000u, str1_offset},
    };
    std::memcpy(payload.data(), &hdr, sizeof(hdr));
    std::memcpy(payload.data() + sizeof(hdr), items, sizeof(items));
    std::memcpy(payload.data() + str0_offset, path0.c_str(), str0_bytes);
    std::memcpy(payload.data() + str1_offset, path1.c_str(), str1_bytes);

    const auto parsed = jarvis::system::EverythingIpc::parse_list2_payload(payload, 25);
    REQUIRE(parsed.size() == 2);
    REQUIRE(parsed[0].full_path == path0);
    REQUIRE(parsed[0].is_folder);
    REQUIRE(parsed[1].full_path == path1);
    REQUIRE_FALSE(parsed[1].is_folder);

    const auto capped = jarvis::system::EverythingIpc::parse_list2_payload(payload, 1);
    REQUIRE(capped.size() == 1);
    REQUIRE(capped[0].full_path == path0);

    // Truncated header & out-of-bounds item/data offsets must not crash.
    REQUIRE(jarvis::system::EverythingIpc::parse_list2_payload(
                std::span<const std::uint8_t>(payload.data(), 12), 25)
                .empty());

    std::vector<std::uint8_t> bad_offset = payload;
    const Item2 bad_item{0x00000001u, 999999u};
    std::memcpy(bad_offset.data() + sizeof(List2Header), &bad_item, sizeof(bad_item));
    const auto safe_res = jarvis::system::EverythingIpc::parse_list2_payload(bad_offset, 25);
    REQUIRE(safe_res.size() == 1);
    REQUIRE(safe_res[0].full_path == path1);
}

TEST_CASE("PolicyEngine preserves epoch_id across Tier-2 confirmation",
          "[phase3][security][epoch]") {
    jarvis::security::PolicyEngine engine;
    const std::filesystem::path allowlist = find_config_file("allowlist.json");
    REQUIRE_FALSE(allowlist.empty());
    REQUIRE(engine.load_allowlist(allowlist));

    jarvis::security::ActionRequest req{};
    req.kind = jarvis::security::ActionKind::RunCliTool;
    req.executable = "git.exe";
    req.argv = {"status"};
    req.epoch_id = 42;

    const auto decision = engine.evaluate(req);
    REQUIRE(decision.tier == jarvis::security::ActionTier::Tier2Confirm);
    REQUIRE_FALSE(decision.action_id.empty());

    const auto maybe_req = engine.consume_confirmation(decision.action_id, true);
    REQUIRE(maybe_req.has_value());
    REQUIRE(maybe_req->epoch_id == 42);
}

TEST_CASE("PolicyEngine fails closed on empty or invalid CLI argument regexes (SEC-02)",
          "[phase3][security][sec02][policy]") {
    ScopedTempDir tmp(L"jarvis_sec02_");

    auto write_json = [&](const std::string& filename, const std::string& content) {
        const std::filesystem::path p = tmp.path / filename;
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        REQUIRE(out.is_open());
        out << content;
        out.flush();
        REQUIRE(out.good());
        return p;
    };

    SECTION("Empty allowed_arg_patterns fails closed unless allow_no_args_only is true") {
        const auto empty_patterns_json = write_json("empty_patterns.json", R"({
  "tier1_gui_apps": [],
  "tier2_cli_binaries": {
    "rg.exe": {
      "allowed_arg_patterns": [],
      "require_confirmation": false
    }
  }
})");

        jarvis::security::PolicyEngine engine;
        REQUIRE(engine.load_allowlist(empty_patterns_json));

        const auto exploit_decision = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::RunCliTool,
            "rg.exe",
            {"--pre=cmd.exe", "foo"},
            "",
            1});
        REQUIRE(exploit_decision.tier == jarvis::security::ActionTier::Tier3Deny);

        const auto empty_argv_decision = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::RunCliTool,
            "rg.exe",
            {},
            "",
            2});
        REQUIRE(empty_argv_decision.tier == jarvis::security::ActionTier::Tier3Deny);
    }

    SECTION("Invalid regex in allowlist fails closed and clears prior rules") {
        const std::filesystem::path valid_allowlist = find_config_file("allowlist.json");
        REQUIRE_FALSE(valid_allowlist.empty());

        jarvis::security::PolicyEngine engine;
        REQUIRE(engine.load_allowlist(valid_allowlist));
        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "rg.exe", {"-n", "foo"}, "", 1})
                    .tier == jarvis::security::ActionTier::Tier1Auto);

        const auto invalid_regex_json = write_json("invalid_regex.json", R"({
  "tier1_gui_apps": [
    { "name": "notepad", "executable": "notepad.exe" }
  ],
  "tier2_cli_binaries": {
    "git.exe": {
      "allowed_arg_patterns": ["^status$"],
      "require_confirmation": true
    },
    "rg.exe": {
      "allowed_arg_patterns": ["[unclosed"],
      "require_confirmation": false
    }
  }
})");

        REQUIRE_FALSE(engine.load_allowlist(invalid_regex_json));

        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "rg.exe", {"-n", "foo"}, "", 2})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "git.exe", {"status"}, "", 3})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::LaunchGuiApp, "notepad.exe", {}, "", 4})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
    }

    SECTION("Explicit allow_no_args_only permits only empty argv") {
        const auto no_args_json = write_json("no_args_only.json", R"({
  "tier1_gui_apps": [],
  "tier2_cli_binaries": {
    "hostname.exe": {
      "allowed_arg_patterns": [],
      "allow_no_args_only": true,
      "require_confirmation": false
    },
    "whoami.exe": {
      "allowed_arg_patterns": [],
      "allow_no_args_only": true,
      "require_confirmation": true
    }
  }
})");

        jarvis::security::PolicyEngine engine;
        REQUIRE(engine.load_allowlist(no_args_json));

        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "hostname.exe", {}, "", 1})
                    .tier == jarvis::security::ActionTier::Tier1Auto);
        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "hostname.exe", {"--help"}, "", 2})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "hostname.exe", {""}, "", 3})
                    .tier == jarvis::security::ActionTier::Tier3Deny);

        const auto whoami_empty = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::RunCliTool, "whoami.exe", {}, "", 4});
        REQUIRE(whoami_empty.tier == jarvis::security::ActionTier::Tier2Confirm);
        REQUIRE_FALSE(whoami_empty.action_id.empty());

        REQUIRE(engine.evaluate(jarvis::security::ActionRequest{
                    jarvis::security::ActionKind::RunCliTool, "whoami.exe", {"/all"}, "", 5})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
    }
}

TEST_CASE("PolicyEngine blocks NTFS junctions, device namespaces, UNC, and enforces dynamic OS directory boundaries (SEC-04)",
          "[phase3][security][sec04][policy]") {
    jarvis::security::PolicyEngine engine;

    const std::wstring sys_root_w = get_env_wide(L"SystemRoot");
    REQUIRE_FALSE(sys_root_w.empty());
    const std::string sys_root = wide_to_utf8_test(sys_root_w);
    const std::filesystem::path system32_dir = std::filesystem::path(sys_root_w) / L"System32";
    REQUIRE(std::filesystem::exists(system32_dir));

    const std::wstring pf_w = get_env_wide(L"ProgramFiles");
    REQUIRE_FALSE(pf_w.empty());
    const std::string pf = wide_to_utf8_test(pf_w);

    SECTION("NTFS directory junction pointing to System32 denies FileMutation and is_protected_path") {
        ScopedTempDir tmp(L"jarvis_sec04_junc_");
        const std::filesystem::path sys32_link = tmp.path / L"sys32_link";
        REQUIRE(create_ntfs_junction(sys32_link, system32_dir));
        tmp.track_junction(sys32_link);

        const std::string existing_child = wide_to_utf8_test((sys32_link / L"cmd.exe").wstring());
        const std::string missing_child =
            wide_to_utf8_test((sys32_link / L"nonexistent_sub" / L"evil.dll").wstring());
        const std::string missing_trailing =
            wide_to_utf8_test((sys32_link / L"nonexistent_sub").wstring()) + "\\";
        const std::string link_exact = wide_to_utf8_test(sys32_link.wstring());
        const std::string link_trailing = link_exact + "\\";

        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, existing_child, 1})
                  .tier == jarvis::security::ActionTier::Tier3Deny);
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, missing_child, 2})
                  .tier == jarvis::security::ActionTier::Tier3Deny);
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, missing_trailing, 3})
                  .tier == jarvis::security::ActionTier::Tier3Deny);
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, link_exact, 4})
                  .tier == jarvis::security::ActionTier::Tier3Deny);
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, link_trailing, 5})
                  .tier == jarvis::security::ActionTier::Tier3Deny);
        CHECK(engine.is_protected_path(missing_child, false));

        // Junction to ProgramFiles must deny FileMutation as well.
        const std::filesystem::path pf_link = tmp.path / L"pf_link";
        REQUIRE(create_ntfs_junction(pf_link, std::filesystem::path(pf_w)));
        tmp.track_junction(pf_link);
        const std::string pf_link_child =
            wide_to_utf8_test((pf_link / L"MissingApp" / L"evil.dll").wstring());
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, pf_link_child, 6})
                  .tier == jarvis::security::ActionTier::Tier3Deny);

        // Broken/dangling junction must fail closed.
        const std::filesystem::path dangling_link = tmp.path / L"dangling_link";
        REQUIRE(create_ntfs_junction(dangling_link, tmp.path / L"does_not_exist"));
        tmp.track_junction(dangling_link);
        const std::string dangling_child =
            wide_to_utf8_test((dangling_link / L"file.txt").wstring());
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, dangling_child, 7})
                  .tier == jarvis::security::ActionTier::Tier3Deny);

        // Positive control: junction to a safe non-protected directory permits Tier-2 FileMutation.
        const std::filesystem::path safe_target = tmp.path / L"safe_target";
        std::filesystem::create_directories(safe_target);
        const std::filesystem::path safe_link = tmp.path / L"safe_link";
        REQUIRE(create_ntfs_junction(safe_link, safe_target));
        tmp.track_junction(safe_link);
        const std::string safe_child = wide_to_utf8_test((safe_link / L"notes.txt").wstring());
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, safe_child, 8})
                  .tier == jarvis::security::ActionTier::Tier2Confirm);
    }

    SECTION("Device namespaces, UNC paths, ADS colons, traversal, and unresolvable drives fail closed") {
        const std::vector<std::string> blocked_paths = {
            "\\\\?\\C:\\Windows\\System32\\cmd.exe",
            "\\\\?\\C:\\Users\\Public\\benign.txt",
            "//?/C:/Users/Public/benign.txt",
            "\\\\.\\GLOBALROOT\\Device\\HarddiskVolume1\\Windows\\win.ini",
            "\\\\.\\C:\\Users\\Public\\benign.txt",
            "\\??\\C:\\Windows\\win.ini",
            "\\??\\C:\\Users\\Public\\benign.txt",
            "/??/C:/Users/Public/benign.txt",
            "\\\\server\\share\\file.txt",
            "//server/share/file.txt",
            "\\\\?\\UNC\\server\\share\\file.txt",
            "C:\\Windows:stream",
            "C:\\Users\\Public\\file.txt:zone.identifier",
            "C:\\Users\\Public\\..\\Windows\\win.ini",
        };

        for (const auto& p : blocked_paths) {
            INFO("Path under test: " << p);
            CHECK(engine.is_protected_path(p, false));
            CHECK(engine.is_protected_path(p, true));
            CHECK(engine.evaluate(jarvis::security::ActionRequest{
                      jarvis::security::ActionKind::FileMutation, "", {"delete"}, p, 1})
                      .tier == jarvis::security::ActionTier::Tier3Deny);
        }

        // Find an unused drive letter to test unresolvable volume fail-closed behavior.
        const DWORD drive_mask = ::GetLogicalDrives();
        for (int i = 25; i >= 0; --i) {
            if ((drive_mask & (1u << i)) == 0) {
                const std::string missing_drive =
                    std::string(1, static_cast<char>('A' + i)) + ":\\nonexistent\\file.txt";
                CHECK(engine.is_protected_path(missing_drive, true));
                CHECK(engine.evaluate(jarvis::security::ActionRequest{
                          jarvis::security::ActionKind::FileMutation, "", {"delete"}, missing_drive, 1})
                          .tier == jarvis::security::ActionTier::Tier3Deny);
                break;
            }
        }
    }

    SECTION("Dynamic OS directory prefixes enforce exact separator boundaries") {
        CHECK(engine.is_protected_path(sys_root, false));
        CHECK(engine.is_protected_path(sys_root + "\\", false));
        CHECK(engine.is_protected_path(sys_root + "/", false));
        CHECK(engine.is_protected_path(sys_root + "\\win.ini", false));

        // Sibling prefix must NOT be falsely blocked.
        const std::string win_backup = sys_root + "Backup\\file.txt";
        const std::string win_old = sys_root + ".old\\file.txt";
        CHECK_FALSE(engine.is_protected_path(win_backup, false));
        CHECK_FALSE(engine.is_protected_path(win_backup, true));
        CHECK_FALSE(engine.is_protected_path(win_old, true));
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation, "", {"delete"}, win_backup, 1})
                  .tier == jarvis::security::ActionTier::Tier2Confirm);

        // %ProgramFiles% exact/child vs sibling and include_program_files flag.
        CHECK(engine.is_protected_path(pf, true));
        CHECK(engine.is_protected_path(pf + "\\", true));
        CHECK(engine.is_protected_path(pf + "\\SomeApp\\app.dll", true));
        CHECK_FALSE(engine.is_protected_path(pf + "Backup\\app.dll", true));
        CHECK_FALSE(engine.is_protected_path(pf + "\\SomeApp\\app.dll", false));

        // %ProgramData% protected for FileMutation, sibling not falsely blocked.
        const std::wstring prog_data_w = get_env_wide(L"ProgramData");
        if (!prog_data_w.empty()) {
            const std::string prog_data = wide_to_utf8_test(prog_data_w);
            CHECK(engine.is_protected_path(prog_data, true));
            CHECK(engine.is_protected_path(prog_data + "\\", true));
            CHECK(engine.is_protected_path(prog_data + "\\Vendor\\state.json", true));
            CHECK_FALSE(engine.is_protected_path(prog_data + "Backup\\state.json", true));
            CHECK(engine.evaluate(jarvis::security::ActionRequest{
                      jarvis::security::ActionKind::FileMutation, "", {"delete"}, prog_data + "\\evil.cfg", 1})
                      .tier == jarvis::security::ActionTier::Tier3Deny);
        }

        // Dynamic environment-variable resolution at PolicyEngine construction time.
        ScopedTempDir tmp(L"jarvis_sec04_dyn_");
        const std::filesystem::path custom_pf = tmp.path / L"CustomProgramFiles";
        const std::filesystem::path custom_pf_sibling = tmp.path / L"CustomProgramFilesBackup";
        std::filesystem::create_directories(custom_pf);
        std::filesystem::create_directories(custom_pf_sibling);

        ScopedEnvVar pf_guard(L"ProgramFiles", custom_pf.wstring());
        jarvis::security::PolicyEngine dynamic_engine;

        const std::string inside_custom_pf =
            wide_to_utf8_test((custom_pf / L"Plugin" / L"mod.dll").wstring());
        const std::string outside_custom_pf =
            wide_to_utf8_test((custom_pf_sibling / L"mod.dll").wstring());
        CHECK(dynamic_engine.is_protected_path(inside_custom_pf, true));
        CHECK_FALSE(dynamic_engine.is_protected_path(outside_custom_pf, true));
    }

    SECTION("canonicalize_path_lower handles >1024-char paths and fails closed directly") {
        ScopedTempDir tmp(L"jarvis_sec04_long_");
        const std::filesystem::path sys32_link = tmp.path / L"sys32_long_link";
        REQUIRE(create_ntfs_junction(sys32_link, system32_dir));
        tmp.track_junction(sys32_link);

        // Non-existent >1024-char tail under System32 junction must resolve and deny.
        std::wstring long_tail;
        while (long_tail.size() <= 1050) {
            long_tail += L"\\segment_1234567890_abcdefghijklmnopqrstuvwxyz_0123456789_padding";
        }
        const std::wstring long_junction_path = sys32_link.wstring() + long_tail + L"\\evil.dll";
        REQUIRE(long_junction_path.size() > 1024);

        const auto canon_junc = jarvis::security::PolicyEngine::canonicalize_path_lower(long_junction_path);
        REQUIRE(canon_junc.has_value());
        CHECK(canon_junc->starts_with(to_lower_wide_test(system32_dir.wstring()) + L"\\"));
        CHECK(canon_junc->size() > 1024);
        CHECK(engine.evaluate(jarvis::security::ActionRequest{
                  jarvis::security::ActionKind::FileMutation,
                  "",
                  {"delete"},
                  wide_to_utf8_test(long_junction_path),
                  1})
                  .tier == jarvis::security::ActionTier::Tier3Deny);

        // Existing >1024-char directory exercises GetFinalPathNameByHandleW dynamic buffer resize.
        std::vector<std::wstring> created_deep_dirs;
        std::wstring deep_dir = tmp.path.wstring();
        const std::wstring seg = L"\\deep_dir_component_1234567890_abcdefghijklmnopqrstuvwxyz";
        while (deep_dir.size() <= 1050) {
            deep_dir += seg;
            const std::wstring ext_dir = L"\\\\?\\" + deep_dir;
            REQUIRE(::CreateDirectoryW(ext_dir.c_str(), nullptr) != FALSE);
            created_deep_dirs.push_back(ext_dir);
        }
        struct DeepDirCleanup {
            std::vector<std::wstring>& dirs;
            ~DeepDirCleanup() {
                for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
                    ::RemoveDirectoryW(it->c_str());
                }
            }
        } deep_cleanup{created_deep_dirs};

        const auto canon_deep =
            jarvis::security::PolicyEngine::canonicalize_path_lower(deep_dir + L"\\leaf.txt");
        REQUIRE(canon_deep.has_value());
        CHECK(canon_deep->size() > 1050);
        CHECK_FALSE(engine.is_protected_path(wide_to_utf8_test(deep_dir + L"\\leaf.txt"), true));

        // Direct fail-closed contract checks.
        CHECK_FALSE(jarvis::security::PolicyEngine::canonicalize_path_lower(L"").has_value());
        CHECK_FALSE(jarvis::security::PolicyEngine::canonicalize_path_lower(L"\\\\?\\C:\\Windows").has_value());
        CHECK_FALSE(jarvis::security::PolicyEngine::canonicalize_path_lower(
                        L"\\\\.\\GLOBALROOT\\Device\\HarddiskVolume1\\Windows\\win.ini")
                        .has_value());
        CHECK_FALSE(jarvis::security::PolicyEngine::canonicalize_path_lower(L"\\??\\C:\\Windows\\win.ini")
                        .has_value());
        CHECK_FALSE(jarvis::security::PolicyEngine::canonicalize_path_lower(L"\\\\server\\share\\file.txt")
                        .has_value());
        CHECK_FALSE(jarvis::security::PolicyEngine::canonicalize_path_lower(L"C:\\Users\\Public\\..\\Windows")
                        .has_value());

        const auto win_no_slash = jarvis::security::PolicyEngine::canonicalize_path_lower(sys_root_w);
        const auto win_trailing = jarvis::security::PolicyEngine::canonicalize_path_lower(sys_root_w + L"\\");
        REQUIRE(win_no_slash.has_value());
        REQUIRE(win_trailing.has_value());
        CHECK(*win_no_slash == *win_trailing);
    }
}

TEST_CASE("PolicyEngine authorizes graceful WM_CLOSE for bare non-critical exes and blocks unsafe CloseApp targets (SEC-03)",
          "[phase3][security][sec03][close_guard]") {
    int confirm_cards_shown = 0;
    jarvis::security::PolicyEngine engine(
        [&](const std::string&, const jarvis::security::ActionRequest&) {
            ++confirm_cards_shown;
        });
    const std::filesystem::path allowlist = find_config_file("allowlist.json");
    REQUIRE_FALSE(allowlist.empty());
    REQUIRE(engine.load_allowlist(allowlist));

    SECTION("Bare non-critical executable authorizes graceful Tier-1 WM_CLOSE without immediate Confirmation Card") {
        const auto decision = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::CloseApp,
            "dirty_window_helper.exe",
            {},
            "",
            10});
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier1Auto);
        REQUIRE(decision.action_id.empty());
        REQUIRE(confirm_cards_shown == 0);
    }

    SECTION("Bare executable remains allowed when CWD is System32") {
        const std::wstring sys_root = get_env_wide(L"SystemRoot");
        REQUIRE_FALSE(sys_root.empty());
        const std::filesystem::path system32_dir = std::filesystem::path(sys_root) / L"System32";
        REQUIRE(std::filesystem::exists(system32_dir));

        ScopedCurrentDirectory cwd_guard(system32_dir);
        const auto decision = engine.evaluate(jarvis::security::ActionRequest{
            jarvis::security::ActionKind::CloseApp,
            "notepad.exe",
            {},
            "",
            11});
        REQUIRE(decision.tier == jarvis::security::ActionTier::Tier1Auto);
        REQUIRE(confirm_cards_shown == 0);
    }

    SECTION("Critical OS process names and non-bare or non-exe targets are denied") {
        for (const std::string& critical_exe : {
                 std::string("csrss.exe"),
                 std::string("CSRSS.EXE"),
                 std::string("lsass.exe"),
                 std::string("wininit.exe"),
                 std::string("explorer.exe"),
                 std::string("svchost.exe"),
                 std::string("services.exe"),
                 std::string("winlogon.exe"),
                 std::string("smss.exe"),
                 std::string("dwm.exe"),
             }) {
            INFO("Critical OS process: " << critical_exe);
            const auto dec = engine.evaluate(jarvis::security::ActionRequest{
                jarvis::security::ActionKind::CloseApp, critical_exe, {}, "", 12});
            REQUIRE(dec.tier == jarvis::security::ActionTier::Tier3Deny);
        }

        for (const std::string& invalid_target : {
                 std::string("C:\\Windows\\System32\\notepad.exe"),
                 std::string("C:\\Users\\Public\\evil.exe"),
                 std::string("..\\evil.exe"),
                 std::string(".\\dirty_window_helper.exe"),
                 std::string("C:notepad.exe"),
                 std::string("notepad"),
                 std::string(""),
                 std::string(".exe"),
                 std::string("notes.txt"),
             }) {
            INFO("Invalid CloseApp target: " << invalid_target);
            const auto dec = engine.evaluate(jarvis::security::ActionRequest{
                jarvis::security::ActionKind::CloseApp, invalid_target, {}, "", 13});
            REQUIRE(dec.tier == jarvis::security::ActionTier::Tier3Deny);
        }
        REQUIRE(confirm_cards_shown == 0);
    }
}

TEST_CASE("CloseApp runs WM_CLOSE first with 2.5s guard before escalating and closes clean windows without confirmation (SEC-03)",
          "[phase3][security][sec03][close_guard]") {
    const std::filesystem::path helper_exe = find_dirty_window_helper();
    REQUIRE(std::filesystem::exists(helper_exe));

    auto wait_visible = [](DWORD pid) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            WindowProbe probe{pid, false};
            ::EnumWindows(probe_visible_window, reinterpret_cast<LPARAM>(&probe));
            if (probe.found_visible) {
                return true;
            }
            std::this_thread::yield();
        }
        return false;
    };

    SECTION("Dirty window rejects WM_CLOSE, waits >= 2400ms, and does not auto-terminate") {
        jarvis::security::JobSandbox sandbox;
        REQUIRE(sandbox.configure(256));
        jarvis::security::ProcessLauncher launcher(sandbox);

        const DWORD dirty_pid = spawn_helper_in_sandbox(helper_exe, sandbox);
        REQUIRE(dirty_pid != 0);
        REQUIRE(wait_visible(dirty_pid));

        int confirm_cards_shown = 0;
        jarvis::security::PolicyEngine engine(
            [&](const std::string&, const jarvis::security::ActionRequest&) {
                ++confirm_cards_shown;
            });
        const std::filesystem::path allowlist = find_config_file("allowlist.json");
        REQUIRE_FALSE(allowlist.empty());
        REQUIRE(engine.load_allowlist(allowlist));

        const jarvis::security::ActionRequest req{
            jarvis::security::ActionKind::CloseApp,
            "dirty_window_helper.exe",
            {},
            "",
            77};
        const auto eval_decision = engine.evaluate(req);
        REQUIRE(eval_decision.tier == jarvis::security::ActionTier::Tier1Auto);
        REQUIRE(confirm_cards_shown == 0);

        const auto t0 = std::chrono::steady_clock::now();
        const auto outcome = launcher.close_app_by_name_or_escalate(L"dirty_window_helper.exe");
        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        REQUIRE(waited_ms >= 2400);
        REQUIRE(outcome == jarvis::security::CloseOutcome::NeedsForceKillConfirmation);

        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, dirty_pid);
        REQUIRE(proc != nullptr);
        DWORD exit_code = 0;
        REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
        REQUIRE(exit_code == STILL_ACTIVE);
        REQUIRE(launcher.force_terminate_confirmed(dirty_pid));
        REQUIRE(::WaitForSingleObject(proc, 3000) == WAIT_OBJECT_0);
        ::CloseHandle(proc);
    }

    SECTION("Clean-closing window closes via WM_CLOSE with zero confirmation and zero TerminateProcess") {
        jarvis::security::JobSandbox sandbox;
        REQUIRE(sandbox.configure(256));
        jarvis::security::ProcessLauncher launcher(sandbox);

        const DWORD clean_pid = spawn_helper_in_sandbox(helper_exe, sandbox, L"--clean-close");
        REQUIRE(clean_pid != 0);
        REQUIRE(wait_visible(clean_pid));

        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, clean_pid);
        REQUIRE(proc != nullptr);

        int confirm_cards_shown = 0;
        jarvis::security::PolicyEngine engine(
            [&](const std::string&, const jarvis::security::ActionRequest&) {
                ++confirm_cards_shown;
            });

        const jarvis::security::ActionRequest req{
            jarvis::security::ActionKind::CloseApp,
            "dirty_window_helper.exe",
            {},
            "",
            88};
        const auto eval_decision = engine.evaluate(req);
        REQUIRE(eval_decision.tier == jarvis::security::ActionTier::Tier1Auto);
        REQUIRE(confirm_cards_shown == 0);

        const auto outcome = launcher.close_app_by_name_or_escalate(L"dirty_window_helper.exe");
        REQUIRE(outcome == jarvis::security::CloseOutcome::ClosedCleanly);
        REQUIRE(confirm_cards_shown == 0);
        REQUIRE(::WaitForSingleObject(proc, 3000) == WAIT_OBJECT_0);
        DWORD exit_code = 999;
        REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
        REQUIRE(exit_code == 0);
        ::CloseHandle(proc);
    }
}

TEST_CASE("PolicyEngine issues and consumes PID-pinned force-kill confirmations (SEC-03)",
          "[phase3][security][sec03][close_guard]") {
    std::string card_id;
    jarvis::security::ActionRequest card_req;
    jarvis::security::PolicyEngine engine(
        [&](const std::string& id, const jarvis::security::ActionRequest& req) {
            card_id = id;
            card_req = req;
        });

    const jarvis::security::ActionRequest valid_req{
        jarvis::security::ActionKind::CloseApp, "dirty_window_helper.exe", {}, "", 55};
    const FILETIME valid_ft{12345u, 67890u};

    SECTION("Rejects empty, invalid, critical-OS, or mismatched pinned PIDs") {
        REQUIRE(engine.issue_force_kill_confirmation(valid_req, {}).tier ==
                jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.issue_force_kill_confirmation(
                    valid_req,
                    {jarvis::security::PinnedPid{0, valid_ft, "dirty_window_helper.exe"}})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.issue_force_kill_confirmation(
                    valid_req,
                    {jarvis::security::PinnedPid{1234, FILETIME{0, 0}, "dirty_window_helper.exe"}})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.issue_force_kill_confirmation(
                    valid_req,
                    {jarvis::security::PinnedPid{1234, valid_ft, "other.exe"}})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.issue_force_kill_confirmation(
                    jarvis::security::ActionRequest{
                        jarvis::security::ActionKind::CloseApp, "explorer.exe", {}, "", 55},
                    {jarvis::security::PinnedPid{1234, valid_ft, "explorer.exe"}})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(engine.issue_force_kill_confirmation(
                    jarvis::security::ActionRequest{
                        jarvis::security::ActionKind::LaunchGuiApp, "notepad.exe", {}, "", 55},
                    {jarvis::security::PinnedPid{1234, valid_ft, "notepad.exe"}})
                    .tier == jarvis::security::ActionTier::Tier3Deny);
        REQUIRE(card_id.empty());
    }

    SECTION("Issues single-use confirmation storing pinned PIDs and creation times") {
        const auto dec = engine.issue_force_kill_confirmation(
            valid_req,
            {jarvis::security::PinnedPid{4321, valid_ft, "dirty_window_helper.exe"}});
        REQUIRE(dec.tier == jarvis::security::ActionTier::Tier2Confirm);
        REQUIRE_FALSE(dec.action_id.empty());
        REQUIRE(card_id == dec.action_id);
        REQUIRE(card_req.executable == "dirty_window_helper.exe");
        REQUIRE(card_req.argv == std::vector<std::string>{"--force-close", "--pid=4321"});

        const auto pending = engine.consume_pending_action(dec.action_id, true);
        REQUIRE(pending.has_value());
        REQUIRE(pending->request.epoch_id == 55);
        REQUIRE(pending->pinned_pids.size() == 1);
        REQUIRE(pending->pinned_pids[0].pid == 4321);
        REQUIRE(pending->pinned_pids[0].creation_time.dwLowDateTime == valid_ft.dwLowDateTime);
        REQUIRE(pending->pinned_pids[0].creation_time.dwHighDateTime == valid_ft.dwHighDateTime);
        REQUIRE(pending->pinned_pids[0].expected_exe_name == "dirty_window_helper.exe");

        // Single-use guarantee: replay returns nullopt.
        REQUIRE_FALSE(engine.consume_pending_action(dec.action_id, true).has_value());
    }
}

TEST_CASE("AppController enforces CloseApp 2.5s WM_CLOSE guard, PID-pinned confirmation, and PID-reuse protection end-to-end (SEC-03)",
          "[phase3][security][sec03][close_guard]") {
    const std::filesystem::path helper_exe = find_dirty_window_helper();
    REQUIRE(std::filesystem::exists(helper_exe));

    auto wait_visible = [](DWORD pid) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            WindowProbe probe{pid, false};
            ::EnumWindows(probe_visible_window, reinterpret_cast<LPARAM>(&probe));
            if (probe.found_visible) {
                return true;
            }
            std::this_thread::yield();
        }
        return false;
    };

    jarvis::AppController controller;
    REQUIRE(controller.initialize(true));

    struct ConfirmRecord {
        std::string action_id;
        std::string executable;
        QStringList argv;
    };
    std::vector<ConfirmRecord> confirmations;
    std::vector<nlohmann::json> emitted_msgs;

    QObject::connect(
        &controller,
        &jarvis::AppController::confirmation_requested,
        [&](const QString& action_id, const QString& executable, const QStringList& argv) {
            confirmations.push_back(ConfirmRecord{
                action_id.toStdString(),
                executable.toStdString(),
                argv});
        });
    QObject::connect(
        &controller,
        &jarvis::AppController::control_message_emitted,
        [&](const QString& json_qstr) {
            const auto parsed = nlohmann::json::parse(json_qstr.toStdString(), nullptr, false);
            if (!parsed.is_discarded()) {
                emitted_msgs.push_back(parsed);
            }
        });

    SECTION("Dirty window waits >= 2400ms, escalates pinned to exact PID, and approval spares newer instance") {
        jarvis::security::JobSandbox sandbox;
        REQUIRE(sandbox.configure(256));
        jarvis::security::ProcessLauncher launcher(sandbox);

        const DWORD pid1 = spawn_helper_in_sandbox(helper_exe, sandbox);
        REQUIRE(pid1 != 0);
        REQUIRE(wait_visible(pid1));
        HANDLE proc1 = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid1);
        REQUIRE(proc1 != nullptr);

        const auto t0 = std::chrono::steady_clock::now();
        controller.handle_ctrl_json(
            R"({"type":"tool_request","kind":"close_app","executable":"dirty_window_helper.exe","epoch_id":77})");
        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();

        REQUIRE(waited_ms >= 2400);
        REQUIRE(confirmations.size() == 1);
        const std::string action_id = confirmations[0].action_id;
        REQUIRE_FALSE(action_id.empty());
        REQUIRE(confirmations[0].executable == "dirty_window_helper.exe");
        REQUIRE(confirmations[0].argv.contains(QStringLiteral("--force-close")));
        REQUIRE(confirmations[0].argv.contains(QStringLiteral("--pid=%1").arg(pid1)));

        // Must NOT auto-terminate before Confirmation Card approval.
        DWORD exit1 = 0;
        REQUIRE(::GetExitCodeProcess(proc1, &exit1) != FALSE);
        REQUIRE(exit1 == STILL_ACTIVE);

        // Spawn a second dirty_window_helper.exe AFTER escalation while confirmation is pending.
        const DWORD pid2 = spawn_helper_in_sandbox(helper_exe, sandbox);
        REQUIRE(pid2 != 0);
        REQUIRE(pid2 != pid1);
        REQUIRE(wait_visible(pid2));
        HANDLE proc2 = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid2);
        REQUIRE(proc2 != nullptr);

        emitted_msgs.clear();
        controller.handle_confirmation_decision(action_id, true);

        // Only pinned pid1 is terminated; pid2 survives untouched.
        REQUIRE(::WaitForSingleObject(proc1, 3000) == WAIT_OBJECT_0);
        DWORD exit2 = 0;
        REQUIRE(::GetExitCodeProcess(proc2, &exit2) != FALSE);
        REQUIRE(exit2 == STILL_ACTIVE);
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("type", "") == "tool_result");
        REQUIRE(emitted_msgs[0].value("status", "") == "closed");
        REQUIRE(emitted_msgs[0].value("epoch_id", std::uint64_t{0}) == 77);
        REQUIRE(emitted_msgs[0].value("action_id", "") == action_id);

        // Replay of the same single-use action_id must be rejected and spare pid2.
        emitted_msgs.clear();
        controller.handle_confirmation_decision(action_id, true);
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("status", "") == "rejected");
        REQUIRE(::GetExitCodeProcess(proc2, &exit2) != FALSE);
        REQUIRE(exit2 == STILL_ACTIVE);

        REQUIRE(launcher.force_terminate_confirmed(pid2));
        REQUIRE(::WaitForSingleObject(proc2, 3000) == WAIT_OBJECT_0);
        ::CloseHandle(proc1);
        ::CloseHandle(proc2);
    }

    SECTION("Clean-closing window closes via WM_CLOSE with zero Confirmation Card and zero TerminateProcess") {
        jarvis::security::JobSandbox sandbox;
        REQUIRE(sandbox.configure(256));

        const DWORD clean_pid = spawn_helper_in_sandbox(helper_exe, sandbox, L"--clean-close");
        REQUIRE(clean_pid != 0);
        REQUIRE(wait_visible(clean_pid));
        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, clean_pid);
        REQUIRE(proc != nullptr);

        controller.handle_ctrl_json(
            R"({"type":"tool_request","kind":"close_app","executable":"dirty_window_helper.exe","epoch_id":88})");

        REQUIRE(confirmations.empty());
        REQUIRE(::WaitForSingleObject(proc, 3000) == WAIT_OBJECT_0);
        DWORD exit_code = 999;
        REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
        REQUIRE(exit_code == 0);
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("type", "") == "tool_result");
        REQUIRE(emitted_msgs[0].value("status", "") == "closed");
        REQUIRE(emitted_msgs[0].value("epoch_id", std::uint64_t{0}) == 88);
        ::CloseHandle(proc);
    }

    SECTION("PID reuse (creation time mismatch) prevents terminating an unrelated process") {
        jarvis::security::JobSandbox sandbox;
        REQUIRE(sandbox.configure(256));
        jarvis::security::ProcessLauncher launcher(sandbox);

        const DWORD unrelated_pid = spawn_helper_in_sandbox(helper_exe, sandbox);
        REQUIRE(unrelated_pid != 0);
        REQUIRE(wait_visible(unrelated_pid));
        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, unrelated_pid);
        REQUIRE(proc != nullptr);

        const auto real_ct = jarvis::security::ProcessLauncher::query_process_creation_time(
            unrelated_pid, L"dirty_window_helper.exe");
        REQUIRE(real_ct.has_value());

        FILETIME stale_ct = *real_ct;
        stale_ct.dwLowDateTime ^= 0x00010001u;
        if (stale_ct.dwLowDateTime == 0 && stale_ct.dwHighDateTime == 0) {
            stale_ct.dwLowDateTime = 1u;
        }

        // Direct ProcessLauncher creation-time and exe-name guards.
        REQUIRE_FALSE(launcher.force_terminate_confirmed(
            unrelated_pid, stale_ct, L"dirty_window_helper.exe"));
        REQUIRE_FALSE(launcher.force_terminate_confirmed(
            unrelated_pid, *real_ct, L"unrelated_app.exe"));

        // AppController confirmation pinned to stale creation time must not terminate unrelated_pid.
        const auto dec = controller.policy_engine().issue_force_kill_confirmation(
            jarvis::security::ActionRequest{
                jarvis::security::ActionKind::CloseApp,
                "dirty_window_helper.exe",
                {},
                "",
                91},
            {jarvis::security::PinnedPid{unrelated_pid, stale_ct, "dirty_window_helper.exe"}});
        REQUIRE(dec.tier == jarvis::security::ActionTier::Tier2Confirm);

        emitted_msgs.clear();
        controller.handle_confirmation_decision(dec.action_id, true);
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("status", "") == "not_found");

        DWORD exit_code = 0;
        REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
        REQUIRE(exit_code == STILL_ACTIVE);

        // Matching creation time + exe name terminates cleanly.
        REQUIRE(launcher.force_terminate_confirmed(
            unrelated_pid, *real_ct, L"dirty_window_helper.exe"));
        REQUIRE(::WaitForSingleObject(proc, 3000) == WAIT_OBJECT_0);
        ::CloseHandle(proc);
    }

    SECTION("Rejecting Confirmation Card preserves lingering process and invalidates action_id") {
        jarvis::security::JobSandbox sandbox;
        REQUIRE(sandbox.configure(256));
        jarvis::security::ProcessLauncher launcher(sandbox);

        const DWORD dirty_pid = spawn_helper_in_sandbox(helper_exe, sandbox);
        REQUIRE(dirty_pid != 0);
        REQUIRE(wait_visible(dirty_pid));
        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, dirty_pid);
        REQUIRE(proc != nullptr);

        controller.handle_ctrl_json(
            R"({"type":"tool_request","kind":"close_app","executable":"dirty_window_helper.exe","epoch_id":92})");
        REQUIRE(confirmations.size() == 1);
        const std::string action_id = confirmations[0].action_id;

        emitted_msgs.clear();
        controller.handle_confirmation_decision(action_id, false);
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("status", "") == "rejected");

        DWORD exit_code = 0;
        REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
        REQUIRE(exit_code == STILL_ACTIVE);

        emitted_msgs.clear();
        controller.handle_confirmation_decision(action_id, true);
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("status", "") == "rejected");
        REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
        REQUIRE(exit_code == STILL_ACTIVE);

        REQUIRE(launcher.force_terminate_confirmed(dirty_pid));
        REQUIRE(::WaitForSingleObject(proc, 3000) == WAIT_OBJECT_0);
        ::CloseHandle(proc);
    }

    SECTION("Denied CloseApp target emits denied status without Confirmation Card") {
        controller.handle_ctrl_json(
            R"({"type":"tool_request","kind":"close_app","executable":"csrss.exe","epoch_id":99})");
        REQUIRE(confirmations.empty());
        REQUIRE(emitted_msgs.size() == 1);
        REQUIRE(emitted_msgs[0].value("type", "") == "tool_result");
        REQUIRE(emitted_msgs[0].value("status", "") == "denied");
        REQUIRE(emitted_msgs[0].value("epoch_id", std::uint64_t{0}) == 99);
    }

    controller.shutdown();
}

TEST_CASE("Phase 3: PolicyEngine enforces tier3_blocked_metacharacters and tier3_protected_paths from allowlist.json",
          "[phase3][policy][cfg01]") {
    const std::filesystem::path temp_allowlist =
        std::filesystem::temp_directory_path() / "jarvis_cfg01_allowlist_test.json";
    {
        std::ofstream out(temp_allowlist, std::ios::trunc);
        REQUIRE(out.is_open());
        out << R"({
            "tier1_gui_apps": [
                { "name": "notepad", "executable": "notepad.exe" }
            ],
            "tier2_cli_binaries": {
                "git.exe": {
                    "allowed_arg_patterns": ["^status$"],
                    "require_confirmation": false
                }
            },
            "tier3_blocked_metacharacters": ["^"],
            "tier3_protected_paths": ["C:\\JarvisTestSecrets"]
        })";
    }

    jarvis::security::PolicyEngine engine;
    REQUIRE(engine.load_allowlist(temp_allowlist));

    std::error_code ec;
    std::filesystem::remove(temp_allowlist, ec);

    REQUIRE(engine.has_shell_metacharacters("foo^bar"));
    const auto meta_dec = engine.evaluate(jarvis::security::ActionRequest{
        jarvis::security::ActionKind::RunCliTool,
        "git.exe",
        {"foo^bar"},
        "",
        1});
    REQUIRE(meta_dec.tier == jarvis::security::ActionTier::Tier3Deny);

    REQUIRE(engine.is_protected_path("C:\\JarvisTestSecrets\\keys.txt"));
    const auto path_dec = engine.evaluate(jarvis::security::ActionRequest{
        jarvis::security::ActionKind::FileMutation,
        "",
        {},
        "C:\\JarvisTestSecrets\\keys.txt",
        2});
    REQUIRE(path_dec.tier == jarvis::security::ActionTier::Tier3Deny);
}
