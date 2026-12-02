#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::guard {

/// 0.5 Hz DXGI external VRAM usage sampler using a Win32 waitable timer (zero Sleep).
class VramMonitor {
public:
    static constexpr std::uint64_t kDefaultThresholdMb = 1200;
    static constexpr std::uint32_t kDefaultIntervalMs = 2000;  // 0.5 Hz

    using VramSampleCallback = std::function<void(std::uint64_t used_mb, bool over_threshold)>;

    explicit VramMonitor(
        std::uint64_t threshold_mb = kDefaultThresholdMb,
        VramSampleCallback on_sample = {}) noexcept;
    ~VramMonitor();

    VramMonitor(const VramMonitor&) = delete;
    VramMonitor& operator=(const VramMonitor&) = delete;

    [[nodiscard]] bool start(std::uint32_t interval_ms = kDefaultIntervalMs);
    void stop();

    /// Queries DXGI IDXGIAdapter3::QueryVideoMemoryInfo for non-zero local VRAM usage.
    [[nodiscard]] std::uint64_t sample_used_mb() const noexcept;
    [[nodiscard]] std::uint64_t last_sampled_mb() const noexcept;
    [[nodiscard]] std::uint64_t threshold_mb() const noexcept;

private:
    void sampler_thread_proc(std::uint32_t interval_ms);

    std::uint64_t threshold_mb_;
    VramSampleCallback on_sample_;
    std::atomic<std::uint64_t> last_sampled_mb_{0};
    std::atomic<bool> running_{false};
    HANDLE stop_event_{nullptr};
    HANDLE timer_{nullptr};
    std::jthread thread_;
};

}  // namespace jarvis::guard
