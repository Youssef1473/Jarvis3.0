# Jarvis End-to-End Stabilization & Enhancement Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Fix all framing, sample-rate, IPC lifecycle, tool/vision/volume wiring, path-resolution, dependency, and UI usability gaps so Jarvis works reliably end-to-end and passes all Phase 1–5 gates.

**Architecture:** Preserve the strict two-process boundary (`jarvis_core.exe` C++20/Qt6.12 Widgets owning audio/IPC/sandbox/DXGI/OCR and `jarvis_brain` Python 3.12 asyncio owning STT/routing/TTS/memory/VLM). Add explicit `speech_start`/`speech_end`/`text_query` turn framing, IOCP-thread linear resampling (`22050 -> 24000 Hz`), generation-guarded `OVERLAPPED` drain on pipe reconnect, COM endpoint volume control, single-shot DXGI adapter enumeration + vision request flow, CWD-independent path resolution, and a pure-Qt prompt/PTT/status bar.

**Tech Stack:** C++20 (MSVC + Ninja + CMake + Qt 6.12 Widgets + Win32 IOCP/WASAPI/DXGI/COM), Catch2 v3.7.1, Python 3.12 (`asyncio`, `ctypes` Win32 overlapped I/O, `httpx`, `piper-tts`, `faster-whisper`, `Pillow`, `numpy`, `sqlite3` WAL+FTS5), `pytest` + `pytest-asyncio`.

