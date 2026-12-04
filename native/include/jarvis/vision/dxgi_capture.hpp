#pragma once

#include "jarvis/vision/privacy_filter.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace jarvis::vision {

struct CapturedFrame {
    bool ok{false};
    bool blocked_by_privacy{false};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t stride_bytes{0};
    std::vector<std::uint8_t> bgra_pixels;
    std::string error;
};

/// Single-shot DXGI Desktop Duplication capture.
/// Lazily initializes D3D11/DXGI on first capture_frame() so startup holds 0 MB VRAM,
/// and releases DXGI Desktop Duplication interfaces immediately after capturing a single frame.
class DxgiCapture {
public:
    DxgiCapture();
    ~DxgiCapture();

    DxgiCapture(const DxgiCapture&) = delete;
    DxgiCapture& operator=(const DxgiCapture&) = delete;

    [[nodiscard]] bool warmup_device() const noexcept;
    [[nodiscard]] CapturedFrame capture_frame(const PrivacyFilter* privacy_filter = nullptr) const;
    void release_device() noexcept;
    [[nodiscard]] bool has_device() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jarvis::vision
