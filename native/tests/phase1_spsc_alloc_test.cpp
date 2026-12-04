#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/audio/vad_wakeword.hpp"
#include "jarvis/ipc/named_pipe_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <numbers>
#include <span>
#include <thread>
#include <vector>

namespace {

thread_local bool g_trap_allocations = false;
thread_local std::size_t g_thread_alloc_count = 0;

struct AudioFrame160 {
    std::array<std::int16_t, 160> samples{};
};

}  // namespace

void* operator new(std::size_t size) {
    if (g_trap_allocations) {
        ++g_thread_alloc_count;
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

TEST_CASE("Phase 1A: SPSC ring buffer performs 0 heap allocations across 100,000 audio frames",
          "[phase1][spsc][alloc]") {
    constexpr std::size_t kRingCapacity = 1024;
    constexpr std::size_t kTotalFrames = 100'000;

    jarvis::audio::SpscRingBuffer<AudioFrame160> ring(kRingCapacity);

    std::atomic<std::size_t> producer_allocs{0};
    std::atomic<std::size_t> consumer_allocs{0};
    std::atomic<std::size_t> frames_consumed{0};

    std::jthread producer([&]() {
        AudioFrame160 frame{};
        frame.samples[0] = 42;
        g_thread_alloc_count = 0;
        g_trap_allocations = true;

        for (std::size_t i = 0; i < kTotalFrames; ++i) {
            frame.samples[1] = static_cast<std::int16_t>(i & 0x7FFF);
            while (!ring.push(frame)) {
                // Spin-yield until consumer drains slot in lock-free test
                std::this_thread::yield();
            }
        }

        g_trap_allocations = false;
        producer_allocs.store(g_thread_alloc_count, std::memory_order_release);
    });

    std::jthread consumer([&]() {
        AudioFrame160 out{};
        g_thread_alloc_count = 0;
        g_trap_allocations = true;

        std::size_t count = 0;
        while (count < kTotalFrames) {
            if (ring.pop(out)) {
                ++count;
            } else {
                std::this_thread::yield();
            }
        }

        g_trap_allocations = false;
        consumer_allocs.store(g_thread_alloc_count, std::memory_order_release);
        frames_consumed.store(count, std::memory_order_release);
    });

    producer.join();
    consumer.join();

    const std::size_t p_allocs = producer_allocs.load(std::memory_order_acquire);
    const std::size_t c_allocs = consumer_allocs.load(std::memory_order_acquire);

    std::cout << "[Phase1A SPSC] frames=" << frames_consumed.load(std::memory_order_acquire)
              << " producer_allocs=" << p_allocs
              << " consumer_allocs=" << c_allocs << '\n';

    REQUIRE(frames_consumed.load(std::memory_order_acquire) == kTotalFrames);
    REQUIRE(p_allocs == 0);
    REQUIRE(c_allocs == 0);
}

TEST_CASE("Linear PCM resampler converts 22050 Hz mono and 48000 Hz stereo to 24000 Hz mono accurately",
          "[pass1][audio][resample]") {
    constexpr std::uint32_t kSrcRate22k = 22050;
    constexpr std::uint32_t kDstRate24k = 24000;
    constexpr double kAmplitude = 10000.0;

    std::vector<std::int16_t> sine_22k(kSrcRate22k);
    for (std::size_t i = 0; i < sine_22k.size(); ++i) {
        const double phase =
            2.0 * std::numbers::pi * 440.0 * static_cast<double>(i) / static_cast<double>(kSrcRate22k);
        sine_22k[i] = static_cast<std::int16_t>(std::lround(kAmplitude * std::sin(phase)));
    }

    std::vector<std::int16_t> scratch;
    jarvis::ipc::resample_pcm_linear_mono(
        std::span<const std::int16_t>(sine_22k),
        kSrcRate22k,
        1,
        kDstRate24k,
        scratch);

    REQUIRE(scratch.size() >= 23998);
    REQUIRE(scratch.size() <= 24002);

    double sum_sq = 0.0;
    for (const std::int16_t s : scratch) {
        REQUIRE(s > -32768);
        REQUIRE(s < 32767);
        REQUIRE(std::abs(static_cast<int>(s)) <= 10000);
        const double d = static_cast<double>(s);
        sum_sq += d * d;
    }
    const double rms = std::sqrt(sum_sq / static_cast<double>(scratch.size()));
    const double expected_rms = kAmplitude / std::sqrt(2.0);
    REQUIRE(rms >= expected_rms * 0.95);
    REQUIRE(rms <= expected_rms * 1.05);

    // Same-rate mono pass-through preserves exact samples.
    const std::vector<std::int16_t> expected_passthrough = scratch;
    std::vector<std::int16_t> passthrough_out;
    jarvis::ipc::resample_pcm_linear_mono(
        std::span<const std::int16_t>(expected_passthrough),
        kDstRate24k,
        1,
        kDstRate24k,
        passthrough_out);
    REQUIRE(passthrough_out == expected_passthrough);

    // Interleaved stereo 48000 Hz (480 frames: L=1000, R=3000) -> 24000 Hz mono (~2000).
    std::vector<std::int16_t> stereo_48k(480U * 2U);
    for (std::size_t frame = 0; frame < 480; ++frame) {
        stereo_48k[frame * 2U] = 1000;
        stereo_48k[frame * 2U + 1U] = 3000;
    }
    jarvis::ipc::resample_pcm_linear_mono(
        std::span<const std::int16_t>(stereo_48k),
        48000,
        2,
        kDstRate24k,
        scratch);
    REQUIRE(scratch.size() >= 239);
    REQUIRE(scratch.size() <= 241);
    for (const std::int16_t s : scratch) {
        REQUIRE(s >= 1999);
        REQUIRE(s <= 2001);
    }

    // Pre-reserved scratch performs zero reallocations in steady state.
    std::vector<std::int16_t> steady_scratch;
    steady_scratch.reserve(65536);
    const std::size_t cap_before = steady_scratch.capacity();
    g_thread_alloc_count = 0;
    g_trap_allocations = true;
    jarvis::ipc::resample_pcm_linear_mono(
        std::span<const std::int16_t>(sine_22k),
        kSrcRate22k,
        1,
        kDstRate24k,
        steady_scratch);
    jarvis::ipc::resample_pcm_linear_mono(
        std::span<const std::int16_t>(stereo_48k),
        48000,
        2,
        kDstRate24k,
        steady_scratch);
    g_trap_allocations = false;
    REQUIRE(steady_scratch.capacity() == cap_before);
    REQUIRE(g_thread_alloc_count == 0);

    // Invalid inputs safely yield an empty output buffer without UB.
    const std::array<std::int16_t, 3> odd_samples{10, 20, 30};
    const auto expect_empty = [&](std::span<const std::int16_t> in,
                                  std::uint32_t sr,
                                  std::uint16_t ch,
                                  std::uint32_t dr) {
        scratch.assign({1, 2, 3});
        jarvis::ipc::resample_pcm_linear_mono(in, sr, ch, dr, scratch);
        REQUIRE(scratch.empty());
    };
    expect_empty(std::span<const std::int16_t>{}, 22050, 1, 24000);
    expect_empty(std::span<const std::int16_t>(sine_22k), 0, 1, 24000);
    expect_empty(std::span<const std::int16_t>(sine_22k), 22050, 1, 0);
    expect_empty(std::span<const std::int16_t>(sine_22k), 22050, 0, 24000);
    expect_empty(std::span<const std::int16_t>(sine_22k), 22050, 3, 24000);
    expect_empty(std::span<const std::int16_t>(odd_samples), 48000, 2, 24000);
}

TEST_CASE("Phase 1: VadWakeword reports degraded status when ONNX models are absent",
          "[phase1][vad][cfg01]") {
    jarvis::audio::SpscRingBuffer<std::int16_t> capture_ring(4096);
    jarvis::audio::VadWakeword vad(capture_ring);

    std::filesystem::path wake_words_path;
    for (const auto& candidate : {
             std::filesystem::path("config/wake_words.json"),
             std::filesystem::path("../config/wake_words.json"),
             std::filesystem::path("../../config/wake_words.json"),
         }) {
        if (std::filesystem::exists(candidate)) {
            wake_words_path = candidate;
            break;
        }
    }
    REQUIRE_FALSE(wake_words_path.empty());
    REQUIRE(vad.load_config(wake_words_path));

    const auto st = vad.status();
    REQUIRE(st.degraded);
    REQUIRE_FALSE(st.vad_model_loaded);
    REQUIRE(st.wakeword_models_loaded == 0);
}
