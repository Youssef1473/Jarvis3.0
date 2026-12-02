#pragma once

#include <filesystem>

namespace jarvis::system {

/// Resolves the Jarvis project/runtime root directory independently of CWD.
/// Checks CWD for config/allowlist.json first, then walks up from the running
/// executable's directory (up to 6 parent levels) for config/allowlist.json,
/// falling back to std::filesystem::current_path().
[[nodiscard]] std::filesystem::path resolve_project_root();

}  // namespace jarvis::system
