#include "jarvis/security/process_launcher.hpp"

#include <tlhelp32.h>

#include <chrono>
#include <cwctype>
#include <filesystem>
#include <utility>

namespace jarvis::security {
namespace {

struct UniqueHandle {
    HANDLE handle{INVALID_HANDLE_VALUE};

    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle(std::exchange(other.handle, INVALID_HANDLE_VALUE)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle = std::exchange(other.handle, INVALID_HANDLE_VALUE);
        }
        return *this;
    }

    void reset() noexcept {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle);
        }
        handle = INVALID_HANDLE_VALUE;
    }

    [[nodiscard]] bool valid() const noexcept {
        return handle != nullptr && handle != INVALID_HANDLE_VALUE;
    }
};

struct CloseEnumContext {
    const std::vector<DWORD>* target_pids{nullptr};
    bool posted_any{false};
};

BOOL CALLBACK enum_windows_close_proc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<CloseEnumContext*>(lparam);
    if (ctx == nullptr || ctx->target_pids == nullptr) {
        return FALSE;
    }
    DWORD win_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &win_pid);
    if (win_pid != 0 && ::IsWindowVisible(hwnd)) {
        for (DWORD target_pid : *ctx->target_pids) {
            if (win_pid == target_pid) {
                ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
                ctx->posted_any = true;
                break;
            }
        }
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

std::optional<std::wstring> query_process_exe_basename_lower(HANDLE proc) {
    std::wstring buf(512, L'\0');
    for (int attempt = 0; attempt < 4; ++attempt) {
        DWORD len = static_cast<DWORD>(buf.size());
        if (::QueryFullProcessImageNameW(proc, 0, buf.data(), &len)) {
            buf.resize(len);
            const std::size_t slash = buf.find_last_of(L"\\/");
            const std::wstring_view base =
                (slash == std::wstring::npos) ? std::wstring_view(buf)
                                              : std::wstring_view(buf).substr(slash + 1);
            return to_lower_wide(base);
        }
        if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || buf.size() >= 32768) {
            return std::nullopt;
        }
        buf.resize(buf.size() * 2, L'\0');
    }
    return std::nullopt;
}

