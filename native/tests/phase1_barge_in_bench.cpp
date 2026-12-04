#include "jarvis/app_controller.hpp"
#include "jarvis/audio/barge_in_controller.hpp"
#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/audio/vad_wakeword.hpp"
#include "jarvis/audio/wasapi_render.hpp"
#include "jarvis/ipc/named_pipe_server.hpp"
#include "jarvis/ipc/protocol_types.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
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

TEST_CASE("Phase 1A: PTT cancel-before-speech_start ordering, re-press silence reset, and monotonic epoch",
          "[phase1][barge_in][ordering]") {
    jarvis::audio::SpscRingBuffer<std::int16_t> capture_ring(32768);
    jarvis::audio::SpscRingBuffer<std::int16_t> playback_ring(16384);
    jarvis::audio::WasapiRender render(playback_ring);

    std::atomic<std::uint64_t> epoch_source{1};
    jarvis::ipc::NamedPipeServer pipe_server(epoch_source, playback_ring);
    REQUIRE(pipe_server.start());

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

    HANDLE ctrl_client = connect_client(jarvis::ipc::kCtrlPipeName);
    HANDLE audio_client = connect_client(jarvis::ipc::kAudioPipeName);
    REQUIRE(ctrl_client != INVALID_HANDLE_VALUE);
    REQUIRE(audio_client != INVALID_HANDLE_VALUE);

    const auto conn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!(pipe_server.is_ctrl_connected() && pipe_server.is_audio_connected()) &&
           std::chrono::steady_clock::now() < conn_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(pipe_server.is_ctrl_connected());
    REQUIRE(pipe_server.is_audio_connected());

    std::vector<nlohmann::json> ctrl_messages;
    std::mutex ctrl_mu;
    std::atomic<bool> stop_reader{false};
    struct CleanupGuard {
        std::atomic<bool>& stop_flag;
        jarvis::ipc::NamedPipeServer& server;
        HANDLE& ctrl_h;
        HANDLE& audio_h;
        ~CleanupGuard() {
            stop_flag.store(true, std::memory_order_release);
            server.stop();
            if (ctrl_h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(ctrl_h);
                ctrl_h = INVALID_HANDLE_VALUE;
            }
            if (audio_h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(audio_h);
                audio_h = INVALID_HANDLE_VALUE;
            }
        }
    };
    std::jthread ctrl_reader;
    CleanupGuard guard{stop_reader, pipe_server, ctrl_client, audio_client};
    ctrl_reader = std::jthread([&]() {
        while (!stop_reader.load(std::memory_order_acquire)) {
            std::uint32_t len = 0;
            DWORD bytes_read = 0;
            if (!::ReadFile(ctrl_client, &len, sizeof(len), &bytes_read, nullptr) ||
                bytes_read != sizeof(len)) {
                break;
            }
            if (len == 0 || len > jarvis::ipc::kMaxCtrlPayloadBytes) {
                break;
            }
            std::string payload(len, '\0');
            std::size_t total = 0;
            while (total < len) {
                DWORD chunk = 0;
                if (!::ReadFile(
                        ctrl_client,
                        payload.data() + total,
                        static_cast<DWORD>(len - total),
                        &chunk,
                        nullptr) ||
                    chunk == 0) {
                    break;
                }
                total += chunk;
            }
            if (total == len) {
                auto doc = nlohmann::json::parse(payload, nullptr, false);
                if (!doc.is_discarded()) {
                    std::lock_guard<std::mutex> lock(ctrl_mu);
                    ctrl_messages.push_back(std::move(doc));
                }
            }
        }
    });

    std::unique_ptr<jarvis::audio::BargeInController> barge_in;
    jarvis::audio::VadWakeword vad(
        capture_ring,
        [&](jarvis::audio::CaptureState state, const std::string& trigger_id) {
            if (state == jarvis::audio::CaptureState::StreamingSpeech) {
                const std::uint64_t epoch = (trigger_id == "ptt")
                    ? barge_in->active_epoch()
                    : barge_in->advance_epoch();
                nlohmann::json msg{
                    {"type", "speech_start"},
                    {"epoch_id", epoch},
                    {"trigger", trigger_id},
                };
                (void)pipe_server.send_control(msg.dump());
            } else {
                nlohmann::json msg{
                    {"type", "speech_end"},
                    {"epoch_id", barge_in->active_epoch()},
                    {"reason", trigger_id},
                };
                (void)pipe_server.send_control(msg.dump());
            }
        });

    barge_in = std::make_unique<jarvis::audio::BargeInController>(
        render,
        [&](std::uint64_t new_epoch) {
            (void)pipe_server.send_cancel(new_epoch);
            vad.on_ptt_pressed();
        });
    pipe_server.bind_epoch_source(&barge_in->active_epoch_atomic());
    REQUIRE(pipe_server.current_epoch() == 1);

    REQUIRE(vad.start());

    // 1) PTT press from Idle -> must emit cancel(2) before speech_start(2).
    const std::uint64_t ep2 = barge_in->trigger_barge_in();
    REQUIRE(ep2 == 2);
    REQUIRE(vad.state() == jarvis::audio::CaptureState::StreamingSpeech);

    // 2) Push 24 silence frames (just under kHangoverSilenceFrames = 25).
    std::array<std::int16_t, jarvis::audio::VadWakeword::kVadFrameSamples> silence{};
    for (int i = 0; i < 24; ++i) {
        REQUIRE(capture_ring.push_bulk(std::span<const std::int16_t>(silence)) == silence.size());
    }
    vad.notify_audio_ready();
    const auto vad_deadline1 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (vad.vad_invocations() < 24 && std::chrono::steady_clock::now() < vad_deadline1) {
        std::this_thread::yield();
    }
    REQUIRE(vad.vad_invocations() >= 24);
    REQUIRE(vad.state() == jarvis::audio::CaptureState::StreamingSpeech);

    // 3) PTT re-press while already StreamingSpeech -> must emit cancel(3) before speech_start(3)
    //    AND reset silence_frames so the next 5 silence frames do NOT drop back to Idle.
    const std::uint64_t ep3 = barge_in->trigger_barge_in();
    REQUIRE(ep3 == 3);

    for (int i = 0; i < 5; ++i) {
        REQUIRE(capture_ring.push_bulk(std::span<const std::int16_t>(silence)) == silence.size());
    }
    vad.notify_audio_ready();
    const auto vad_deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (vad.vad_invocations() < 29 && std::chrono::steady_clock::now() < vad_deadline2) {
        std::this_thread::yield();
    }
    REQUIRE(vad.vad_invocations() >= 29);
    REQUIRE(vad.state() == jarvis::audio::CaptureState::StreamingSpeech);

    const auto msg_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < msg_deadline) {
        std::lock_guard<std::mutex> lock(ctrl_mu);
        if (ctrl_messages.size() >= 4) {
            break;
        }
        std::this_thread::yield();
    }

    stop_reader.store(true, std::memory_order_release);
    vad.stop();
    pipe_server.stop();
    ::CloseHandle(ctrl_client);
    ::CloseHandle(audio_client);
    ctrl_reader.join();

    std::lock_guard<std::mutex> lock(ctrl_mu);
    REQUIRE(ctrl_messages.size() >= 4);
    REQUIRE(ctrl_messages[0]["type"] == "cancel");
    REQUIRE(ctrl_messages[0]["epoch_id"] == 2);
    REQUIRE(ctrl_messages[1]["type"] == "speech_start");
    REQUIRE(ctrl_messages[1]["epoch_id"] == 2);
    REQUIRE(ctrl_messages[2]["type"] == "cancel");
    REQUIRE(ctrl_messages[2]["epoch_id"] == 3);
    REQUIRE(ctrl_messages[3]["type"] == "speech_start");
    REQUIRE(ctrl_messages[3]["epoch_id"] == 3);

    // 4) Concurrent advance_epoch() + trigger_barge_in() never regresses pipe_server.current_epoch().
    std::atomic<bool> stop_stress{false};
    std::atomic<bool> regressed{false};
    std::jthread advancer([&]() {
        while (!stop_stress.load(std::memory_order_acquire)) {
            (void)barge_in->advance_epoch();
            std::this_thread::yield();
        }
    });
    std::jthread observer([&]() {
        std::uint64_t prev = pipe_server.current_epoch();
        while (!stop_stress.load(std::memory_order_acquire)) {
            const std::uint64_t cur = pipe_server.current_epoch();
            if (cur < prev) {
                regressed.store(true, std::memory_order_release);
            }
            prev = cur;
            std::this_thread::yield();
        }
    });
    for (int i = 0; i < 25; ++i) {
        (void)barge_in->trigger_barge_in();
        std::this_thread::yield();
    }
    stop_stress.store(true, std::memory_order_release);
    advancer.join();
    observer.join();
    REQUIRE_FALSE(regressed.load(std::memory_order_acquire));
    REQUIRE(pipe_server.current_epoch() == barge_in->active_epoch());

    // 5) bind_epoch_source(nullptr) safely falls back without crashing.
    pipe_server.bind_epoch_source(nullptr);
    REQUIRE(pipe_server.current_epoch() == 1);
}

