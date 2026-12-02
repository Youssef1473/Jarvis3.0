# Jarvis End-to-End Stabilization & Enhancement Design

**Date:** 2026-12-01  
**Status:** Proposed (awaiting user approval)

## 1. Intent & Why
Component-level benchmarks in Jarvis pass, but the full two-process assistant (`jarvis_core.exe` + `jarvis_brain`) does not work end-to-end as a usable Windows 11 desktop assistant. Voice capture streams raw 32 ms frames that trigger one STT+LLM+TTS pipeline per frame, Piper TTS plays at the wrong sample rate (`22050 Hz` pushed into `24000 Hz` WASAPI), IPC reconnection has Win32 `OVERLAPPED`/handle races, several tool/vision/volume contracts are inverted or stubbed, `faster-whisper`/`Pillow` are missing from `brain/.venv`, and `MainWindow` offers no text input or status visibility when mic/wake-word models are absent.

## 2. Goals, Non-Goals & Anti-Goals
- **Goals:**
  - Make voice PTT turns (`Ctrl+Space` + VAD hangover) and typed text turns work reliably end-to-end between C++ and Python.
  - Eliminate pipe reconnect/shutdown races and resample TTS audio cleanly to `WasapiRender` (`24000 Hz`) on the IOCP thread.
  - Complete the missing runtime wiring for volume control, `tool_result` / `find_files_result`, Everything `LIST2` parsing, and on-demand Vision (DXGI -> OCR/VLM/Gemini).
  - Isolate per-turn Python exceptions (missing STT/Ollama/Gemini key) so the worker never crashes its `TaskGroup`.
  - Resolve `config/`, `data/`, and `brain/.venv` independent of CWD and add a pure-Qt text prompt bar + PTT button + status strip to `MainWindow`.
  - Verify all Phase 1–5 tests and resource gates (`< 1%` idle C++ CPU, `< 60 MB` C++ RAM, `0 MB` UI VRAM, `< 20 ms` barge-in, `< 50 ms` RRF, `< 15 ms` DXGI).
- **Non-Goals (unless explicitly requested later):**
  - Implementing real Kokoro-82M neural inference (Piper ONNX already works and passes `< 1500 ms` TTFA).
  - Adding QtQuick/WebEngine or heavyweight Python agent frameworks (strictly prohibited by `AGENTS.md`).
  - Rewriting `AntigravityBridge` into an external agent daemon.
- **Anti-Goals:**
  - Introducing polling loops (`Sleep`/`time.sleep`), heap allocations on WASAPI audio threads, or `shell=True` subprocess execution.
  - Leaving tests that mutate or delete live `data/jarvis.db`.

## 3. Approaches Considered

### Approach A: Minimal Patch (Fix Only IPC Framing & Sample Rate)
- Patch `speech_start`/`speech_end` framing and `22050 -> 24000` resampling, install `faster-whisper`, and leave UI/tools/vision/volume/Everything IPC as-is.
- *Trade-off:* Voice chat works if Ollama is running, but volume commands still fail, vision remains inverted, UI has no text fallback or status, and launching from `build\` fails. Rejected because the assistant remains half-broken.

### Approach B: Phased Full-Seam Stabilization (Recommended)
- Fix the dual-pipe lifecycle, add `speech_start`/`speech_end`/`text_query` turn framing + per-turn error isolation, resample audio on the C++ IOCP thread, complete volume/Everything/tool/vision seams, fix CWD resolution, add text prompt + PTT + status to `MainWindow`, install missing Python runtime deps, and verify all tests outside the Low-IL sandbox.
- *Trade-off:* Touches 7 vertical slices across C++ and Python, taking multiple focused tasks, but delivers a genuinely usable, testable assistant while staying strictly within `AGENTS.md` resource and architecture rules.

### Approach C: Full Native ONNX Runtime + Model Bundle Acquisition First
- Integrate `onnxruntime` C++ SDK via vcpkg/CMake, download `silero_vad.onnx` and `hey_jarvis.onnx` immediately, and rewrite `VadWakeword` before fixing the rest of the pipeline.
- *Trade-off:* Heavy build/network dependency upfront while voice framing, TTS sample rate, and IPC are still broken. Better deferred as an optional follow-on once the core PTT + text + IPC pipeline is verified green.

**Selected Approach:** **Approach B** (Phased Full-Seam Stabilization), keeping ONNX wake-word model download/SDK linking as a clean optional Task 7 follow-up.

## 4. Architecture Summary
- **Turn Lifecycle:** `VadWakeword` state transitions (`Idle <-> StreamingSpeech`) and UI `text_submitted` emit turn-scoped control events (`speech_start`, `speech_end`, `text_query`) carrying `epoch_id`. `JarvisBrainWorker` buffers PCM per `epoch_id` (capped at 30 s) and runs one `process_speech_turn` on `speech_end` (or `process_text_turn` on `text_query`) inside a per-turn error boundary.
- **Audio Resampling:** `NamedPipeServer::handle_audio_read` converts incoming `AudioFrameHeader.sample_rate` (e.g. `22050 Hz` Piper) to `24000 Hz` mono into a pre-reserved scratch buffer on the IOCP thread, keeping WASAPI render threads lock-free and allocation-free.
- **Pipe Lifecycle:** `NamedPipeServer::PipeChannel` tracks `connection_gen` and `read_in_flight`/`write_in_flight` flags so `begin_connect` never reuses an `OVERLAPPED` before cancelled completions drain. `DualPipeClient` uses `WaitNamedPipeW` backoff, cleans up partial opens, maps broken-pipe writes to `EOFError`, and drains executor pools before closing Win32 handles.
- **Tools & Vision:** `volume_media` routes through a lightweight COM `IAudioEndpointVolume` helper. `EverythingIpc` parses `EVERYTHING_IPC_LIST2` headers/items accurately. Python initiates `vision_request` on visual queries; C++ captures single-shot DXGI + WinRT OCR (+ optional temp BMP path deleted after Python encodes WebP), and `DxgiCapture` enumerates `IDXGIFactory1` adapters for Optimus compatibility.
- **UI & Paths:** A shared `resolve_project_root()` helper anchors `config/`, `data/`, and `brain/.venv` regardless of CWD. `MainWindow` gains a pure-Qt bottom bar (`QLineEdit`, Send, PTT button, live status strip).
