#include "jarvis/system/app_paths.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>
#include <system_error>

namespace jarvis::system {
namespace {

bool has_config_marker(const std::filesystem::path& root) noexcept {
    std::error_code ec;
    return std::filesystem::exists(root / "config" / "allowlist.json", ec);
}

}  // namespace

std::filesystem::path resolve_project_root() {
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty() && has_config_marker(cwd)) {
        return cwd;
    }

    std::wstring exe_buf(4096, L'\0');
    const DWORD len = ::GetModuleFileNameW(
        nullptr, exe_buf.data(), static_cast<DWORD>(exe_buf.size()));
    if (len > 0 && len < exe_buf.size()) {
        exe_buf.resize(len);
        std::filesystem::path probe = std::filesystem::path(exe_buf).parent_path();
        for (int depth = 0; depth <= 6 && !probe.empty(); ++depth) {
            if (has_config_marker(probe)) {
                return probe;
            }
            const std::filesystem::path parent = probe.parent_path();
            if (parent == probe) {
                break;
            }
            probe = parent;
        }
    }

    return cwd;
}

}  // namespace jarvis::system
