#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/ipc/named_pipe_server.hpp"
#include "jarvis/ipc/worker_supervisor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <thread>
#include <vector>

TEST_CASE("Pass 1: Live C++ <-> Python dual-pipe concurrent control + audio round-trip",
          "[pass1][ipc][roundtrip]") {
    jarvis::audio::SpscRingBuffer<std::int16_t> playback_ring(16384);
    std::atomic<std::uint64_t> active_epoch{1};
    std::vector<std::string> rx_ctrl;

    jarvis::ipc::NamedPipeServer server(
        active_epoch,
        playback_ring,
        [&](std::string_view msg) {
            rx_ctrl.emplace_back(msg);
        });
    REQUIRE(server.start());

    std::filesystem::path python_exe = L"python.exe";
    const std::filesystem::path venv_py =
        std::filesystem::path("brain") / ".venv" / "Scripts" / "python.exe";
    if (std::filesystem::exists(venv_py)) {
        python_exe = venv_py;
    }

    jarvis::ipc::WorkerLaunchConfig cfg{};
    cfg.python_executable = python_exe;
    cfg.working_directory = std::filesystem::path("brain");
    cfg.module_name = L"jarvis_brain.main --echo-test";

    jarvis::ipc::WorkerSupervisor supervisor(cfg);
    REQUIRE(supervisor.launch());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!(server.is_ctrl_connected() && server.is_audio_connected()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    REQUIRE(server.is_ctrl_connected());
    REQUIRE(server.is_audio_connected());

    // System-scoped message must not be dropped even if epoch_id is omitted.
    REQUIRE(server.send_control(R"({"type":"gpu_guard","mode":"zero_vram"})"));

    // Send epoch 1 audio frame and expect echo back into playback_ring.
    std::array<std::int16_t, 160> pcm{};
    pcm.fill(1234);
    REQUIRE(server.send_audio(1, 16000, 1, std::span<const std::int16_t>(pcm)));

    const auto audio_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (playback_ring.size() < 160 && std::chrono::steady_clock::now() < audio_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(playback_ring.size() >= 160);

    // Advance epoch to 2 and cancel epoch 1; send epoch 2 frame.
    active_epoch.store(2, std::memory_order_release);
    REQUIRE(server.send_cancel(2));
    playback_ring.clear();

    pcm.fill(4321);
    REQUIRE(server.send_audio(2, 16000, 1, std::span<const std::int16_t>(pcm)));

    const auto epoch2_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (playback_ring.size() < 160 && std::chrono::steady_clock::now() < epoch2_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(playback_ring.size() >= 160);

    std::int16_t sample = 0;
    REQUIRE(playback_ring.pop(sample));
    REQUIRE(sample == 4321);

    supervisor.shutdown();
    server.stop();
}
