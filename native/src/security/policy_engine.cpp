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
#include <limits>
#include <random>
#include <sstream>
#include <utility>

namespace jarvis::security {

namespace {

constexpr DWORD kMaxExtendedWin32PathChars = 32768;

class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~UniqueHandle() {
        reset();
    }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.handle_, INVALID_HANDLE_VALUE));
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr;
    }

    [[nodiscard]] HANDLE get() const noexcept {
        return handle_;
    }

    void reset(HANDLE next = INVALID_HANDLE_VALUE) noexcept {
        if (valid()) {
            ::CloseHandle(handle_);
        }
        handle_ = next;
    }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
};

[[nodiscard]] constexpr bool is_ascii_alpha(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
}

[[nodiscard]] std::wstring to_lower_ascii_wide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] std::optional<std::wstring> utf8_to_wide_strict(std::string_view utf8) {
    if (utf8.empty()) {
        return std::wstring{};
    }
    if (utf8.find('\0') != std::string_view::npos ||
        utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return std::nullopt;
    }
    const int wlen = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) {
        return std::nullopt;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    const int written = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), wide.data(), wlen);
    if (written != wlen) {
        return std::nullopt;
    }
    return wide;
}

[[nodiscard]] std::wstring get_env_wide_dynamic(const wchar_t* name) {
    DWORD cap = ::GetEnvironmentVariableW(name, nullptr, 0);
    for (int attempt = 0; attempt < 4 && cap > 0; ++attempt) {
        std::wstring value(cap, L'\0');
        const DWORD written = ::GetEnvironmentVariableW(name, value.data(), cap);
        if (written == 0) {
            return {};
        }
        if (written < cap) {
            value.resize(written);
            return value;
        }
        cap = written;
    }
    return {};
}

[[nodiscard]] std::wstring get_windows_dir_dynamic() {
    UINT cap = ::GetWindowsDirectoryW(nullptr, 0);
    for (int attempt = 0; attempt < 4 && cap > 0; ++attempt) {
        std::wstring value(cap, L'\0');
        const UINT written = ::GetWindowsDirectoryW(value.data(), cap);
        if (written == 0) {
            return {};
        }
        if (written < cap) {
            value.resize(written);
            return value;
        }
        cap = written;
    }
    return {};
}

[[nodiscard]] bool is_all_dots_segment(std::wstring_view seg) noexcept {
    return seg.size() >= 2 && seg.find_first_not_of(L'.') == std::wstring_view::npos;
}

[[nodiscard]] bool has_traversal_segment(std::wstring_view norm) noexcept {
    std::size_t start = 0;
    while (start <= norm.size()) {
        const std::size_t sep = norm.find(L'\\', start);
        const std::wstring_view seg = (sep == std::wstring_view::npos)
            ? norm.substr(start)
            : norm.substr(start, sep - start);

        if (is_all_dots_segment(seg)) {
            return true;
        }
        if (start == 0 && seg.size() >= 2 && is_ascii_alpha(seg[0]) && seg[1] == L':') {
            if (is_all_dots_segment(seg.substr(2))) {
                return true;
            }
        }
        if (sep == std::wstring_view::npos) {
            break;
        }
        start = sep + 1;
    }
    return false;
}

[[nodiscard]] bool matches_directory_prefix(
    std::wstring_view canon_path,
    std::wstring_view prefix) noexcept {
    if (prefix.empty() || canon_path.size() < prefix.size()) {
        return false;
    }
    if (canon_path.substr(0, prefix.size()) != prefix) {
        return false;
    }
    if (canon_path.size() == prefix.size()) {
        return true;
    }
    if (prefix.back() == L'\\') {
        return true;
    }
    return canon_path[prefix.size()] == L'\\';
}

void append_unique_prefix(
    std::vector<std::wstring>& prefixes,
    std::wstring_view raw_dir) {
    if (raw_dir.empty()) {
        return;
    }
    std::optional<std::wstring> canon = PolicyEngine::canonicalize_path_lower(raw_dir);
    if (!canon.has_value() || canon->empty()) {
        return;
    }
    if (std::find(prefixes.begin(), prefixes.end(), *canon) == prefixes.end()) {
        prefixes.push_back(std::move(*canon));
    }
}

}  // namespace

