#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace jarvis::vision {

struct PrivacyCheckResult {
    bool allowed{true};
    std::string executable;
    std::string window_title;
    std::string reason;
};

/// Checks foreground process executable and window title against config/privacy_blocklist.json.
class PrivacyFilter {
public:
    PrivacyFilter();

    [[nodiscard]] bool load_blocklist(const std::filesystem::path& blocklist_json);
    [[nodiscard]] bool is_blocked(
        std::string_view executable,
        std::string_view window_title) const;
    [[nodiscard]] PrivacyCheckResult check_foreground_window() const;
    [[nodiscard]] PrivacyCheckResult check_visible_windows() const;

private:
    static std::string to_lower_ascii(std::string_view s);
    static std::string basename_lower(std::string_view path);

    std::unordered_set<std::string> blocked_executables_;
    std::vector<std::string> blocked_title_keywords_;
};

}  // namespace jarvis::vision
