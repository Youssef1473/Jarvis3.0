#include "jarvis/security/policy_engine.hpp"

#include <nlohmann/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <utility>

namespace jarvis::security {

PolicyEngine::PolicyEngine(
    ConfirmCardCallback on_confirm_card,
    AuditCallback on_audit) noexcept
    : on_confirm_card_(std::move(on_confirm_card)),
      on_audit_(std::move(on_audit)) {
    tier1_apps_ = {"notepad.exe", "calc.exe", "explorer.exe", "msedge.exe"};
}

void PolicyEngine::set_callbacks(
    ConfirmCardCallback on_confirm_card,
    AuditCallback on_audit) noexcept {
    on_confirm_card_ = std::move(on_confirm_card);
    on_audit_ = std::move(on_audit);
}

std::string PolicyEngine::to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string PolicyEngine::basename_lower(std::string_view path) {
    const std::size_t pos = path.find_last_of("\\/");
    const std::string_view base = (pos == std::string_view::npos) ? path : path.substr(pos + 1);
    return to_lower_ascii(base);
}

std::string PolicyEngine::canonicalize_path_lower(std::string_view path) {
    if (path.empty()) {
        return {};
    }

    const int wlen = ::MultiByteToWideChar(
        CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
    if (wlen <= 0) {
        return to_lower_ascii(path);
    }

    std::wstring wpath(static_cast<std::size_t>(wlen), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, path.data(), static_cast<int>(path.size()), wpath.data(), wlen);

    std::wstring full(1024, L'\0');
    DWORD full_len = ::GetFullPathNameW(
        wpath.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (full_len == 0 || full_len >= full.size()) {
        return to_lower_ascii(path);
    }
    full.resize(full_len);

    // Resolve 8.3 short paths (e.g., PROGRA~1 -> Program Files) by expanding
    // the deepest existing ancestor even when the leaf path does not exist yet.
    std::filesystem::path probe(full);
    std::vector<std::filesystem::path> missing_tail;
    std::error_code ec;
    while (!probe.empty() && !std::filesystem::exists(probe, ec)) {
        const auto name = probe.filename();
        const auto parent = probe.parent_path();
        if (parent == probe || name.empty()) {
            break;
        }
        missing_tail.push_back(name);
        probe = parent;
    }
    if (!probe.empty() && std::filesystem::exists(probe, ec)) {
        std::wstring long_buf(1024, L'\0');
        const DWORD long_len = ::GetLongPathNameW(
            probe.c_str(), long_buf.data(), static_cast<DWORD>(long_buf.size()));
        if (long_len > 0 && long_len < long_buf.size()) {
            long_buf.resize(long_len);
            std::filesystem::path resolved(std::move(long_buf));
            for (auto it = missing_tail.rbegin(); it != missing_tail.rend(); ++it) {
                resolved /= *it;
            }
            full = resolved.wstring();
        }
    }

    const int ulen = ::WideCharToMultiByte(
        CP_UTF8, 0, full.data(), static_cast<int>(full.size()), nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) {
        return to_lower_ascii(path);
    }
    std::string utf8(static_cast<std::size_t>(ulen), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, full.data(), static_cast<int>(full.size()), utf8.data(), ulen, nullptr, nullptr);
    return to_lower_ascii(utf8);
}

std::string PolicyEngine::join_argv(const std::vector<std::string>& argv) {
    std::string joined;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) {
            joined.push_back(' ');
        }
        joined.append(argv[i]);
    }
    return joined;
}

std::string PolicyEngine::generate_uuid_v4() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<std::uint64_t> dist;
    const std::uint64_t hi = dist(gen);
    const std::uint64_t lo = dist(gen);

    std::ostringstream oss;
    oss << std::hex << std::setfill('0')
        << std::setw(8) << static_cast<std::uint32_t>(hi >> 32) << '-'
        << std::setw(4) << static_cast<std::uint16_t>((hi >> 16) & 0xFFFF) << '-'
        << std::setw(4) << static_cast<std::uint16_t>(((hi & 0x0FFF) | 0x4000)) << '-'
        << std::setw(4) << static_cast<std::uint16_t>(((lo >> 48) & 0x3FFF) | 0x8000) << '-'
        << std::setw(12) << (lo & 0x0000FFFFFFFFFFFFULL);
    return oss.str();
}

