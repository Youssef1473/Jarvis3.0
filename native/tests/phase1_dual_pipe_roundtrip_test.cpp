#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/audio/vad_wakeword.hpp"
#include "jarvis/ipc/named_pipe_server.hpp"
#include "jarvis/ipc/worker_supervisor.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <mutex>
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

TEST_CASE("NamedPipeServer stop during concurrent send_control and send_audio never hits ERROR_INVALID_HANDLE",
          "[phase1][ipc][shutdown]") {
    constexpr int kCycles = 150;
    std::atomic<std::uint64_t> invalid_handle_errors{0};

    std::array<std::int16_t, 160> pcm{};
    pcm.fill(777);

    auto connect_client = [](const wchar_t* pipe_name) -> HANDLE {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            HANDLE h = ::CreateFileW(
                pipe_name,
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                return h;
            }
            std::this_thread::yield();
        }
        return INVALID_HANDLE_VALUE;
    };

    for (int cycle = 0; cycle < kCycles; ++cycle) {
        jarvis::audio::SpscRingBuffer<std::int16_t> playback_ring(4096);
        std::atomic<std::uint64_t> active_epoch{1};
        jarvis::ipc::NamedPipeServer server(active_epoch, playback_ring);
        REQUIRE(server.start());

        HANDLE ctrl_client = connect_client(jarvis::ipc::kCtrlPipeName);
        HANDLE audio_client = connect_client(jarvis::ipc::kAudioPipeName);
        REQUIRE(ctrl_client != INVALID_HANDLE_VALUE);
        REQUIRE(audio_client != INVALID_HANDLE_VALUE);

        const auto conn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!(server.is_ctrl_connected() && server.is_audio_connected()) &&
               std::chrono::steady_clock::now() < conn_deadline) {
            std::this_thread::yield();
        }
        REQUIRE(server.is_ctrl_connected());
        REQUIRE(server.is_audio_connected());

        std::atomic<bool> stop_writers{false};
        std::atomic<std::uint64_t> writes_attempted{0};

        auto drain_client = [](HANDLE h) {
            std::array<std::uint8_t, 4096> buf{};
            DWORD bytes_read = 0;
            while (::ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) &&
                   bytes_read > 0) {
            }
        };

        std::jthread r1(drain_client, ctrl_client);
        std::jthread r2(drain_client, audio_client);

        auto ctrl_writer = [&]() {
            while (!stop_writers.load(std::memory_order_acquire)) {
                ::SetLastError(ERROR_SUCCESS);
                const bool ok = server.send_control(R"({"type":"ping","epoch_id":1})");
                if (!ok && ::GetLastError() == ERROR_INVALID_HANDLE) {
                    invalid_handle_errors.fetch_add(1, std::memory_order_relaxed);
                }
                writes_attempted.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield();
            }
        };

        auto audio_writer = [&]() {
            while (!stop_writers.load(std::memory_order_acquire)) {
                ::SetLastError(ERROR_SUCCESS);
                const bool ok = server.send_audio(
                    1, 16000, 1, std::span<const std::int16_t>(pcm));
                if (!ok && ::GetLastError() == ERROR_INVALID_HANDLE) {
                    invalid_handle_errors.fetch_add(1, std::memory_order_relaxed);
                }
                writes_attempted.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield();
            }
        };

        std::jthread t1(ctrl_writer);
        std::jthread t2(ctrl_writer);
        std::jthread t3(audio_writer);
        std::jthread t4(audio_writer);

        while (writes_attempted.load(std::memory_order_relaxed) < 20) {
            std::this_thread::yield();
        }

        server.stop();
        stop_writers.store(true, std::memory_order_release);

        t1.join();
        t2.join();
        t3.join();
        t4.join();

        ::CloseHandle(ctrl_client);
        ::CloseHandle(audio_client);
        r1.join();
        r2.join();
    }

    REQUIRE(invalid_handle_errors.load() == 0);
}