TEST_CASE("Phase 1/2: Slow vision/tool work on tool_worker_ does not HOL-block cancel/gpu_guard (< 20 ms) and stale epoch_id is dropped",
          "[phase1][latency][hol_blocking]") {
    jarvis::AppController controller;
    controller.set_slow_tool_delay_for_test(std::chrono::milliseconds(550));
    REQUIRE(controller.initialize_ipc_for_test());

    auto connect_client = [](const wchar_t* pipe_name) -> HANDLE {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            HANDLE h = ::CreateFileW(
                pipe_name,
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                return h;
            }
            std::this_thread::yield();
        }
        return INVALID_HANDLE_VALUE;
    };

    HANDLE ctrl_client = connect_client(jarvis::ipc::kCtrlPipeName);
    HANDLE audio_client = connect_client(jarvis::ipc::kAudioPipeName);
    REQUIRE(ctrl_client != INVALID_HANDLE_VALUE);
    REQUIRE(audio_client != INVALID_HANDLE_VALUE);

    HANDLE read_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE write_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(read_event != nullptr);
    REQUIRE(write_event != nullptr);
    REQUIRE(stop_event != nullptr);

    std::vector<nlohmann::json> ctrl_messages;
    std::mutex ctrl_mu;
    std::condition_variable ctrl_cv;

    std::jthread ctrl_reader;
    struct CleanupGuard {
        HANDLE& stop_ev;
        HANDLE& read_ev;
        HANDLE& write_ev;
        std::jthread& reader;
        jarvis::AppController& ctrl;
        HANDLE& ctrl_h;
        HANDLE& audio_h;
        ~CleanupGuard() {
            if (stop_ev != nullptr) {
                ::SetEvent(stop_ev);
            }
            if (ctrl_h != INVALID_HANDLE_VALUE) {
                ::CancelIoEx(ctrl_h, nullptr);
            }
            if (reader.joinable()) {
                reader.join();
            }
            ctrl.shutdown();
            if (ctrl_h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(ctrl_h);
                ctrl_h = INVALID_HANDLE_VALUE;
            }
            if (audio_h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(audio_h);
                audio_h = INVALID_HANDLE_VALUE;
            }
            if (stop_ev != nullptr) {
                ::CloseHandle(stop_ev);
                stop_ev = nullptr;
            }
            if (write_ev != nullptr) {
                ::CloseHandle(write_ev);
                write_ev = nullptr;
            }
            if (read_ev != nullptr) {
                ::CloseHandle(read_ev);
                read_ev = nullptr;
            }
        }
    };
    CleanupGuard cleanup{stop_event, read_event, write_event, ctrl_reader, controller, ctrl_client, audio_client};

    auto read_exact_overlapped = [&](HANDLE pipe, void* dst, DWORD bytes_wanted) -> bool {
        DWORD total = 0;
        while (total < bytes_wanted) {
            ::ResetEvent(read_event);
            OVERLAPPED ov{};
            ov.hEvent = read_event;
            DWORD got = 0;
            const BOOL ok = ::ReadFile(
                pipe,
                static_cast<std::uint8_t*>(dst) + total,
                bytes_wanted - total,
                &got,
                &ov);
            if (!ok) {
                if (::GetLastError() != ERROR_IO_PENDING) {
                    return false;
                }
                HANDLE waits[2] = {read_event, stop_event};
                const DWORD w = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w != WAIT_OBJECT_0) {
                    ::CancelIoEx(pipe, &ov);
                    DWORD dummy = 0;
                    (void)::GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                    return false;
                }
                if (!::GetOverlappedResult(pipe, &ov, &got, FALSE)) {
                    return false;
                }
            }
            if (got == 0) {
                return false;
            }
            total += got;
        }
        return true;
    };

    auto write_exact_overlapped = [&](HANDLE pipe, const void* src, DWORD bytes_to_write) -> bool {
        ::ResetEvent(write_event);
        OVERLAPPED ov{};
        ov.hEvent = write_event;
        DWORD written = 0;
        const BOOL ok = ::WriteFile(pipe, src, bytes_to_write, &written, &ov);
        if (!ok) {
            if (::GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            if (!::GetOverlappedResult(pipe, &ov, &written, TRUE)) {
                return false;
            }
        }
        return written == bytes_to_write;
    };

    ctrl_reader = std::jthread([&]() {
        while (::WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0) {
            std::uint32_t len = 0;
            if (!read_exact_overlapped(ctrl_client, &len, sizeof(len))) {
                break;
            }
            if (len == 0 || len > jarvis::ipc::kMaxCtrlPayloadBytes) {
                break;
            }
            std::string payload(len, '\0');
            if (!read_exact_overlapped(ctrl_client, payload.data(), len)) {
                break;
            }
            auto doc = nlohmann::json::parse(payload, nullptr, false);
            if (!doc.is_discarded()) {
                {
                    std::lock_guard<std::mutex> lock(ctrl_mu);
                    ctrl_messages.push_back(std::move(doc));
                }
                ctrl_cv.notify_all();
            }
        }
    });

    // Send a 550 ms vision_request over the control pipe so it enters handle_ctrl_json.
    const std::string slow_vision = nlohmann::json{
        {"type", "vision_request"},
        {"epoch_id", controller.active_epoch()},
        {"request_id", "slow-vis-1"},
        {"query", "describe screen"},
    }.dump();
    const std::uint32_t slow_len = static_cast<std::uint32_t>(slow_vision.size());
    REQUIRE(write_exact_overlapped(ctrl_client, &slow_len, sizeof(slow_len)));
    REQUIRE(write_exact_overlapped(ctrl_client, slow_vision.data(), slow_len));

    // Give the worker 50 ms to pick up vision_request and enter the 550 ms slow path.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // 1) Fast cancel via trigger_ptt() must arrive in < 20 ms while slow vision is in flight.
    const auto t_cancel_0 = std::chrono::steady_clock::now();
    controller.trigger_ptt();
    bool got_cancel = false;
    {
        std::unique_lock<std::mutex> lock(ctrl_mu);
        got_cancel = ctrl_cv.wait_for(lock, std::chrono::milliseconds(200), [&]() {
            return std::any_of(ctrl_messages.begin(), ctrl_messages.end(), [](const nlohmann::json& m) {
                return m.value("type", "") == "cancel" && m.value("epoch_id", std::uint64_t{0}) == 2;
            });
        });
    }
    const double cancel_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_cancel_0).count();
    REQUIRE(got_cancel);
    REQUIRE(cancel_ms < 20.0);

    // 2) Fast gpu_guard control message must arrive in < 20 ms while slow vision is in flight.
    const auto t_gpu_0 = std::chrono::steady_clock::now();
    controller.trigger_gpu_guard_process_for_test(99999, true);
    bool got_gpu_guard = false;
    {
        std::unique_lock<std::mutex> lock(ctrl_mu);
        got_gpu_guard = ctrl_cv.wait_for(lock, std::chrono::milliseconds(200), [&]() {
            return std::any_of(ctrl_messages.begin(), ctrl_messages.end(), [](const nlohmann::json& m) {
                return m.value("type", "") == "gpu_guard" && m.value("mode", "") == "zero_vram";
            });
        });
    }
    const double gpu_guard_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_gpu_0).count();
    REQUIRE(got_gpu_guard);
    REQUIRE(gpu_guard_ms < 20.0);

    // 3) Stale epoch_id message queued prior to advance_epoch() must be dropped in handle_ctrl_json.
    const std::uint64_t new_epoch = controller.advance_epoch_for_test();
    REQUIRE(new_epoch >= 3);
    const std::string stale_find = nlohmann::json{
        {"type", "find_files_request"},
        {"epoch_id", 1},
        {"request_id", "stale-ff-1"},
        {"query", "nonexistent_jarvis_probe_xyz"},
    }.dump();
    controller.handle_ctrl_json(stale_find);

    // Wait briefly to ensure no stale find_files_result is emitted.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
        std::lock_guard<std::mutex> lock(ctrl_mu);
        const bool leaked_stale = std::any_of(
            ctrl_messages.begin(),
            ctrl_messages.end(),
            [](const nlohmann::json& m) {
                return m.value("type", "") == "find_files_result" &&
                       m.value("request_id", "") == "stale-ff-1";
            });
        REQUIRE_FALSE(leaked_stale);
    }

    ::SetEvent(stop_event);
    ::CancelIoEx(ctrl_client, nullptr);
    ctrl_reader.join();
    controller.shutdown();
}
