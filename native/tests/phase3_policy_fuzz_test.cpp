#include "jarvis/security/job_sandbox.hpp"
#include "jarvis/security/policy_engine.hpp"
#include "jarvis/security/process_launcher.hpp"
#include "jarvis/system/everything_ipc.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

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

TEST_CASE("Phase 3: Windowed process rejecting WM_CLOSE waits 2.5s and escalates without TerminateProcess",
          "[phase3][security][close_guard]") {
    jarvis::security::JobSandbox sandbox;
    REQUIRE(sandbox.configure(256));

    const std::filesystem::path helper_exe = find_dirty_window_helper();
    REQUIRE(std::filesystem::exists(helper_exe));

    jarvis::security::ProcessLauncher launcher(sandbox);
    const auto launched = launcher.launch(helper_exe.wstring(), {}, false);
    REQUIRE(launched.launched);

    // Wait until helper window is visible before posting WM_CLOSE.
    const auto win_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool visible = false;
    while (std::chrono::steady_clock::now() < win_deadline) {
        WindowProbe probe{launched.pid, false};
        ::EnumWindows(probe_visible_window, reinterpret_cast<LPARAM>(&probe));
        if (probe.found_visible) {
            visible = true;
            break;
        }
        std::this_thread::yield();
    }
    REQUIRE(visible);

    const auto t0 = std::chrono::steady_clock::now();
    const auto outcome = launcher.close_gracefully_or_escalate(launched.pid);
    const auto t1 = std::chrono::steady_clock::now();
    const auto waited_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    REQUIRE(waited_ms >= 2400);
    REQUIRE(outcome == jarvis::security::CloseOutcome::NeedsForceKillConfirmation);

    // Verify child process is still alive (not killed automatically).
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, launched.pid);
    REQUIRE(proc != nullptr);
    DWORD exit_code = 0;
    REQUIRE(::GetExitCodeProcess(proc, &exit_code) != FALSE);
    REQUIRE(exit_code == STILL_ACTIVE);
    ::CloseHandle(proc);

    REQUIRE(launcher.force_terminate_confirmed(launched.pid));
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
