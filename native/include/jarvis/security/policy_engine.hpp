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

    /// Single-use Tier-2 confirmation lookup & consumption.
    [[nodiscard]] std::optional<ActionRequest> consume_confirmation(
        const std::string& action_id,
        bool approved);

    [[nodiscard]] bool has_shell_metacharacters(std::string_view input) const noexcept;
    [[nodiscard]] bool is_protected_path(
        std::string_view path_or_exe,
        bool include_program_files = false) const;
    [[nodiscard]] bool has_path_traversal(std::string_view input) const noexcept;

private:
    struct CliRule {
        std::vector<std::regex> allowed_arg_patterns;
        bool require_confirmation{true};
    };

    static std::string to_lower_ascii(std::string_view s);
    static std::string basename_lower(std::string_view path);
    static std::string canonicalize_path_lower(std::string_view path);
    static std::string join_argv(const std::vector<std::string>& argv);
    static std::string generate_uuid_v4();
    PolicyDecision finish_decision(const ActionRequest& request, PolicyDecision decision);

    ConfirmCardCallback on_confirm_card_;
    AuditCallback on_audit_;
    std::unordered_set<std::string> tier1_apps_;
    std::unordered_map<std::string, CliRule> tier2_cli_;
    std::vector<std::string> core_protected_prefixes_{
        "c:\\windows",
        "c:/windows",
        "system32",
        "syswow64",
        "windowsapps",
    };
    std::vector<std::string> mutation_protected_prefixes_{
        "c:\\program files",
        "c:\\program files (x86)",
        "c:/program files",
        "c:/program files (x86)",
    };

    std::mutex pending_mu_;
    std::unordered_map<std::string, ActionRequest> pending_actions_;
};

}  // namespace jarvis::security
