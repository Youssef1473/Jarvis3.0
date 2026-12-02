#pragma once

#include <cstdint>
#include <future>
#include <span>
#include <string>
#include <vector>

namespace jarvis::system {

struct EverythingResult {
    std::wstring full_path;
    bool is_folder{false};
};

/// Zero-overhead whole-PC NTFS filename lookup via Voidtools Everything Win32 IPC.
/// Exposed as a Tier-1 IPC tool (find_files); intended to run off the Qt GUI thread.
class EverythingIpc {
public:
    static constexpr std::uint32_t kDefaultMaxResults = 25;

    [[nodiscard]] bool is_available() const noexcept;

    [[nodiscard]] static std::vector<EverythingResult> parse_list2_payload(
        std::span<const std::uint8_t> data,
        std::uint32_t max_results);

    [[nodiscard]] std::vector<EverythingResult> find_files(
        const std::wstring& query,
        std::uint32_t max_results = kDefaultMaxResults) const;

    [[nodiscard]] std::future<std::vector<EverythingResult>> find_files_async(
        std::wstring query,
        std::uint32_t max_results = kDefaultMaxResults) const;
};

}  // namespace jarvis::system
