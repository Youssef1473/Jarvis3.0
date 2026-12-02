#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace jarvis::vision {

struct OcrResult {
    bool ok{false};
    std::string text;
    std::string error;
};

/// 0-VRAM local CPU OCR via Windows.Media.Ocr (caches initialized OcrEngine).
class WinrtOcr {
public:
    WinrtOcr();
    ~WinrtOcr();

    WinrtOcr(const WinrtOcr&) = delete;
    WinrtOcr& operator=(const WinrtOcr&) = delete;

    [[nodiscard]] bool initialize();
    [[nodiscard]] bool is_initialized() const noexcept;
    [[nodiscard]] OcrResult recognize_bgra(
        std::span<const std::uint8_t> bgra_pixels,
        std::uint32_t width,
        std::uint32_t height) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jarvis::vision