TEST_CASE("VadWakeword tracks cumulative utterance_bytes and resets on PTT re-press",
          "[phase1][ipc][utterance_bytes]") {
    jarvis::audio::SpscRingBuffer<std::int16_t> capture_ring(8192);
    std::uint64_t expected_bytes_on_end = 0;
    std::atomic<int> end_events{0};
    std::atomic<int> frames_emitted{0};

    jarvis::audio::VadWakeword* vad_ptr = nullptr;
    jarvis::audio::VadWakeword vad(
        capture_ring,
        [&](jarvis::audio::CaptureState state, const std::string&) {
            if (state == jarvis::audio::CaptureState::Idle && vad_ptr != nullptr) {
                const nlohmann::json msg{
                    {"type", "speech_end"},
                    {"epoch_id", 1},
                    {"expected_bytes", vad_ptr->utterance_bytes()},
                };
                expected_bytes_on_end = msg.at("expected_bytes").get<std::uint64_t>();
                end_events.fetch_add(1, std::memory_order_release);
            }
        },
        [&](const std::int16_t*, std::size_t) {
            frames_emitted.fetch_add(1, std::memory_order_release);
        });
    vad_ptr = &vad;
    REQUIRE(vad.start());

    vad.on_ptt_pressed();
    REQUIRE(vad.utterance_bytes() == 0);

    std::array<std::int16_t, jarvis::audio::VadWakeword::kVadFrameSamples> loud_frame{};
    loud_frame.fill(2000);
    for (int i = 0; i < 2; ++i) {
        REQUIRE(capture_ring.push_bulk(loud_frame) == loud_frame.size());
        vad.notify_audio_ready();
    }

    const auto frame_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (frames_emitted.load(std::memory_order_acquire) < 2 &&
           std::chrono::steady_clock::now() < frame_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(frames_emitted.load(std::memory_order_acquire) >= 2);
    REQUIRE(vad.utterance_bytes() ==
            static_cast<std::uint64_t>(frames_emitted.load(std::memory_order_acquire)) *
                jarvis::audio::VadWakeword::kVadFrameSamples * sizeof(std::int16_t));

    // Re-pressing PTT must reset utterance_bytes for the new utterance epoch.
    vad.on_ptt_pressed();
    REQUIRE(vad.utterance_bytes() == 0);

    // Push 1 more frame then reset_to_idle() to verify expected_bytes on speech_end.
    const int before = frames_emitted.load(std::memory_order_acquire);
    REQUIRE(capture_ring.push_bulk(loud_frame) == loud_frame.size());
    vad.notify_audio_ready();
    const auto one_frame_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (frames_emitted.load(std::memory_order_acquire) < before + 1 &&
           std::chrono::steady_clock::now() < one_frame_deadline) {
        std::this_thread::yield();
    }
    vad.reset_to_idle();
    REQUIRE(end_events.load(std::memory_order_acquire) == 1);
    REQUIRE(expected_bytes_on_end ==
            jarvis::audio::VadWakeword::kVadFrameSamples * sizeof(std::int16_t));

    vad.stop();
}

TEST_CASE("Task 5.5: Real-pipe JarvisBrainWorker Stage-1 E2E < 500 ms and PTT barge-in cancel < 20 ms",
          "[phase1][phase2][ipc][e2e]") {
    jarvis::audio::SpscRingBuffer<std::int16_t> playback_ring(16384);
    std::atomic<std::uint64_t> active_epoch{1};

    std::mutex ctrl_mu;
    std::condition_variable ctrl_cv;
    std::vector<nlohmann::json> rx_msgs;

    jarvis::ipc::NamedPipeServer server(
        active_epoch,
        playback_ring,
        [&](std::string_view msg_utf8) {
            const auto doc = nlohmann::json::parse(msg_utf8, nullptr, false);
            if (!doc.is_discarded()) {
                {
                    std::lock_guard<std::mutex> lock(ctrl_mu);
                    rx_msgs.push_back(doc);
                }
                ctrl_cv.notify_all();
            }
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
    cfg.module_name = L"jarvis_brain.main";

    jarvis::ipc::WorkerSupervisor supervisor(cfg);
    REQUIRE(supervisor.launch());

    const auto connect_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    {
        std::unique_lock<std::mutex> lock(ctrl_mu);
        const bool ready = ctrl_cv.wait_until(lock, connect_deadline, [&]() {
            for (const auto& m : rx_msgs) {
                if (m.value("type", std::string{}) == "worker_ready") {
                    return true;
                }
            }
            return false;
        });
        REQUIRE(ready);
    }
    while (!(server.is_ctrl_connected() && server.is_audio_connected()) &&
           std::chrono::steady_clock::now() < connect_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(server.is_ctrl_connected());
    REQUIRE(server.is_audio_connected());

    // 1) Stage-1 deterministic OS command E2E across real named pipe (gate < 500 ms)
    const auto s1_t0 = std::chrono::steady_clock::now();
    REQUIRE(server.send_control(R"({"type":"text_query","epoch_id":1,"text":"mute volume"})"));
    {
        std::unique_lock<std::mutex> lock(ctrl_mu);
        const bool got_tool_req = ctrl_cv.wait_until(
            lock,
            s1_t0 + std::chrono::seconds(5),
            [&]() {
                for (const auto& m : rx_msgs) {
                    if (m.value("type", std::string{}) == "tool_request" &&
                        m.value("epoch_id", 0) == 1 &&
                        m.value("kind", std::string{}) == "volume_media") {
                        return true;
                    }
                }
                return false;
            });
        REQUIRE(got_tool_req);
    }
    const auto s1_t1 = std::chrono::steady_clock::now();
    const double stage1_e2e_ms =
        std::chrono::duration<double, std::milli>(s1_t1 - s1_t0).count();

    // 2) PTT barge-in cancel delivery across real named pipe (gate < 20 ms)
    const auto cancel_t0 = std::chrono::steady_clock::now();
    active_epoch.store(2, std::memory_order_release);
    REQUIRE(server.send_cancel(2));
    const auto cancel_t1 = std::chrono::steady_clock::now();
    const double barge_in_cancel_ms =
        std::chrono::duration<double, std::milli>(cancel_t1 - cancel_t0).count();

    // Verify worker honors cancel(2): stale epoch 1 query must be dropped, epoch 2 must succeed.
    REQUIRE(server.send_control(R"({"type":"text_query","epoch_id":1,"text":"volume up"})"));
    REQUIRE(server.send_control(R"({"type":"text_query","epoch_id":2,"text":"unmute volume"})"));
    {
        std::unique_lock<std::mutex> lock(ctrl_mu);
        const bool got_epoch2 = ctrl_cv.wait_until(
            lock,
            std::chrono::steady_clock::now() + std::chrono::seconds(5),
            [&]() {
                for (const auto& m : rx_msgs) {
                    if (m.value("type", std::string{}) == "tool_request" &&
                        m.value("epoch_id", 0) == 2 &&
                        m.value("kind", std::string{}) == "volume_media") {
                        return true;
                    }
                }
                return false;
            });
        REQUIRE(got_epoch2);
        for (const auto& m : rx_msgs) {
            if (m.value("type", std::string{}) == "tool_request" &&
                m.value("epoch_id", 0) == 1) {
                const auto argv = m.value("argv", std::vector<std::string>{});
                REQUIRE((argv.empty() || argv[0] != "up"));
            }
        }
    }

    std::cout << "[Task5.5 Real-Pipe] stage1_e2e_ms=" << stage1_e2e_ms
              << " barge_in_cancel_ms=" << barge_in_cancel_ms << '\n';

    REQUIRE(stage1_e2e_ms < 500.0);
    REQUIRE(barge_in_cancel_ms < 20.0);

    supervisor.shutdown();
    server.stop();
}