PolicyEngine::PolicyEngine(
    ConfirmCardCallback on_confirm_card,
    AuditCallback on_audit) noexcept
    : on_confirm_card_(std::move(on_confirm_card)),
      on_audit_(std::move(on_audit)) {
    tier1_apps_ = {"notepad.exe", "calc.exe", "explorer.exe", "msedge.exe"};
    init_default_protected_prefixes();
}

void PolicyEngine::init_default_protected_prefixes() {
    core_protected_prefixes_.clear();
    mutation_protected_prefixes_.clear();

    append_unique_prefix(core_protected_prefixes_, get_windows_dir_dynamic());
    append_unique_prefix(core_protected_prefixes_, get_env_wide_dynamic(L"SystemRoot"));
    if (core_protected_prefixes_.empty()) {
        append_unique_prefix(core_protected_prefixes_, L"C:\\Windows");
    }

    const std::wstring pf_dir = get_env_wide_dynamic(L"ProgramFiles");
    if (!pf_dir.empty()) {
        append_unique_prefix(mutation_protected_prefixes_, pf_dir);
        append_unique_prefix(core_protected_prefixes_, pf_dir + L"\\WindowsApps");
    }
    append_unique_prefix(mutation_protected_prefixes_, get_env_wide_dynamic(L"ProgramFiles(x86)"));
    append_unique_prefix(mutation_protected_prefixes_, get_env_wide_dynamic(L"ProgramW6432"));
    append_unique_prefix(mutation_protected_prefixes_, get_env_wide_dynamic(L"ProgramData"));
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

bool PolicyEngine::is_bare_filename(std::string_view executable) noexcept {
    if (executable.empty() || executable == "." || executable == "..") {
        return false;
    }
    if (executable.find('\0') != std::string_view::npos ||
        executable.find_first_of("/\\:*?\"<>|") != std::string_view::npos ||
        executable.find("..") != std::string_view::npos) {
        return false;
    }
    if (std::isspace(static_cast<unsigned char>(executable.front())) ||
        std::isspace(static_cast<unsigned char>(executable.back())) ||
        executable.back() == '.') {
        return false;
    }
    return true;
}

std::optional<std::wstring> PolicyEngine::canonicalize_path_lower(std::wstring_view path) {
    if (path.empty() || path.size() >= kMaxExtendedWin32PathChars) {
        return std::nullopt;
    }
    if (path.find(L'\0') != std::wstring_view::npos) {
        return std::nullopt;
    }

    std::wstring norm;
    norm.reserve(path.size());
    for (wchar_t ch : path) {
        norm.push_back(ch == L'/' ? L'\\' : ch);
    }

    // Fail closed on Win32 device namespaces (\\?\, \\.\), NT object namespace (\??\), and UNC (\\).
    if (norm.starts_with(L"\\\\") || norm == L"\\??" || norm.starts_with(L"\\??\\")) {
        return std::nullopt;
    }

    // Reject colons anywhere except drive prefix X: (prevents NTFS Alternate Data Streams).
    const std::size_t colon_pos = norm.find(L':');
    if (colon_pos != std::wstring::npos) {
        if (colon_pos != 1 || !is_ascii_alpha(norm[0])) {
            return std::nullopt;
        }
        if (norm.find(L':', 2) != std::wstring::npos) {
            return std::nullopt;
        }
    }

    // Collapse duplicate interior backslashes after prefix checks.
    std::wstring collapsed;
    collapsed.reserve(norm.size());
    for (wchar_t ch : norm) {
        if (ch == L'\\' && !collapsed.empty() && collapsed.back() == L'\\') {
            continue;
        }
        collapsed.push_back(ch);
    }
    norm = std::move(collapsed);

    if (has_traversal_segment(norm)) {
        return std::nullopt;
    }

    DWORD full_cap = ::GetFullPathNameW(norm.c_str(), 0, nullptr, nullptr);
    if (full_cap == 0 || full_cap > kMaxExtendedWin32PathChars) {
        return std::nullopt;
    }
    std::wstring full;
    for (int attempt = 0; attempt < 4; ++attempt) {
        full.assign(full_cap, L'\0');
        const DWORD written =
            ::GetFullPathNameW(norm.c_str(), full_cap, full.data(), nullptr);
        if (written == 0 || written > kMaxExtendedWin32PathChars) {
            return std::nullopt;
        }
        if (written < full_cap) {
            full.resize(written);
            break;
        }
        if (attempt == 3) {
            return std::nullopt;
        }
        full_cap = written + 1;
    }

    if (full.starts_with(L"\\\\") || full.size() < 3 ||
        !is_ascii_alpha(full[0]) || full[1] != L':' || full[2] != L'\\') {
        return std::nullopt;
    }
    while (full.size() > 3 && full.back() == L'\\') {
        full.pop_back();
    }

    // Walk up until the deepest existing ancestor is found; fail closed on non-existence errors
    // such as access denied, invalid name, sharing violation, or missing volume root.
    std::wstring probe = full;
    std::vector<std::wstring_view> missing_tail;
    for (;;) {
        const std::wstring attr_path =
            (probe.size() >= MAX_PATH) ? (L"\\\\?\\" + probe) : probe;
        const DWORD attrs = ::GetFileAttributesW(attr_path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            break;
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            return std::nullopt;
        }
        if (probe.size() <= 3) {
            return std::nullopt;
        }
        const std::size_t slash = probe.find_last_of(L'\\');
        if (slash == std::wstring::npos || slash < 2) {
            return std::nullopt;
        }
        const std::size_t comp_start = slash + 1;
        if (comp_start < probe.size()) {
            missing_tail.push_back(
                std::wstring_view(full).substr(comp_start, probe.size() - comp_start));
        }
        probe.resize(slash == 2 ? 3 : slash);
    }

    const std::wstring open_path =
        (probe.size() >= MAX_PATH) ? (L"\\\\?\\" + probe) : probe;
    UniqueHandle handle(::CreateFileW(
        open_path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr));
    if (!handle.valid()) {
        return std::nullopt;
    }

    std::wstring final_path;
    DWORD final_cap = 260;
    for (int attempt = 0; attempt < 4; ++attempt) {
        final_path.assign(final_cap, L'\0');
        const DWORD len = ::GetFinalPathNameByHandleW(
            handle.get(),
            final_path.data(),
            final_cap,
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (len == 0 || len > kMaxExtendedWin32PathChars) {
            return std::nullopt;
        }
        if (len < final_cap) {
            final_path.resize(len);
            break;
        }
        if (attempt == 3) {
            return std::nullopt;
        }
        final_cap = len + 1;
    }

    const std::wstring unc_probe = to_lower_ascii_wide(
        std::wstring_view(final_path).substr(0, (std::min<std::size_t>)(8, final_path.size())));
    if (unc_probe == L"\\\\?\\unc\\" || !final_path.starts_with(L"\\\\?\\")) {
        return std::nullopt;
    }
    final_path.erase(0, 4);

    if (final_path.size() < 3 || !is_ascii_alpha(final_path[0]) ||
        final_path[1] != L':' || final_path[2] != L'\\') {
        return std::nullopt;
    }
    while (final_path.size() > 3 && final_path.back() == L'\\') {
        final_path.pop_back();
    }

    for (auto it = missing_tail.rbegin(); it != missing_tail.rend(); ++it) {
        if (!final_path.empty() && final_path.back() != L'\\') {
            final_path.push_back(L'\\');
        }
        final_path.append(*it);
    }

    return to_lower_ascii_wide(final_path);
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
    const auto fail_closed = [this]() {
        tier1_apps_.clear();
        tier2_cli_.clear();
        return false;
    };

    std::ifstream in(allowlist_json);
    if (!in.is_open()) {
        return fail_closed();
    }

    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return fail_closed();
    }

    if (!doc.is_object()) {
        return fail_closed();
    }

    std::unordered_set<std::string> next_tier1;
    bool has_tier1 = false;
    if (doc.contains("tier1_gui_apps")) {
        if (!doc["tier1_gui_apps"].is_array()) {
            return fail_closed();
        }
        has_tier1 = true;
        for (const auto& entry : doc["tier1_gui_apps"]) {
            if (entry.is_object() && entry.contains("executable") && entry["executable"].is_string()) {
                next_tier1.insert(to_lower_ascii(entry["executable"].get<std::string>()));
            } else if (entry.is_string()) {
                next_tier1.insert(to_lower_ascii(entry.get<std::string>()));
            } else {
                return fail_closed();
            }
        }
    }

    std::unordered_map<std::string, CliRule> next_tier2;
    if (doc.contains("tier2_cli_binaries")) {
        if (!doc["tier2_cli_binaries"].is_object()) {
            return fail_closed();
        }
        for (auto it = doc["tier2_cli_binaries"].begin(); it != doc["tier2_cli_binaries"].end(); ++it) {
            if (!it.value().is_object()) {
                return fail_closed();
            }
            CliRule rule{};
            if (it.value().contains("require_confirmation")) {
                if (!it.value()["require_confirmation"].is_boolean()) {
                    return fail_closed();
                }
                rule.require_confirmation = it.value()["require_confirmation"].get<bool>();
            }
            if (it.value().contains("allow_no_args_only")) {
                if (!it.value()["allow_no_args_only"].is_boolean()) {
                    return fail_closed();
                }
                rule.allow_no_args_only = it.value()["allow_no_args_only"].get<bool>();
            }
            if (it.value().contains("allowed_arg_patterns")) {
                if (!it.value()["allowed_arg_patterns"].is_array()) {
                    return fail_closed();
                }
                for (const auto& pat : it.value()["allowed_arg_patterns"]) {
                    if (!pat.is_string()) {
                        return fail_closed();
                    }
                    try {
                        rule.allowed_arg_patterns.emplace_back(pat.get<std::string>());
                    } catch (const std::regex_error&) {
                        return fail_closed();
                    }
                }
            }
            next_tier2.emplace(to_lower_ascii(it.key()), std::move(rule));
        }
    }

    std::vector<std::string> next_blocked_meta;
    if (doc.contains("tier3_blocked_metacharacters")) {
        if (!doc["tier3_blocked_metacharacters"].is_array()) {
            return fail_closed();
        }
        for (const auto& entry : doc["tier3_blocked_metacharacters"]) {
            if (!entry.is_string()) {
                return fail_closed();
            }
            const std::string token = entry.get<std::string>();
            if (!token.empty()) {
                next_blocked_meta.push_back(token);
            }
        }
    }

    std::vector<std::wstring> next_extra_protected;
    if (doc.contains("tier3_protected_paths")) {
        if (!doc["tier3_protected_paths"].is_array()) {
            return fail_closed();
        }
        for (const auto& entry : doc["tier3_protected_paths"]) {
            if (!entry.is_string()) {
                return fail_closed();
            }
            const std::optional<std::wstring> wide = utf8_to_wide_strict(entry.get<std::string>());
            if (!wide.has_value()) {
                return fail_closed();
            }
            append_unique_prefix(next_extra_protected, *wide);
        }
    }

    if (has_tier1) {
        tier1_apps_ = std::move(next_tier1);
    }
    tier2_cli_ = std::move(next_tier2);
    blocked_metacharacters_ = std::move(next_blocked_meta);
    init_default_protected_prefixes();
    for (const auto& prefix : next_extra_protected) {
        if (std::find(core_protected_prefixes_.begin(), core_protected_prefixes_.end(), prefix) ==
            core_protected_prefixes_.end()) {
            core_protected_prefixes_.push_back(prefix);
        }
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
    for (const auto& token : blocked_metacharacters_) {
        if (!token.empty() && input.find(token) != std::string_view::npos) {
            return true;
        }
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
    const std::optional<std::wstring> wide = utf8_to_wide_strict(path_or_exe);
    if (!wide.has_value()) {
        return true;
    }
    const std::optional<std::wstring> canon_lower = canonicalize_path_lower(*wide);
    if (!canon_lower.has_value()) {
        return true;
    }

    for (const auto& prefix : core_protected_prefixes_) {
        if (matches_directory_prefix(*canon_lower, prefix)) {
            return true;
        }
    }
    if (include_program_files) {
        for (const auto& prefix : mutation_protected_prefixes_) {
            if (matches_directory_prefix(*canon_lower, prefix)) {
                return true;
            }
        }
    }
    return false;
}

bool PolicyEngine::is_critical_os_process(std::string_view exe_lower) noexcept {
    static const std::unordered_set<std::string_view> kCriticalOsProcesses = {
        "smss.exe",
        "csrss.exe",
        "wininit.exe",
        "services.exe",
        "lsass.exe",
        "lsm.exe",
        "winlogon.exe",
        "svchost.exe",
        "explorer.exe",
        "dwm.exe",
        "sihost.exe",
        "fontdrvhost.exe",
        "audiodg.exe",
    };
    return kCriticalOsProcesses.contains(exe_lower);
}

std::optional<std::string> PolicyEngine::validate_close_app_request(
    const ActionRequest& request,
    std::string& out_exe_lower) const {
    if (request.kind != ActionKind::CloseApp) {
        return std::string{"Force-close confirmation requires CloseApp action"};
    }
    if (has_shell_metacharacters(request.executable) ||
        has_shell_metacharacters(request.target_path)) {
        return std::string{"Shell metacharacter detected in executable or path"};
    }
    if (has_path_traversal(request.executable) || has_path_traversal(request.target_path)) {
        return std::string{"Path traversal sequence '..' is forbidden"};
    }
    if (!is_bare_filename(request.executable)) {
        return std::string{"Non-bare executable path rejected"};
    }
    if (is_protected_path(request.target_path, false)) {
        return std::string{"Protected OS directory access denied"};
    }
    out_exe_lower = to_lower_ascii(request.executable);
    if (out_exe_lower.size() <= 4 || !out_exe_lower.ends_with(".exe")) {
        return std::string{"CloseApp requires a bare .exe filename"};
    }
    if (is_critical_os_process(out_exe_lower)) {
        return std::string{"Critical OS process cannot be closed"};
    }
    return std::nullopt;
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

    const bool requires_bare_exe =
        (request.kind == ActionKind::LaunchGuiApp ||
         request.kind == ActionKind::RunCliTool ||
         request.kind == ActionKind::CloseApp);
    if (requires_bare_exe) {
        if (!is_bare_filename(request.executable)) {
            return finish_decision(
                request,
                {ActionTier::Tier3Deny,
                 {},
                 request.kind == ActionKind::RunCliTool
                     ? "Non-bare CLI executable path rejected"
                     : "Non-bare executable path rejected"});
        }
    } else if (is_protected_path(request.executable, check_prog_files)) {
        return finish_decision(
            request, {ActionTier::Tier3Deny, {}, "Protected OS directory access denied"});
    }

    if (is_protected_path(request.target_path, check_prog_files)) {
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
        const bool arg_has_path_sep = arg.find_first_of("\\/:") != std::string_view::npos;
        if (arg_has_path_sep) {
            if (is_protected_path(arg, check_prog_files)) {
                return finish_decision(
                    request, {ActionTier::Tier3Deny, {}, "Protected OS path detected in argv"});
            }
        } else {
            const std::string arg_lower = to_lower_ascii(arg);
            for (const std::string_view protected_name : {"system32", "syswow64", "windowsapps"}) {
                if (arg_lower.find(protected_name) != std::string::npos) {
                    return finish_decision(
                        request, {ActionTier::Tier3Deny, {}, "Protected OS path detected in argv"});
                }
            }
        }
    }

    if (request.kind == ActionKind::ReadOnlyQuery || request.kind == ActionKind::VolumeMedia) {
        return finish_decision(
            request, {ActionTier::Tier1Auto, {}, "Tier-1 read-only or volume/media action"});
    }

    if (request.kind == ActionKind::LaunchGuiApp) {
        if (!is_bare_filename(request.executable)) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Non-bare executable path rejected"});
        }
        const std::string exe_lower = to_lower_ascii(request.executable);
        if (tier1_apps_.contains(exe_lower)) {
            return finish_decision(
                request, {ActionTier::Tier1Auto, {}, "Tier-1 allowlisted GUI app"});
        }
        return finish_decision(request, {ActionTier::Tier3Deny, {}, "Unlisted GUI executable"});
    }

    if (request.kind == ActionKind::CloseApp) {
        std::string exe_lower;
        if (const auto err = validate_close_app_request(request, exe_lower)) {
            return finish_decision(request, {ActionTier::Tier3Deny, {}, *err});
        }
        return finish_decision(
            request, {ActionTier::Tier1Auto, {}, "Tier-1 graceful WM_CLOSE authorized"});
    }

    if (request.kind == ActionKind::FileMutation) {
        const std::string exe_base = basename_lower(request.executable);
        if (exe_base.empty() && request.target_path.empty()) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Missing target for Tier-2 action"});
        }
        std::string id = generate_uuid_v4();
        {
            std::lock_guard<std::mutex> lock(pending_mu_);
            pending_actions_.emplace(id, PendingAction{request, {}});
        }
        if (on_confirm_card_) {
            on_confirm_card_(id, request);
        }
        return finish_decision(
            request, {ActionTier::Tier2Confirm, std::move(id), "Tier-2 confirmation required"});
    }

    if (request.kind == ActionKind::RunCliTool) {
        if (!is_bare_filename(request.executable)) {
            return finish_decision(
                request, {ActionTier::Tier3Deny, {}, "Non-bare CLI executable path rejected"});
        }
        const std::string exe_lower = to_lower_ascii(request.executable);
        const auto it = tier2_cli_.find(exe_lower);
        if (it == tier2_cli_.end()) {
            return finish_decision(request, {ActionTier::Tier3Deny, {}, "Unlisted CLI binary"});
        }
        const std::string joined = join_argv(request.argv);
        bool arg_ok = it->second.allow_no_args_only && request.argv.empty();
        if (!arg_ok) {
            try {
                for (const auto& rx : it->second.allowed_arg_patterns) {
                    if (std::regex_match(joined, rx)) {
                        arg_ok = true;
                        break;
                    }
                }
            } catch (const std::regex_error&) {
                arg_ok = false;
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
            pending_actions_.emplace(id, PendingAction{request, {}});
        }
        if (on_confirm_card_) {
            on_confirm_card_(id, request);
        }
        return finish_decision(
            request, {ActionTier::Tier2Confirm, std::move(id), "Tier-2 CLI confirmation required"});
    }

    return finish_decision(request, {ActionTier::Tier3Deny, {}, "Unsupported action kind"});
}

PolicyDecision PolicyEngine::issue_force_kill_confirmation(
    const ActionRequest& request,
    std::vector<PinnedPid> pinned_pids) {
    std::string exe_lower;
    if (const auto err = validate_close_app_request(request, exe_lower)) {
        return finish_decision(request, {ActionTier::Tier3Deny, {}, *err});
    }
    if (pinned_pids.empty()) {
        return finish_decision(
            request,
            {ActionTier::Tier3Deny, {}, "No lingering PIDs to confirm for force-close"});
    }

    ActionRequest card_req = request;
    card_req.argv.clear();
    card_req.argv.push_back("--force-close");
    for (auto& pinned : pinned_pids) {
        if (pinned.pid == 0 ||
            (pinned.creation_time.dwLowDateTime == 0 &&
             pinned.creation_time.dwHighDateTime == 0)) {
            return finish_decision(
                request,
                {ActionTier::Tier3Deny, {}, "Pinned PID missing valid pid or creation time"});
        }
        if (pinned.expected_exe_name.empty()) {
            pinned.expected_exe_name = request.executable;
        } else if (!is_bare_filename(pinned.expected_exe_name) ||
                   to_lower_ascii(pinned.expected_exe_name) != exe_lower) {
            return finish_decision(
                request,
                {ActionTier::Tier3Deny, {}, "Pinned PID executable mismatch"});
        }
        card_req.argv.push_back("--pid=" + std::to_string(pinned.pid));
    }

    std::string id = generate_uuid_v4();
    {
        std::lock_guard<std::mutex> lock(pending_mu_);
        pending_actions_.emplace(id, PendingAction{request, std::move(pinned_pids)});
    }
    if (on_confirm_card_) {
        on_confirm_card_(id, card_req);
    }
    return finish_decision(
        card_req,
        {ActionTier::Tier2Confirm,
         std::move(id),
         "Tier-2 force-close confirmation required after WM_CLOSE timeout"});
}

std::optional<PendingAction> PolicyEngine::consume_pending_action(
    const std::string& action_id,
    bool approved) {
    std::lock_guard<std::mutex> lock(pending_mu_);
    const auto it = pending_actions_.find(action_id);
    if (it == pending_actions_.end()) {
        return std::nullopt;
    }
    PendingAction pending = std::move(it->second);
    pending_actions_.erase(it);
    if (!approved) {
        return std::nullopt;
    }
    return pending;
}

std::optional<ActionRequest> PolicyEngine::consume_confirmation(
    const std::string& action_id,
    bool approved) {
    auto pending = consume_pending_action(action_id, approved);
    if (!pending.has_value()) {
        return std::nullopt;
    }
    return std::move(pending->request);
}

}  // namespace jarvis::security