bool PolicyEngine::load_allowlist(const std::filesystem::path& allowlist_json) {
    std::ifstream in(allowlist_json);
    if (!in.is_open()) {
        return false;
    }

    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return false;
    }

    std::unordered_set<std::string> next_tier1;
    if (doc.contains("tier1_gui_apps") && doc["tier1_gui_apps"].is_array()) {
        for (const auto& entry : doc["tier1_gui_apps"]) {
            if (entry.is_object() && entry.contains("executable") && entry["executable"].is_string()) {
                next_tier1.insert(to_lower_ascii(entry["executable"].get<std::string>()));
            } else if (entry.is_string()) {
                next_tier1.insert(to_lower_ascii(entry.get<std::string>()));
            }
        }
    }

    std::unordered_map<std::string, CliRule> next_tier2;
    if (doc.contains("tier2_cli_binaries") && doc["tier2_cli_binaries"].is_object()) {
        for (auto it = doc["tier2_cli_binaries"].begin(); it != doc["tier2_cli_binaries"].end(); ++it) {
            if (!it.value().is_object()) {
                continue;
            }
            CliRule rule{};
            rule.require_confirmation = it.value().value("require_confirmation", true);
            if (it.value().contains("allowed_arg_patterns") && it.value()["allowed_arg_patterns"].is_array()) {
                for (const auto& pat : it.value()["allowed_arg_patterns"]) {
                    if (pat.is_string()) {
                        try {
                            rule.allowed_arg_patterns.emplace_back(pat.get<std::string>());
                        } catch (...) {
                        }
                    }
                }
            }
            next_tier2.emplace(to_lower_ascii(it.key()), std::move(rule));
        }
    }

    if (!next_tier1.empty()) {
        tier1_apps_ = std::move(next_tier1);
    }
    if (!next_tier2.empty()) {
        tier2_cli_ = std::move(next_tier2);
    }
    return true;
}

bool PolicyEngine::has_shell_metacharacters(std::string_view input) const noexcept {
    constexpr std::string_view kForbiddenChars = ";&|><`$(){}\n\r";
    if (input.find_first_of(kForbiddenChars) != std::string_view::npos) {
        return true;
    }
    if (input.find("&&") != std::string_view::npos ||
        input.find("||") != std::string_view::npos ||
        input.find("$(") != std::string_view::npos) {
        return true;
    }
    return false;
}

bool PolicyEngine::has_path_traversal(std::string_view input) const noexcept {
    return input.find("..") != std::string_view::npos;
}

