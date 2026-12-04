#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::security {

enum class ActionTier {
    Tier1Auto = 1,
    Tier2Confirm = 2,
    Tier3Deny = 3,
};

enum class ActionKind {
    LaunchGuiApp,
    RunCliTool,
    CloseApp,
    FileMutation,
    ReadOnlyQuery,
    VolumeMedia,
};

struct ActionRequest {
    ActionKind kind{ActionKind::RunCliTool};
    std::string executable;
    std::vector<std::string> argv;
    std::string target_path;
    std::uint64_t epoch_id{0};
};

struct PolicyDecision {
    ActionTier tier{ActionTier::Tier3Deny};
    std::string action_id;  // Non-empty single-use UUID for Tier 2
    std::string reason;
};

struct PinnedPid {
    std::uint32_t pid{0};
    FILETIME creation_time{};
    std::string expected_exe_name;
};

struct PendingAction {
    ActionRequest request;
    std::vector<PinnedPid> pinned_pids;
};

/// 3-Tier OS action policy validator with static shell-metacharacter,
/// path-traversal, and Win32-canonicalized protected-directory rejection.
class PolicyEngine {
public:
    using ConfirmCardCallback = std::function<void(
        const std::string& action_id,
        const ActionRequest& request)>;
    using AuditCallback = std::function<void(
        const ActionRequest& request,
        const PolicyDecision& decision)>;

    explicit PolicyEngine(
        ConfirmCardCallback on_confirm_card = {},
        AuditCallback on_audit = {}) noexcept;

    void set_callbacks(ConfirmCardCallback on_confirm_card, AuditCallback on_audit) noexcept;

    [[nodiscard]] bool load_allowlist(const std::filesystem::path& allowlist_json);
    [[nodiscard]] PolicyDecision evaluate(const ActionRequest& request);

    /// Issues a single-use Tier-2 force-close confirmation pinned to exact lingering PIDs
    /// (with GetProcessTimes creation timestamps) after graceful WM_CLOSE + 2.5s wait fails.
    [[nodiscard]] PolicyDecision issue_force_kill_confirmation(
        const ActionRequest& request,
        std::vector<PinnedPid> pinned_pids);

    /// Single-use Tier-2 confirmation lookup & consumption (includes pinned PIDs for CloseApp).
    [[nodiscard]] std::optional<PendingAction> consume_pending_action(
        const std::string& action_id,
        bool approved);

    /// Single-use Tier-2 confirmation lookup & consumption.
    [[nodiscard]] std::optional<ActionRequest> consume_confirmation(
        const std::string& action_id,
        bool approved);

    [[nodiscard]] bool has_shell_metacharacters(std::string_view input) const noexcept;
    [[nodiscard]] bool is_protected_path(
        std::string_view path_or_exe,
        bool include_program_files = false) const;
    [[nodiscard]] bool has_path_traversal(std::string_view input) const noexcept;
    [[nodiscard]] static bool is_bare_filename(std::string_view executable) noexcept;
    [[nodiscard]] static std::optional<std::wstring> canonicalize_path_lower(
        std::wstring_view path);

private:
    struct CliRule {
        std::vector<std::regex> allowed_arg_patterns;
        bool require_confirmation{true};
        bool allow_no_args_only{false};
    };

    static std::string to_lower_ascii(std::string_view s);
    static std::string basename_lower(std::string_view path);
    static std::string join_argv(const std::vector<std::string>& argv);
    static std::string generate_uuid_v4();
    void init_default_protected_prefixes();
    [[nodiscard]] static bool is_critical_os_process(std::string_view exe_lower) noexcept;
    [[nodiscard]] std::optional<std::string> validate_close_app_request(
        const ActionRequest& request,
        std::string& out_exe_lower) const;
    PolicyDecision finish_decision(const ActionRequest& request, PolicyDecision decision);

    ConfirmCardCallback on_confirm_card_;
    AuditCallback on_audit_;
    std::unordered_set<std::string> tier1_apps_;
    std::unordered_map<std::string, CliRule> tier2_cli_;
    std::vector<std::string> blocked_metacharacters_;
    std::vector<std::wstring> core_protected_prefixes_;
    std::vector<std::wstring> mutation_protected_prefixes_;

    std::mutex pending_mu_;
    std::unordered_map<std::string, PendingAction> pending_actions_;
};

}  // namespace jarvis::security
