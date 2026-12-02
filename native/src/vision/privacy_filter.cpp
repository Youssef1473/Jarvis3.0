#include "jarvis/vision/privacy_filter.hpp"

#include <nlohmann/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cctype>
#include <fstream>
#include <vector>

namespace jarvis::vision {
namespace {

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) {
        return {};
    }
    const int len = ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(len), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

}  // namespace

PrivacyFilter::PrivacyFilter() {
    blocked_executables_ = {
        "1password.exe",
        "bitwarden.exe",
        "keepassxc.exe",
        "lastpass.exe",
        "mstsc.exe",
    };
    blocked_title_keywords_ = {
        "inprivate",
        "incognito",
        "private browsing",
        "password",
        "vault",
        "bank",
        "online banking",
    };
}

std::string PrivacyFilter::to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string PrivacyFilter::basename_lower(std::string_view path) {
    const std::size_t pos = path.find_last_of("\\/");
    const std::string_view base = (pos == std::string_view::npos) ? path : path.substr(pos + 1);
    return to_lower_ascii(base);
}

bool PrivacyFilter::load_blocklist(const std::filesystem::path& blocklist_json) {
    std::ifstream in(blocklist_json);
    if (!in.is_open()) {
        return false;
    }

    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return false;
    }

    std::unordered_set<std::string> next_exes;
    if (doc.contains("blocked_executables") && doc["blocked_executables"].is_array()) {
        for (const auto& item : doc["blocked_executables"]) {
            if (item.is_string()) {
                next_exes.insert(basename_lower(item.get<std::string>()));
            }
        }
    }

    std::vector<std::string> next_titles;
    const auto* titles = doc.contains("blocked_window_title_keywords")
                           ? &doc["blocked_window_title_keywords"]
                           : (doc.contains("blocked_title_substrings")
                                  ? &doc["blocked_title_substrings"]
                                  : nullptr);
    if (titles != nullptr && titles->is_array()) {
        for (const auto& item : *titles) {
            if (item.is_string()) {
                next_titles.push_back(to_lower_ascii(item.get<std::string>()));
            }
        }
    }

    if (!next_exes.empty()) {
        blocked_executables_ = std::move(next_exes);
    }
    if (!next_titles.empty()) {
        blocked_title_keywords_ = std::move(next_titles);
    }
    return true;
}

bool PrivacyFilter::is_blocked(
    std::string_view executable,
    std::string_view window_title) const {
    if (blocked_executables_.contains(basename_lower(executable))) {
        return true;
    }
    const std::string title_lower = to_lower_ascii(window_title);
    for (const auto& kw : blocked_title_keywords_) {
        if (!kw.empty() && title_lower.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

PrivacyCheckResult PrivacyFilter::check_foreground_window() const {
    PrivacyCheckResult result{};
    HWND hwnd = ::GetForegroundWindow();
    if (hwnd == nullptr) {
        return result;
    }

    const int title_len = ::GetWindowTextLengthW(hwnd);
    if (title_len > 0) {
        std::wstring wtitle(static_cast<std::size_t>(title_len) + 1, L'\0');
        const int copied = ::GetWindowTextW(hwnd, wtitle.data(), title_len + 1);
        wtitle.resize(static_cast<std::size_t>(copied));
        result.window_title = wide_to_utf8(wtitle);
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0) {
        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (proc != nullptr) {
            std::wstring exe_buf(1024, L'\0');
            DWORD exe_len = static_cast<DWORD>(exe_buf.size());
            if (::QueryFullProcessImageNameW(proc, 0, exe_buf.data(), &exe_len)) {
                exe_buf.resize(exe_len);
                result.executable = wide_to_utf8(exe_buf);
            }
            ::CloseHandle(proc);
        }
    }

    if (is_blocked(result.executable, result.window_title)) {
        result.allowed = false;
        result.reason = "Screen capture refused by privacy_blocklist";
    }
    return result;
}

}  // namespace jarvis::vision