bool PolicyEngine::is_protected_path(
    std::string_view path_or_exe,
    bool include_program_files) const {
    if (path_or_exe.empty()) {
        return false;
    }
    const std::string raw_lower = to_lower_ascii(path_or_exe);
    const std::string canon_lower = canonicalize_path_lower(path_or_exe);

    for (const auto& prefix : core_protected_prefixes_) {
        if (raw_lower.find(prefix) != std::string::npos ||
            canon_lower.find(prefix) != std::string::npos) {
            return true;
        }
    }
    if (include_program_files) {
        for (const auto& prefix : mutation_protected_prefixes_) {
            if (raw_lower.find(prefix) != std::string::npos ||
                canon_lower.find(prefix) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

PolicyDecision PolicyEngine::finish_decision(
    const ActionRequest& request,
    PolicyDecision decision) {
    if (on_audit_) {
        on_audit_(request, decision);
    }
    return decision;
}

PolicyDecision PolicyEngine::evaluate(const ActionRequest& request) {
    const bool check_prog_files = (request.kind == ActionKind::FileMutation);

    if (has_shell_metacharacters(request.executable) ||
        has_shell_metacharacters(request.target_path)) {
        return finish_decision(
            request, {ActionTier::Tier3Deny, {}, "Shell metacharacter detected in executable or path"});
    }
    if (has_path_traversal(request.executable) || has_path_traversal(request.target_path)) {
        return finish_decision(
            request, {ActionTier::Tier3Deny, {}, "Path traversal sequence '..' is forbidden"});
    }
    if (is_protected_path(request.executable, check_prog_files) ||
        is_protected_path(request.target_path, check_prog_files)) {
        return finish_decision(
            request, {ActionTier::Tier3Deny, {}, "Protected OS directory access denied"});
    }

    for (const auto& arg : request.argv) {
        if (has_shell_metacharacters(arg)) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Shell metacharacter detected in argv"});
        }
        if (has_path_traversal(arg)) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Path traversal detected in argv"});
        }
        if (is_protected_path(arg, check_prog_files)) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Protected OS path detected in argv"});
        }
    }

    if (request.kind == ActionKind::ReadOnlyQuery || request.kind == ActionKind::VolumeMedia) {
        return finish_decision(
            request, {ActionTier::Tier1Auto, {}, "Tier-1 read-only or volume/media action"});
    }

    const std::string exe_base = basename_lower(request.executable);

    if (request.kind == ActionKind::LaunchGuiApp) {
        if (tier1_apps_.contains(exe_base)) {
            return finish_decision(
                request, {ActionTier::Tier1Auto, {}, "Tier-1 allowlisted GUI app"});
        }
        return finish_decision(request, {ActionTier::Tier3Deny, {}, "Unlisted GUI executable"});
    }

    if (request.kind == ActionKind::CloseApp || request.kind == ActionKind::FileMutation) {
        if (exe_base.empty() && request.target_path.empty()) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Missing target for Tier-2 action"});
        }
        std::string id = generate_uuid_v4();
        {
            std::lock_guard<std::mutex> lock(pending_mu_);
            pending_actions_.emplace(id, request);
        }
        if (on_confirm_card_) {
            on_confirm_card_(id, request);
        }
        return finish_decision(
            request, {ActionTier::Tier2Confirm, std::move(id), "Tier-2 confirmation required"});
    }

    if (request.kind == ActionKind::RunCliTool) {
        const auto it = tier2_cli_.find(exe_base);
        if (it == tier2_cli_.end()) {
            return finish_decision(request, {ActionTier::Tier3Deny, {}, "Unlisted CLI binary"});
        }
        const std::string joined = join_argv(request.argv);
        bool arg_ok = it->second.allowed_arg_patterns.empty();
        for (const auto& rx : it->second.allowed_arg_patterns) {
            if (std::regex_match(joined, rx)) {
                arg_ok = true;
                break;
            }
        }
        if (!arg_ok) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "CLI arguments rejected by allowlist pattern"});
        }
        if (!it->second.require_confirmation) {
            return finish_decision(
                request, {ActionTier::Tier1Auto, {}, "Allowlisted low-risk CLI query"});
        }

        std::string id = generate_uuid_v4();
        {
            std::lock_guard<std::mutex> lock(pending_mu_);
            pending_actions_.emplace(id, request);
        }
        if (on_confirm_card_) {
            on_confirm_card_(id, request);
        }
        return finish_decision(
            request, {ActionTier::Tier2Confirm, std::move(id), "Tier-2 CLI confirmation required"});
    }

    return finish_decision(request, {ActionTier::Tier3Deny, {}, "Unsupported action kind"});
}

std::optional<ActionRequest> PolicyEngine::consume_confirmation(
    const std::string& action_id,
    bool approved) {
    std::lock_guard<std::mutex> lock(pending_mu_);
    const auto it = pending_actions_.find(action_id);
    if (it == pending_actions_.end()) {
        return std::nullopt;
    }
    ActionRequest req = std::move(it->second);
    pending_actions_.erase(it);
    if (!approved) {
        return std::nullopt;
    }
    return req;
}

}  // namespace jarvis::security
