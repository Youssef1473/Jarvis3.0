#pragma once

#include "jarvis/security/job_sandbox.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::security {

enum class CloseOutcome {
    ClosedCleanly,
    EscalateTier2Confirm,
    NeedsForceKillConfirmation = EscalateTier2Confirm,
    ProcessNotFound,
};

struct LaunchResult {
    bool launched{false};
    DWORD pid{0};
    DWORD exit_code{0};
    bool timed_out{false};
};

/// CreateProcessW explicit lpApplicationName + argv launcher and 2.5s WM_CLOSE guard.
class ProcessLauncher {
public:
    static constexpr DWORD kGracefulCloseWaitMs = 2500;

    explicit ProcessLauncher(JobSandbox& sandbox) noexcept : sandbox_(sandbox) {}

    [[nodiscard]] LaunchResult launch(
        const std::wstring& executable,
        const std::vector<std::wstring>& argv,
        bool wait_for_exit = false,
        DWORD timeout_ms = 5000);

    [[nodiscard]] std::vector<DWORD> find_pids_by_name(std::wstring_view exe_name) const;

    /// Posts WM_CLOSE to all top-level windows of `pid` and waits up to 2.5 seconds.
    /// Never calls TerminateProcess automatically; returns EscalateTier2Confirm if still alive.
    [[nodiscard]] CloseOutcome close_gracefully_or_escalate(
        DWORD pid,
        DWORD wait_ms = kGracefulCloseWaitMs) const;

    [[nodiscard]] CloseOutcome close_app_by_name_or_escalate(
        std::wstring_view exe_name,
        DWORD wait_ms = kGracefulCloseWaitMs) const;

    /// Invoked only after explicit Tier-2 Confirmation Card approval.
    [[nodiscard]] bool force_terminate_confirmed(DWORD pid) const;

private:
    static std::wstring resolve_executable_path(const std::wstring& executable);
    static std::wstring build_command_line(
        const std::wstring& executable,
        const std::vector<std::wstring>& argv);

    JobSandbox& sandbox_;
};

}  // namespace jarvis::security
