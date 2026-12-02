#include "jarvis/audio/barge_in_controller.hpp"
#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/audio/wasapi_render.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <span>
#include <thread>
#include <vector>

TEST_CASE("Phase 1A: Live WASAPI PTT barge-in cutoff latency p99 < 20 ms and clean resume",
          "[phase1][barge_in][bench]") {
    constexpr std::size_t kIterations = 50;
    constexpr std::size_t kRingCapacity = 16384;
    constexpr std::size_t kPrefillSamples = 4096;

    jarvis::audio::SpscRingBuffer<std::int16_t> playback_ring(kRingCapacity);
    jarvis::audio::WasapiRender render(playback_ring);
    REQUIRE(render.start());
    REQUIRE(render.wait_until_ready(5000));
    REQUIRE(render.has_audio_device());

    std::atomic<std::uint64_t> last_signaled_epoch{1};
    jarvis::audio::BargeInController controller(
        render, [&](std::uint64_t new_epoch) {
            last_signaled_epoch.store(new_epoch, std::memory_order_release);
        });

    std::array<std::int16_t, kPrefillSamples> prefill{};
    prefill.fill(1024);

    std::vector<double> latencies_ms;
    latencies_ms.reserve(kIterations);

    for (std::size_t i = 0; i < kIterations; ++i) {
        (void)playback_ring.push_bulk(std::span<const std::int16_t>(prefill));
        render.notify_audio_ready();

        const auto resume_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (render.is_stream_paused() &&
               std::chrono::steady_clock::now() < resume_deadline) {
            std::this_thread::yield();
        }
        REQUIRE_FALSE(render.is_stream_paused());
        REQUIRE_FALSE(playback_ring.empty());

        const std::uint64_t expected_flush = render.flush_count() + 1;
        const auto t0 = std::chrono::steady_clock::now();
        const std::uint64_t new_epoch = controller.trigger_barge_in();
        while (render.flush_count() < expected_flush) {
            std::this_thread::yield();
        }
        const auto t1 = std::chrono::steady_clock::now();

        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(t1 - t0).count();
        latencies_ms.push_back(elapsed_ms);

        REQUIRE(new_epoch == i + 2);
        REQUIRE(last_signaled_epoch.load(std::memory_order_acquire) == new_epoch);
        REQUIRE(render.is_stream_paused());
        REQUIRE(playback_ring.empty());
    }

    // Verify playback resumes cleanly on the final post-barge-in epoch.
    (void)playback_ring.push_bulk(std::span<const std::int16_t>(prefill));
    render.notify_audio_ready();
    const auto final_resume_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (render.is_stream_paused() &&
           std::chrono::steady_clock::now() < final_resume_deadline) {
        std::this_thread::yield();
    }
    REQUIRE_FALSE(render.is_stream_paused());

    render.stop();

    std::sort(latencies_ms.begin(), latencies_ms.end());
    const std::size_t p50_idx = (latencies_ms.size() - 1) * 50 / 100;
    const std::size_t p99_idx = (latencies_ms.size() - 1) * 99 / 100;
    const double p50_ms = latencies_ms[p50_idx];
    const double p99_ms = latencies_ms[p99_idx];

    std::cout << "[Phase1A Barge-In] iterations=" << kIterations
              << " p50_ms=" << p50_ms
              << " p99_ms=" << p99_ms << '\n';

    REQUIRE(render.flush_count() == kIterations);
    REQUIRE(p99_ms < 20.0);
}