UniqueHandle open_verified_process(
    std::uint32_t pid,
    DWORD desired_access,
    std::wstring_view expected_exe_lower,
    FILETIME& out_creation_time) {
    if (pid == 0) {
        return {};
    }
    UniqueHandle proc(::OpenProcess(desired_access, FALSE, static_cast<DWORD>(pid)));
    if (!proc.valid()) {
        return {};
    }
    if (::WaitForSingleObject(proc.handle, 0) == WAIT_OBJECT_0) {
        return {};
    }
    if (!expected_exe_lower.empty()) {
        const auto actual_name = query_process_exe_basename_lower(proc.handle);
        if (!actual_name.has_value() || *actual_name != expected_exe_lower) {
            return {};
        }
    }
    FILETIME exit_t{};
    FILETIME kernel_t{};
    FILETIME user_t{};
    if (!::GetProcessTimes(proc.handle, &out_creation_time, &exit_t, &kernel_t, &user_t)) {
        return {};
    }
    return proc;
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

bool is_bare_executable_name(std::wstring_view executable) noexcept {
    if (executable.empty() || executable == L"." || executable == L"..") {
        return false;
    }
    if (executable.find(L'\0') != std::wstring_view::npos ||
        executable.find_first_of(L"/\\:*?\"<>|") != std::wstring_view::npos ||
        executable.find(L"..") != std::wstring_view::npos) {
        return false;
    }
    if (std::iswspace(executable.front()) ||
        std::iswspace(executable.back()) ||
        executable.back() == L'.') {
        return false;
    }
    return true;
}

bool starts_with_ci(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(text[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool ends_with_ci(std::wstring_view text, std::wstring_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (std::towlower(text[offset + i]) != std::towlower(suffix[i])) {
            return false;
        }
    }
    return true;
}

std::optional<std::wstring> normalize_dos_path(
    std::wstring_view path,
    bool lowercase) {
    if (starts_with_ci(path, L"\\\\?\\UNC\\")) {
        return std::nullopt;
    }
    if (path.starts_with(L"\\\\?\\")) {
        path.remove_prefix(4);
    }
    if (path.starts_with(L"\\\\")) {
        return std::nullopt;
    }

    std::wstring out(path);
    for (wchar_t& ch : out) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    if (out.size() < 3 || !std::iswalpha(out[0]) || out[1] != L':' || out[2] != L'\\') {
        return std::nullopt;
    }
    if (lowercase) {
        return to_lower_wide(out);
    }
    return out;
}

std::optional<std::wstring> canonicalize_logical_dir_lower(const std::wstring& dir) {
    if (dir.empty() || dir.starts_with(L"\\\\")) {
        return std::nullopt;
    }
    std::wstring full(1024, L'\0');
    DWORD full_len = ::GetFullPathNameW(
        dir.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (full_len >= full.size()) {
        full.resize(full_len, L'\0');
        full_len = ::GetFullPathNameW(
            dir.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    }
    if (full_len == 0 || full_len >= full.size()) {
        return std::nullopt;
    }
    full.resize(full_len);

    std::wstring long_buf(1024, L'\0');
    DWORD long_len = ::GetLongPathNameW(
        full.c_str(), long_buf.data(), static_cast<DWORD>(long_buf.size()));
    if (long_len >= long_buf.size()) {
        long_buf.resize(long_len, L'\0');
        long_len = ::GetLongPathNameW(
            full.c_str(), long_buf.data(), static_cast<DWORD>(long_buf.size()));
    }
    if (long_len > 0 && long_len < long_buf.size()) {
        long_buf.resize(long_len);
        return normalize_dos_path(long_buf, true);
    }
    return normalize_dos_path(full, true);
}

std::optional<std::wstring> canonicalize_final_path_lower(
    const std::wstring& path,
    bool expect_directory,
    std::wstring* raw_final_out = nullptr) {
    if (path.empty() || path.starts_with(L"\\\\")) {
        return std::nullopt;
    }
    const DWORD flags = expect_directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
    UniqueHandle handle(::CreateFileW(
        path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        flags,
        nullptr));
    if (!handle.valid()) {
        return std::nullopt;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(handle.handle, &info)) {
        return std::nullopt;
    }
    const bool is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (is_dir != expect_directory) {
        return std::nullopt;
    }

    std::wstring final_buf(1024, L'\0');
    DWORD final_len = ::GetFinalPathNameByHandleW(
        handle.handle,
        final_buf.data(),
        static_cast<DWORD>(final_buf.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (final_len >= final_buf.size()) {
        final_buf.resize(final_len, L'\0');
        final_len = ::GetFinalPathNameByHandleW(
            handle.handle,
            final_buf.data(),
            static_cast<DWORD>(final_buf.size()),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    if (final_len == 0 || final_len >= final_buf.size()) {
        return std::nullopt;
    }
    final_buf.resize(final_len);

    auto clean_raw = normalize_dos_path(final_buf, false);
    if (!clean_raw.has_value()) {
        return std::nullopt;
    }
    if (raw_final_out != nullptr) {
        *raw_final_out = *clean_raw;
    }
    return to_lower_wide(*clean_raw);
}

bool is_under_root_lower(std::wstring_view candidate_lower, std::wstring_view root_lower) noexcept {
    if (candidate_lower.size() < root_lower.size()) {
        return false;
    }
    if (candidate_lower.substr(0, root_lower.size()) != root_lower) {
        return false;
    }
    if (candidate_lower.size() == root_lower.size()) {
        return true;
    }
    if (root_lower.back() == L'\\') {
        return true;
    }
    return candidate_lower[root_lower.size()] == L'\\';
}

struct TrustedDirectory {
    std::wstring lower;
    std::wstring raw;
};

bool is_under_any_root_lower(
    std::wstring_view candidate_lower,
    const std::vector<TrustedDirectory>& roots) noexcept {
    for (const auto& root : roots) {
        if (is_under_root_lower(candidate_lower, root.lower)) {
            return true;
        }
    }
    return false;
}

void append_unique_dir(
    std::vector<TrustedDirectory>& target,
    std::wstring lower,
    std::wstring raw) {
    for (const auto& existing : target) {
        if (existing.lower == lower) {
            return;
        }
    }
    target.push_back({std::move(lower), std::move(raw)});
}

struct TrustedRoots {
    std::vector<TrustedDirectory> system_roots;
    std::vector<TrustedDirectory> user_roots;
    std::vector<TrustedDirectory> all_roots;
};

void append_validated_roots(
    const std::vector<std::wstring>& candidates,
    std::vector<TrustedDirectory>& target_group,
    std::vector<TrustedDirectory>& all_roots) {
    for (const auto& raw_candidate : candidates) {
        const auto logical_lower = canonicalize_logical_dir_lower(raw_candidate);
        std::wstring final_raw;
        const auto final_lower = canonicalize_final_path_lower(raw_candidate, true, &final_raw);
        if (!logical_lower.has_value() || !final_lower.has_value()) {
            continue;
        }
        // Reject trusted roots that are themselves reparse-point redirects outside their logical path.
        if (*final_lower != *logical_lower) {
            continue;
        }
        append_unique_dir(target_group, *final_lower, final_raw);
        append_unique_dir(all_roots, *final_lower, std::move(final_raw));
    }
}

TrustedRoots build_trusted_roots() {
    std::vector<std::wstring> system_candidates;
    std::vector<std::wstring> user_candidates;

    std::wstring sys_root = get_env_wide(L"SystemRoot");
    if (sys_root.empty()) {
        std::wstring win_dir(MAX_PATH, L'\0');
        const DWORD len = ::GetWindowsDirectoryW(win_dir.data(), static_cast<DWORD>(win_dir.size()));
        if (len > 0 && len < win_dir.size()) {
            win_dir.resize(len);
            sys_root = std::move(win_dir);
        }
    }
    if (!sys_root.empty()) {
        system_candidates.push_back((std::filesystem::path(sys_root) / L"System32").wstring());
        system_candidates.push_back(sys_root);
    } else {
        std::wstring sys_dir(MAX_PATH, L'\0');
        const DWORD len = ::GetSystemDirectoryW(sys_dir.data(), static_cast<DWORD>(sys_dir.size()));
        if (len > 0 && len < sys_dir.size()) {
            sys_dir.resize(len);
            system_candidates.push_back(std::move(sys_dir));
        }
    }

    if (const std::wstring pf = get_env_wide(L"ProgramFiles"); !pf.empty()) {
        system_candidates.push_back(pf);
    }
    if (const std::wstring pf86 = get_env_wide(L"ProgramFiles(x86)"); !pf86.empty()) {
        system_candidates.push_back(pf86);
    }
    if (const std::wstring local_app = get_env_wide(L"LocalAppData"); !local_app.empty()) {
        user_candidates.push_back((std::filesystem::path(local_app) / L"Programs").wstring());
    }

    TrustedRoots roots;
    append_validated_roots(system_candidates, roots.system_roots, roots.all_roots);
    append_validated_roots(user_candidates, roots.user_roots, roots.all_roots);
    return roots;
}

std::vector<TrustedDirectory> build_search_directories(const TrustedRoots& roots) {
    // System/admin-protected roots and their verified subdirectories must precede user-writable
    // %LocalAppData%\Programs so unprivileged binaries cannot shadow Edge/Git/system tools.
    std::vector<TrustedDirectory> search_dirs = roots.system_roots;
    std::vector<TrustedDirectory> user_extra_dirs;

    // Include common allowlisted installation directories only when strictly under trusted_roots.
    std::vector<std::wstring> extra_candidates;
    if (const std::wstring pf86 = get_env_wide(L"ProgramFiles(x86)"); !pf86.empty()) {
        extra_candidates.push_back(
            (std::filesystem::path(pf86) / L"Microsoft" / L"Edge" / L"Application").wstring());
    }
    if (const std::wstring pf = get_env_wide(L"ProgramFiles"); !pf.empty()) {
        extra_candidates.push_back(
            (std::filesystem::path(pf) / L"Microsoft" / L"Edge" / L"Application").wstring());
    }

    const std::wstring path_env = get_env_wide(L"PATH");
    std::size_t start = 0;
    while (start <= path_env.size()) {
        const std::size_t sep = path_env.find(L';', start);
        std::wstring_view segment = (sep == std::wstring::npos)
                                        ? std::wstring_view(path_env).substr(start)
                                        : std::wstring_view(path_env).substr(start, sep - start);
        if (segment.size() >= 2 && segment.front() == L'"' && segment.back() == L'"') {
            segment.remove_prefix(1);
            segment.remove_suffix(1);
        }
        if (!segment.empty()) {
            extra_candidates.emplace_back(segment);
        }
        if (sep == std::wstring::npos) {
            break;
        }
        start = sep + 1;
    }

    for (const auto& candidate : extra_candidates) {
        if (candidate.empty() ||
            candidate.starts_with(L"\\\\") ||
            candidate.find(L"..") != std::wstring::npos ||
            candidate.find(L'/') != std::wstring::npos) {
            continue;
        }
        const std::filesystem::path p(candidate);
        if (!p.is_absolute()) {
            continue;
        }
        std::wstring final_raw;
        const auto final_lower = canonicalize_final_path_lower(candidate, true, &final_raw);
        if (!final_lower.has_value()) {
            continue;
        }
        if (is_under_any_root_lower(*final_lower, roots.system_roots)) {
            append_unique_dir(search_dirs, *final_lower, std::move(final_raw));
        } else if (is_under_any_root_lower(*final_lower, roots.user_roots)) {
            append_unique_dir(user_extra_dirs, *final_lower, std::move(final_raw));
        }
    }

    for (const auto& user_root : roots.user_roots) {
        append_unique_dir(search_dirs, user_root.lower, user_root.raw);
    }
    for (auto& user_dir : user_extra_dirs) {
        append_unique_dir(search_dirs, std::move(user_dir.lower), std::move(user_dir.raw));
    }

    return search_dirs;
}

}  // namespace

std::optional<std::wstring> ProcessLauncher::resolve_executable_path(std::wstring_view executable) {
    if (!is_bare_executable_name(executable)) {
        return std::nullopt;
    }

    const TrustedRoots roots = build_trusted_roots();
    if (roots.all_roots.empty()) {
        return std::nullopt;
    }

    const std::vector<TrustedDirectory> search_dirs = build_search_directories(roots);
    const std::wstring exe_str(executable);

    for (const auto& dir : search_dirs) {
        if (dir.raw.empty() || dir.raw.find(L';') != std::wstring::npos) {
            continue;
        }
        std::wstring buf(1024, L'\0');
        DWORD len = ::SearchPathW(
            dir.raw.c_str(),
            exe_str.c_str(),
            L".exe",
            static_cast<DWORD>(buf.size()),
            buf.data(),
            nullptr);
        if (len >= buf.size()) {
            buf.resize(len, L'\0');
            len = ::SearchPathW(
                dir.raw.c_str(),
                exe_str.c_str(),
                L".exe",
                static_cast<DWORD>(buf.size()),
                buf.data(),
                nullptr);
        }
        if (len == 0 || len >= buf.size()) {
            continue;
        }
        buf.resize(len);

        std::wstring final_raw;
        const auto final_lower = canonicalize_final_path_lower(buf, false, &final_raw);
        if (!final_lower.has_value()) {
            continue;
        }
        if (!ends_with_ci(*final_lower, L".exe")) {
            continue;
        }
        if (is_under_any_root_lower(*final_lower, roots.all_roots)) {
            return final_raw;
        }
    }

    return std::nullopt;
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
    const auto resolved_exe = resolve_executable_path(executable);
    if (!resolved_exe.has_value()) {
        return result;
    }
    std::wstring cmd = build_command_line(*resolved_exe, argv);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = ::CreateProcessW(
        resolved_exe->c_str(),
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
    UniqueHandle snap(::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap.valid()) {
        return pids;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (::Process32FirstW(snap.handle, &entry)) {
        do {
            if (to_lower_wide(entry.szExeFile) == target) {
                pids.push_back(entry.th32ProcessID);
            }
        } while (::Process32NextW(snap.handle, &entry));
    }

    return pids;
}

CloseOutcome ProcessLauncher::close_gracefully_or_escalate(DWORD pid, DWORD wait_ms) const {
    UniqueHandle proc(::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc.valid()) {
        return CloseOutcome::ProcessNotFound;
    }

    const std::vector<DWORD> target_pids{pid};
    CloseEnumContext ctx{&target_pids, false};
    ::EnumWindows(enum_windows_close_proc, reinterpret_cast<LPARAM>(&ctx));

    const DWORD wait_res = ::WaitForSingleObject(proc.handle, wait_ms);
    if (wait_res == WAIT_OBJECT_0) {
        return CloseOutcome::ClosedCleanly;
    }
    return CloseOutcome::EscalateTier2Confirm;
}

CloseOutcome ProcessLauncher::close_app_by_name_or_escalate(
    std::wstring_view exe_name,
    DWORD wait_ms,
    std::vector<LingeringProcess>* lingering_out) const {
    if (lingering_out != nullptr) {
        lingering_out->clear();
    }
    if (!is_bare_executable_name(exe_name)) {
        return CloseOutcome::ProcessNotFound;
    }

    const std::wstring target_lower = to_lower_wide(exe_name);
    const std::vector<DWORD> pids = find_pids_by_name(exe_name);
    if (pids.empty()) {
        return CloseOutcome::ProcessNotFound;
    }

    struct CandidateProc {
        DWORD pid{0};
        FILETIME creation_time{};
        UniqueHandle handle;
    };
    std::vector<CandidateProc> candidates;
    std::vector<DWORD> verified_pids;
    candidates.reserve(pids.size());
    verified_pids.reserve(pids.size());

    const DWORD self_pid = ::GetCurrentProcessId();
    for (DWORD pid : pids) {
        if (pid == 0 || pid == self_pid) {
            continue;
        }
        FILETIME creation{};
        UniqueHandle proc = open_verified_process(
            pid,
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
            target_lower,
            creation);
        if (!proc.valid()) {
            continue;
        }
        verified_pids.push_back(pid);
        candidates.push_back(CandidateProc{pid, creation, std::move(proc)});
    }

    if (candidates.empty()) {
        return CloseOutcome::ProcessNotFound;
    }

    CloseEnumContext ctx{&verified_pids, false};
    ::EnumWindows(enum_windows_close_proc, reinterpret_cast<LPARAM>(&ctx));

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    bool any_lingering = false;
    for (const auto& cand : candidates) {
        const auto now = std::chrono::steady_clock::now();
        DWORD remaining = 0;
        if (now < deadline) {
            const auto rem_ms =
                std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            remaining = static_cast<DWORD>(rem_ms);
        }
        const DWORD wait_res = ::WaitForSingleObject(cand.handle.handle, remaining);
        if (wait_res != WAIT_OBJECT_0) {
            any_lingering = true;
            if (lingering_out != nullptr) {
                lingering_out->push_back(LingeringProcess{
                    static_cast<std::uint32_t>(cand.pid),
                    cand.creation_time});
            }
        }
    }

    return any_lingering ? CloseOutcome::EscalateTier2Confirm : CloseOutcome::ClosedCleanly;
}

bool ProcessLauncher::force_terminate_confirmed(DWORD pid) const {
    UniqueHandle proc(::OpenProcess(PROCESS_TERMINATE, FALSE, pid));
    if (!proc.valid()) {
        return false;
    }
    return ::TerminateProcess(proc.handle, 1) != FALSE;
}

bool ProcessLauncher::force_terminate_confirmed(
    std::uint32_t pid,
    FILETIME expected_creation_time,
    std::wstring_view expected_exe_name) const {
    if (expected_creation_time.dwLowDateTime == 0 &&
        expected_creation_time.dwHighDateTime == 0) {
        return false;
    }
    FILETIME creation{};
    UniqueHandle proc = open_verified_process(
        pid,
        PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
        to_lower_wide(expected_exe_name),
        creation);
    if (!proc.valid()) {
        return false;
    }
    if (creation.dwLowDateTime != expected_creation_time.dwLowDateTime ||
        creation.dwHighDateTime != expected_creation_time.dwHighDateTime) {
        return false;
    }
    return ::TerminateProcess(proc.handle, 1) != FALSE;
}

std::optional<FILETIME> ProcessLauncher::query_process_creation_time(
    std::uint32_t pid,
    std::wstring_view expected_exe_name) {
    FILETIME creation{};
    UniqueHandle proc = open_verified_process(
        pid,
        PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
        to_lower_wide(expected_exe_name),
        creation);
    if (!proc.valid()) {
        return std::nullopt;
    }
    return creation;
}

}  // namespace jarvis::security