**Spec:** [2026-12-01-jarvis-e2e-stabilization-design.md](file:///C:/Users/Youssef/Projects/Jarvis/docs/superpowers/specs/2026-12-01-jarvis-e2e-stabilization-design.md)

## Global Constraints
- **Process A (`jarvis_core.exe`):** Idle CPU `< 1%`, resident RAM `< 60 MB`, VRAM `0 MB` (pure `Qt6::Widgets`, `CMAKE_AUTOUIC OFF`, `QT_NO_KEYWORDS`, zero `QtQuick`/`QtQml`/`QtWebEngine`/`QtOpenGLWidgets`).
- **Process B (`jarvis_brain`):** Idle RAM `< 250 MB`; GPU VRAM `< 3.0 GB` active, `0 MB` under GPU Guard standby.
- **Latency Gates:** PTT barge-in `< 20 ms`; Stage-1 command `< 500 ms` (router `< 5 ms`); TTS time-to-first-audio `< 1.0–1.5 s`; 10k hybrid SQLite lookup `< 50 ms`; single-shot DXGI capture `< 15 ms`.
- **Banned Patterns:** NO polling loops (`Sleep`, `sleep_for`, `time.sleep`) in audio/pipe/hotkey/UI loops; NO allocations or mutexes in WASAPI audio threads; NO shell interpolation (`shell=True`, `cmd /c`, `system`); NO Base64 audio over JSON; NO continuous screen capture; NO UI thread blocking for pipe I/O, Everything, hashing, or DXGI.
- **Stale-Epoch Drop Law:** Control messages (if turn-scoped) and audio frames with `epoch_id != active_epoch` must be discarded in O(1).

## Review Focus
- **Stale IOCP completions during rapid disconnect/reconnect:** An aborted `WriteFile` or `ReadFile` completion arriving on IOCP *after* `begin_connect` starts must not trigger a second `reconnect_pipe` or corrupt `OVERLAPPED`.
- **Audio ring overflow / unbounded utterance buffering:** Continuous speech or slow Python STT must cap buffered PCM (30 s max) and never stall WASAPI capture/render threads.
- **Pitch/speed distortion on TTS playback:** Piper `22050 Hz` PCM vs `WasapiRender` `24000 Hz` vs `16000 Hz` echo test frames must all play at natural speed and pitch.
- **Missing external AI services (`faster-whisper`, Ollama, `GEMINI_API_KEY`):** Failures during a turn must notify the user cleanly without crashing `asyncio.TaskGroup` or hanging future turns.
- **Hybrid GPU (Optimus) + headless/Low-IL DXGI failures:** `DxgiCapture` must scan all `IDXGIFactory1` adapters for the desktop output and reset its device cleanly on `E_ACCESSDENIED` / `DXGI_ERROR_UNSUPPORTED`.

---

### Task 1: Fix Dual-Pipe Lifecycle & Overlapped I/O Races (C++ & Python)

**Files:**
- Modify: `native/include/jarvis/ipc/named_pipe_server.hpp`
- Modify: `native/src/ipc/named_pipe_server.cpp:217-278`
- Modify: `brain/jarvis_brain/ipc/pipe_client.py:93-250`
- Test: `native/tests/phase1_dual_pipe_roundtrip_test.cpp`
- Create: `brain/tests/test_pipe_client.py`

**Interfaces:**
- Consumes: Win32 `CancelIoEx`, `DisconnectNamedPipe`, `WaitNamedPipeW`, `GetOverlappedResult`.
- Produces:
  - C++ `PipeChannel` generation-guarded `IoContext` (`std::uint64_t generation`, `bool read_in_flight`, `bool write_in_flight`, `bool reconnect_pending`) in `named_pipe_server.hpp/.cpp`.
  - Python `DualPipeClient.connect(self, timeout_s: float = 5.0) -> None` and clean `DualPipeClient.close(self) -> None` in `pipe_client.py`.

- [ ] **Step 1: Write failing Python unit tests for `DualPipeClient` partial-open cleanup and broken-pipe write `EOFError`**

Create `brain/tests/test_pipe_client.py` testing:
1. `test_connect_cleans_up_ctrl_pipe_when_audio_open_fails`: monkeypatch `_open_overlapped_pipe` so first call returns a fake `_OverlappedPipe(10, 11, 12)` and second raises `FileNotFoundError`; assert `CloseHandle` is called for `(10, 11, 12)` and `DualPipeClient._ctrl_pipe is None`.
2. `test_overlapped_write_all_maps_broken_pipe_to_eof`: monkeypatch `kernel32.WriteFile`/`GetOverlappedResult` to fail with `ERROR_BROKEN_PIPE (109)`; assert `_overlapped_write_all` raises `EOFError`.

- [ ] **Step 2: Run Python test to verify RED**

Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests\test_pipe_client.py -v`
Expected: FAIL (`_ctrl_pipe` leaked / `OSError` raised instead of `EOFError`).

- [ ] **Step 3: Fix `NamedPipeServer::PipeChannel` IOCP drain & generation guard in `named_pipe_server.hpp/.cpp`**

1. Add `std::uint64_t generation{0};` to `IoContext` and `std::uint64_t generation{1}; bool read_in_flight{false}; bool reconnect_pending{false};` to `PipeChannel`.
2. In `begin_connect` and `begin_read_*`, set `ch.read_in_flight = true; ch.read_ctx.generation = ch.generation;`. In `begin_write_locked`, set `ch.write_ctx.generation = ch.generation;`.
3. In `reconnect_pipe(PipeChannel& ch)`: if `ch.reconnect_pending` is already true, return. Otherwise set `ch.connected = false`, `ch.reconnect_pending = true`, increment `ch.generation`, call `CancelIoEx(ch.handle, nullptr)`, `DisconnectNamedPipe(ch.handle)`. Only call `begin_connect(ch)` immediately if `!ch.read_in_flight && !ch.write_ctx.in_flight`; otherwise `iocp_thread_proc` decrements the respective `in_flight` flag when each cancelled completion arrives and triggers `begin_connect(ch)` once both are `false`.
4. In `iocp_thread_proc`, ignore completions whose `ctx->generation != ch->generation` after clearing their `in_flight` flag (never let a stale cancelled write/read re-trigger `reconnect_pipe`).

- [ ] **Step 4: Fix `DualPipeClient` connect retry, cleanup, broken-pipe write `EOFError`, and shutdown ordering in `pipe_client.py`**

1. In `_open_overlapped_pipe(pipe_path: str, timeout_s: float = 5.0) -> _OverlappedPipe`: loop up to `deadline = time.monotonic() + timeout_s`; on `ERROR_PIPE_BUSY (231)` call `WaitNamedPipeW(pipe_path, 200)` and retry; on `ERROR_FILE_NOT_FOUND (2)` wait via `WaitNamedPipeW` or `threading.Event().wait(0.05)` only until `deadline` expires (bounded connect retry before worker loop starts).
2. In `DualPipeClient.connect(self, timeout_s: float = 5.0)`: if opening `_audio_pipe` raises, close `_ctrl_pipe` handles via `_close_pipe_handles(self._ctrl_pipe)` and set `self._ctrl_pipe = None` before re-raising.
3. In `_overlapped_write_all`: map `ERROR_BROKEN_PIPE (109)`, `ERROR_PIPE_NOT_CONNECTED (233)`, `ERROR_NO_DATA (232)` to `EOFError`.
4. In `DualPipeClient.close()`: first call `CancelIoEx` on open pipe handles while handles are still valid, call `pool.shutdown(wait=True, cancel_futures=True)` on all 4 single-worker pools so blocked `GetOverlappedResult` threads exit cleanly, and *then* close all `read_event`, `write_event`, and pipe `handle`s.

- [ ] **Step 5: Run tests to verify GREEN**

Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests\test_pipe_client.py -v`
Expected: PASS (2/2).
Also rebuild native targets (`cmake --build --preset win-release`) and verify `phase1_dual_pipe_roundtrip_test.exe` (note: live pipe test runs at Medium IL in Task 7 or earlier with permission).

---

### Task 2: Voice Utterance Framing (`speech_start` / `speech_end` / `text_query`) & Per-Turn Error Isolation

**Files:**
- Modify: `native/include/jarvis/ipc/protocol_types.hpp:24-45`
- Modify: `native/src/app_controller.cpp:74-105,358-450`
- Modify: `brain/jarvis_brain/ipc/protocol.py:17-38`
- Modify: `brain/jarvis_brain/main.py:124-332`
- Create: `brain/tests/test_utterance_framing.py`

**Interfaces:**
- Consumes: `VadWakeword::StateCallback`, `BargeInController::active_epoch()`.
- Produces:
  - Turn-scoped control messages: `speech_start` (`epoch_id`, `trigger`), `speech_end` (`epoch_id`, `reason`), `text_query` (`epoch_id`, `text`).
  - `JarvisBrainWorker.process_text_turn(self, epoch_id: int, text: str) -> None` and buffered `handle_audio_loop` / `_run_turn_safe`.

- [ ] **Step 1: Write failing tests in `brain/tests/test_utterance_framing.py`**

Test cases:
1. `test_audio_frames_buffered_until_speech_end`: send `speech_start(epoch=1)`, three 512-sample PCM frames on `audio_inbox`, then `speech_end(epoch=1)`. Assert `FakeStt.calls == 1` with `len(pcm) == 3 * 1024`, NOT 3 separate STT calls.
2. `test_text_query_skips_stt_and_isolates_llm_error`: send `text_query(epoch=2, text="hello")` with a failing LLM stream (`RuntimeError("ollama offline")`). Assert `FakeStt.calls == 0`, worker emits an error `transcript` to `ctrl_inbox`/`send_ctrl`, and worker processes a subsequent `text_query(epoch=3, text="what time is it")` cleanly without crashing `TaskGroup`.
3. `test_protocol_speech_start_end_text_query_are_turn_scoped`: assert `is_turn_scoped("speech_start")`, `is_turn_scoped("speech_end")`, `is_turn_scoped("text_query")`, and `encode_ctrl_message` enforces `epoch_id`.

- [ ] **Step 2: Run test to verify RED**

Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests\test_utterance_framing.py -v`
Expected: FAIL (`is_turn_scoped` false / STT called 3 times / `TaskGroup` crash).

- [ ] **Step 3: Update protocol constants in `protocol_types.hpp` and `protocol.py`**

Add `"speech_start"`, `"speech_end"`, and `"text_query"` to `TURN_SCOPED_TYPES` in `protocol.py` and `is_turn_scoped` in `protocol_types.hpp`.

- [ ] **Step 4: Emit `speech_start` / `speech_end` from `AppController` (`app_controller.cpp`)**

In `AppController` `vad_wakeword_` state callback (`app_controller.cpp:74-90`):
- Keep UI state updates (`assistant_state_changed`).
- When transitioning to `CaptureState::StreamingSpeech`: read `epoch = barge_in_.active_epoch()`, update `epoch_mirror_`, send `{"type":"speech_start","epoch_id":epoch,"trigger":trigger_id}` via `pipe_server_.send_control(...)`.
- When transitioning to `CaptureState::Idle`: read `epoch = barge_in_.active_epoch()`, send `{"type":"speech_end","epoch_id":epoch,"reason":trigger_id}` via `pipe_server_.send_control(...)`.

- [ ] **Step 5: Implement utterance buffering, `text_query`, and per-turn error isolation in `JarvisBrainWorker` (`main.py`)**

1. Add `self._utterance_buffers: dict[int, bytearray] = {}` and `kMaxUtteranceBytes = 16000 * 2 * 30` (30 s cap).
2. In `handle_audio_loop`: instead of spawning `process_speech_turn` per frame, discard `epoch_id < active_epoch`, bump `cancel_epoch` if `epoch_id > active_epoch`, and append PCM to `self._utterance_buffers.setdefault(epoch_id, bytearray())` up to `kMaxUtteranceBytes`.
3. In `handle_ctrl_loop`:
   - On `speech_start`: `cancel_epoch(epoch_id)` if `>`, clear/init `_utterance_buffers[epoch_id]`.
   - On `speech_end`: pop `_utterance_buffers.pop(epoch_id, None)`; if non-empty and `epoch_id >= active_epoch`, cancel any prior `_active_turn_task` and spawn `_run_turn_safe(self.process_speech_turn(epoch_id, bytes(buf)))`.
   - On `text_query`: if `epoch_id >= active_epoch`, `cancel_epoch(epoch_id)` if `>`, await prior task if any, and spawn `_run_turn_safe(self.process_text_turn(epoch_id, text))`.
   - On `cancel`: clear `_utterance_buffers` for epochs `< new_epoch` in addition to `cancel_epoch(new_epoch)`.
4. Refactor shared routing + memory + streaming TTS logic into `_handle_utterance(self, epoch_id: int, utterance: str, emit_user_transcript: bool) -> None` used by both `process_speech_turn` (runs STT first) and `process_text_turn` (skips STT).
5. In `_run_turn_safe(coro)`: catch `asyncio.CancelledError` (re-raise/return quietly on cancel) and catch `Exception` -> log warning and emit `{"type": "transcript", "epoch_id": epoch_id, "speaker": "Jarvis", "text": f"[Error] {exc}"}` so the worker stays alive.

- [ ] **Step 6: Run Python tests to verify GREEN**

Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests\test_utterance_framing.py brain\tests\test_fast_router.py -v`
Expected: PASS.

---

### Task 3: Audio Playback Sample-Rate Resampling & Larger SPSC Playback Ring (C++)

**Files:**
- Modify: `native/include/jarvis/app_controller.hpp:90`
- Modify: `native/include/jarvis/ipc/named_pipe_server.hpp`
- Modify: `native/src/ipc/named_pipe_server.cpp:58-93,365-377`
- Modify: `native/tests/phase1_spsc_alloc_test.cpp`

**Interfaces:**
- Consumes: `AudioFrameHeader::{sample_rate, channels, payload_bytes}`, `SpscRingBuffer<std::int16_t>::push_bulk`.
- Produces: `NamedPipeServer(..., std::uint32_t playback_sample_rate = 24000)` and `resample_pcm_linear_mono(...)` helper (public/free testable function in `named_pipe_server.hpp`).

- [ ] **Step 1: Write failing Catch2 test in `native/tests/phase1_spsc_alloc_test.cpp`**

Add `TEST_CASE("Linear PCM resampler converts 22050 Hz mono to 24000 Hz mono accurately")` checking:
- `1000 ms` (`22050` samples) of 440 Hz sine at `22050 Hz` resampled to `24000 Hz` produces `24000` samples (`+- 2` samples) without clipping and matches expected peak frequency / RMS.
- Stereo (`channels == 2`) downmixes cleanly to mono before resampling.

- [ ] **Step 2: Build and run `phase1_spsc_alloc_test` to verify RED**

Expected: Compile error (`resample_pcm_linear_mono` not defined).

- [ ] **Step 3: Implement zero-steady-state-allocation resampler & enlarge `playback_ring_` in `named_pipe_server.hpp/.cpp` and `app_controller.hpp`**

1. Declare `void resample_pcm_linear_mono(std::span<const std::int16_t> input, std::uint32_t src_rate, std::uint16_t channels, std::uint32_t dst_rate, std::vector<std::int16_t>& out_scratch);` (clears & writes into pre-reserved `out_scratch`).
2. Add `std::uint32_t playback_sample_rate_{24000}` and pre-reserved `std::vector<std::int16_t> resample_scratch_` (`reserve(65536)` in `NamedPipeServer` constructor).
3. In `NamedPipeServer::handle_audio_read`: if `pending_audio_header_.sample_rate == playback_sample_rate_ && pending_audio_header_.channels == 1`, push `samples` directly to `playback_ring_`; otherwise call `resample_pcm_linear_mono(..., resample_scratch_)` and push `resample_scratch_` to `playback_ring_`.
4. Increase `AppController::playback_ring_` capacity in `app_controller.hpp:90` from `32768` to `262144` (~10.9 s @ 24 kHz = 512 KB) to absorb multi-sentence TTS bursts without dropping samples.

- [ ] **Step 4: Build and run `phase1_spsc_alloc_test.exe` to verify GREEN**

Expected: PASS (0 producer/consumer allocs + resampler assertions pass).

---

### Task 4: Fix Tool, Volume, Everything IPC `LIST2`, Confirmation Epoch & End-to-End Vision Seams

**Files:**
- Create: `native/include/jarvis/audio/wasapi_volume.hpp`
- Create: `native/src/audio/wasapi_volume.cpp`
- Modify: `native/CMakeLists.txt` (add `src/audio/wasapi_volume.cpp`)
- Modify: `native/src/system/everything_ipc.cpp:41-71,112-159`
- Modify: `native/src/vision/dxgi_capture.cpp:63-179`
- Modify: `native/include/jarvis/security/policy_engine.hpp`
- Modify: `native/src/security/policy_engine.cpp`
- Modify: `native/src/app_controller.cpp:376-530`
- Modify: `brain/jarvis_brain/main.py:176-301`
- Modify: `native/tests/phase3_policy_fuzz_test.cpp`
- Modify: `brain/tests/test_vision_router.py`

**Interfaces:**
- Produces:
  - `WasapiVolume::execute(std::string_view action, int level_percent = -1) -> std::expected<std::string, std::string>` (or status struct `{bool ok; std::string detail;}`).
  - `EverythingIpc::parse_list2_payload(std::span<const std::uint8_t> data, std::uint32_t max_results) -> std::vector<EverythingResult>` (testable helper).
  - `PendingAction` in `PolicyEngine` stores `std::uint64_t epoch_id`.
  - `vision_request` (Python -> C++: `epoch_id`, `query`, `capture_image: bool`) and `vision_result` (C++ -> Python: `epoch_id`, `ok`, `ocr_text`, `image_path`, `width`, `height`, `error`).

- [ ] **Step 1: Write failing tests**

1. In `native/tests/phase3_policy_fuzz_test.cpp`: add Catch2 test for `EverythingIpc::parse_list2_payload` using a synthetic `EVERYTHING_IPC_LIST2` binary buffer (`28`-byte header + 2 `EVERYTHING_IPC_ITEM2` structs + UTF-16LE paths), and a test verifying `PendingAction` preserves `epoch_id` across `consume_confirmation`.
2. In `brain/tests/test_vision_router.py`: add tests verifying `JarvisBrainWorker` emits `vision_request` for screen queries (`"what's on my screen"`), processes incoming `vision_result` (`ocr_text` + temp image path) through `VisionRouter`, handles `find_files_result` and `tool_result` by emitting a Jarvis `transcript` + TTS response.

- [ ] **Step 2: Run failing tests to verify RED**

Run `phase3_policy_fuzz_test.exe` and `pytest brain\tests\test_vision_router.py -v`.

- [ ] **Step 3: Implement `WasapiVolume`, `EverythingIpc` `LIST2` parser, `DxgiCapture` adapter scan, and `PolicyEngine` epoch preservation**

1. `WasapiVolume` (`wasapi_volume.hpp/.cpp`): initialize COM (`COINIT_MULTITHREADED` / handle `RPC_E_CHANGED_MODE`), get default `eRender` / `eMultimedia` endpoint via `IMMDeviceEnumerator`, activate `IAudioEndpointVolume`, and support `mute`, `unmute`, `up` (+10% clamped), `down` (-10% clamped), `set` (`level_percent` 0–100).
2. `EverythingIpc` (`everything_ipc.cpp`): implement `parse_list2_payload` reading the 28-byte `LIST2` header (`numitems` at offset 20, `offset` at offset 24) and `EVERYTHING_IPC_ITEM2` `{DWORD flags; DWORD data_offset;}` array (with bounds checks on every offset and `wcsnlen`), and register `L"JarvisEverythingReplyClass"` idempotently (`RegisterClassExW` ignoring `ERROR_CLASS_ALREADY_EXISTS`).
3. `DxgiCapture` (`dxgi_capture.cpp`): enumerate `IDXGIFactory1::EnumAdapters1` -> `EnumOutputs` to pick the adapter/output owning the desktop rather than assuming adapter 0; reset `device_`/`context_`/`output1_` on any `DuplicateOutput` failure (`E_ACCESSDENIED`, `DXGI_ERROR_UNSUPPORTED`, etc.).
4. `AppController` (`app_controller.cpp`):
   - In `execute_action_request`: handle `ActionKind::VolumeMedia` via `WasapiVolume::execute(...)` (reading `req.argv` action + level); handle `ActionKind::FileMutation` safely (`delete`/`mkdir` via `std::filesystem` only inside non-protected paths, never `CreateProcessW("")`).
   - Preserve `epoch_id` on `PolicyEngine::PendingAction` so `handle_confirmation_decision` passes the original `epoch_id`.
   - On `vision_request`: run `DxgiCapture` + `WinrtOcr`; if `capture_image` is true and `frame.ok`, write a single-shot 32bpp BGRA BMP to `std::filesystem::temp_directory_path() / ("jarvis_vision_" + std::to_string(epoch_id) + ".bmp")` and include `image_path` in `vision_result` (zero Base64!).

- [ ] **Step 4: Wire Python `tool_request` args, `tool_result` / `find_files_result` / `tool_confirmation`, and Vision flow (`main.py`)**

1. In `_handle_utterance` (`main.py`):
   - For `volume_mute`/`volume_unmute`/`volume_up`/`volume_down`/`volume_set`: send `tool_request` with `kind="volume_media"`, `executable="wasapi_volume"`, `argv=[action]` or `["set", level]`.
   - For screen-vision queries (matching keywords `"on my screen"`, `"see my screen"`, `"look at my screen"`, `"this error on screen"`, `"what is on screen"`): emit `vision_request` (`epoch_id`, `query`, `capture_image=True`) and await/store pending vision turn keyed by `epoch_id`.
2. In `handle_ctrl_loop` (`main.py`):
   - Handle `vision_result`: correlate with pending vision query for `epoch_id`, run `VisionRouter.decide_route(...)`:
     - `winrt_ocr` -> answer using `ocr_text` via `router.stream_reply`.
     - `local_vlm` -> load `image_path` (always `unlink(missing_ok=True)` in `finally`), encode WebP via `encode_webp_max_1280`, call `vlm_swapper.infer_single_frame`.
     - `gemini_webp` -> load `image_path`, encode WebP, stream `vision_router.stream_gemini_webp`.
   - Handle `find_files_result`: format top matches (or "No matching files found") and emit Jarvis `transcript` + stream TTS.
   - Handle `tool_result` and `tool_confirmation`: emit concise Jarvis `transcript` status (e.g. "Waiting for confirmation..." or execution outcome) and speak short confirmation/error via TTS.

- [ ] **Step 5: Build C++ and run C++ + Python tests to verify GREEN**

Run `phase3_policy_fuzz_test.exe` and `brain\.venv\Scripts\python.exe -m pytest brain\tests\test_vision_router.py -v`.
Expected: PASS.

---

### Task 5: CWD-Independent Path Resolution, Startup Error Reporting, Cleanup & Benchmark Hygiene

**Files:**
- Create: `native/include/jarvis/system/app_paths.hpp`
- Create: `native/src/system/app_paths.cpp`
- Modify: `native/CMakeLists.txt` (add `src/system/app_paths.cpp`)
- Modify: `native/src/app_controller.cpp:167-220`
- Modify: `native/src/ui/main_window.cpp:37-52`
- Modify: `brain/jarvis_brain/main.py:334-360`
- Modify: `brain/tests/bench_memory_rrf.py:20-70`

**Interfaces:**
- Produces: `jarvis::system::resolve_project_root() -> std::filesystem::path` (checks CWD for `config/allowlist.json`, else walks up from `GetModuleFileNameW` directory up to 5 ancestors).

- [ ] **Step 1: Write failing test for `bench_memory_rrf.py` isolation (must not touch live `data/jarvis.db`)**

Verify `bench_10k_rrf_query` uses `tempfile.mkdtemp(prefix="jarvis_rrf_")` instead of `Path("data/jarvis.db")`.

- [ ] **Step 2: Implement `resolve_project_root()` in `app_paths.hpp/.cpp` and wire into `AppController` & `MainWindow`**

1. `AppController::initialize`: resolve `root = jarvis::system::resolve_project_root()`, load `root / "config" / ...`, set `worker_supervisor_` `python_executable = root / "brain/.venv/Scripts/python.exe"` (if exists, else fallback `python.exe`) and `working_directory = root / "brain"`, and pass `root / "data/user_profile.md"` to `MainWindow` (or resolve inside `MainWindow`).
2. Check return values of `pipe_server_.start()`, `worker_supervisor_.launch()`, `wasapi_render_.start()`, `wasapi_capture_.start()` and emit `assistant_state_changed` / `audit_event_logged` warnings on failure instead of `(void)`-casting them.
3. In `brain/jarvis_brain/main.py`: close `ollama`, `gemini`, `vlm_swapper` HTTP clients and SQLite connection in `run_worker`'s `finally` block.
4. In `brain/tests/bench_memory_rrf.py`: use `tempfile.mkdtemp` for `bench_10k_rrf_query` and clean it up in `finally`.

- [ ] **Step 3: Build & run `bench_memory_rrf.py` and `jarvis_core.exe --smoke-test` from `build\win-release\native`**

Expected: `bench_memory_rrf.py` passes (`p95 < 50 ms`, `reindex < 200 ms`) without touching `data/jarvis.db`, and `jarvis_core.exe --smoke-test` works from `build\win-release\native`.

---

### Task 6: UI Prompt Input Bar, PTT Button & Live Status Strip (`MainWindow`)

**Files:**
- Modify: `native/include/jarvis/ui/main_window.hpp`
- Modify: `native/src/ui/main_window.cpp`
- Modify: `native/include/jarvis/app_controller.hpp`
- Modify: `native/src/app_controller.cpp:262-300`
- Modify: `native/resources/themes/dark.qss` (if present — inspect first)

**Interfaces:**
- Produces:
  - `MainWindow` signals: `void text_submitted(const QString& text);`, `void ptt_triggered();`.
  - `MainWindow` slot: `void set_connection_status(const QString& status_text);`.
  - `AppController::submit_text_query(const QString& text)` and `AppController::trigger_ptt()`.

- [ ] **Step 1: Add prompt bar (`QLineEdit` + `Send` + `PTT (Ctrl+Space)` button + connection status label) to `MainWindow`**

Keep 100% pure `Qt6::Widgets` (`QT_NO_KEYWORDS`, `Q_SIGNALS`, `Q_SLOTS`, `Q_EMIT`). Pressing Enter or clicking `Send` with non-empty trimmed text emits `text_submitted(text)` and clears the input box. Clicking `PTT` emits `ptt_triggered()`.

- [ ] **Step 2: Connect `MainWindow` signals in `AppController::bind_ui`**

1. `text_submitted` -> `enqueue_task`: increment `barge_in_` / `active_epoch`, call `wasapi_render_.flush_and_reset()`, emit `transcript_received("You", text)`, send `{"type":"text_query","epoch_id":epoch,"text":utf8}` over `pipe_server_`.
2. `ptt_triggered` -> call `barge_in_.trigger_barge_in()`.
3. Pipe connect/disconnect or worker-ready events -> update `MainWindow::set_connection_status`.

- [ ] **Step 3: Build `jarvis_core.exe` and verify `jarvis_core.exe --smoke-test` & CMake banned-Qt check**

Expected: Clean MSVC `/W4` build (0 errors, 0 banned Qt targets), `--smoke-test` exits `0`.

---

### Task 7: Runtime Dependencies & Full Unsandboxed Verification Against All Hardware Gates

**Files:**
- Modify: `brain/pyproject.toml`

- [ ] **Step 1: Update `brain/pyproject.toml` dependencies accurately**

Move `numpy>=1.26` into `dependencies`, remove unused `pywin32`, and add optional `[project.optional-dependencies] voice = ["faster-whisper>=1.0", "piper-tts>=1.2", "Pillow>=10.0"]`.

- [ ] **Step 2: Install `faster-whisper` and `Pillow` into `brain\.venv` (requires user approval for `BypassSandbox: true`)**

Run: `brain\.venv\Scripts\python.exe -m pip install faster-whisper Pillow -q`

- [ ] **Step 3: Run full CTest + pytest + `bench_memory_rrf.py` outside the Low-IL sandbox (`BypassSandbox: true`)**

Run:
1. `ctest --preset win-release --output-on-failure` (all 6 native tests including `phase1_dual_pipe_roundtrip_test` and `phase5_dxgi_bench`)
2. `brain\.venv\Scripts\python.exe -m pytest brain\tests -v --tb=short` (all Python tests including `test_epoch_cancel_aborts_stale_stream`, `test_pipe_client`, `test_utterance_framing`)
3. `brain\.venv\Scripts\python.exe brain\tests\bench_memory_rrf.py`
4. Live integration smoke check launching `jarvis_core.exe` + `jarvis_brain` (non-smoke) and verifying pipe connection, RAM (`< 60 MB` C++ / `< 250 MB` Python), CPU (`< 1%` idle), and VRAM (`0 MB` UI) against `AGENTS.md` Section 1 gates.

---

## Self-Review Notes
- All 7 tasks end with concrete, runnable verification commands.
- Every symbol signature (`NamedPipeServer`, `DualPipeClient`, `VadWakeword`, `AppController`, `JarvisBrainWorker`, `EverythingIpc`, `DxgiCapture`, `MainWindow`) was verified against the live codebase before writing.
- No polling loops, WASAPI-thread allocations, `shell=True`, Base64 audio, or banned Qt modules are introduced.
