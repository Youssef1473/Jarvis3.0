# Graph Report - Jarvis  (2026-12-02)

## Corpus Check
- 123 files · ~54,967 words
- Verdict: corpus is large enough that graph structure adds value.
- Unclassified: 16 file(s) not represented in the graph (top: .patch 4, .db 2, .db-shm 2)

## Summary
- 1883 nodes · 3429 edges · 124 communities (93 shown, 31 thin omitted)
- Extraction: 94% EXTRACTED · 6% INFERRED · 0% AMBIGUOUS · INFERRED: 202 edges (avg confidence: 0.86)
- Token cost: 0 input · 0 output

## Community Hubs (Navigation)
- AppController Core Orchestration
- SQLite Brain Storage & Loops
- IPC Audio Protocol Framing
- Win32 Job Sandbox
- Async DualPipe Client
- Memory Consolidation Pipeline
- E2E Stabilization & Reports
- JarvisBrainWorker Turn Lifecycle
- Gemini Cloud Router Client
- Native Concurrency Primitives
- Ollama Local LLM Client
- Named Pipe Channel Callbacks
- Privacy Window Blocklist Filter
- Audio Capture & Barge-In
- GpuGuard State & Timers
- VAD & Wake-Word Detection
- Qt6 MainWindow Companion UI
- Overlapped IOCP Write Queue
- 3-Tier Policy Engine
- Named Pipe Read Pipeline
- cstddef
- cstdlib
- BargeInController
- catch_test_macros
- WasapiCapture
- ProcessEventCallback
- IoDirection
- ConfirmationCard
- charconv
- iomanip
- span
- Q_OBJECT
- main.cpp
- cstdint
- GeminiBackend
- BSTR
- VramSampleCallback
- Q_OBJECT
- audit_log_tab.hpp
- phase3_policy_fuzz_test.cpp
- memory
- wasapi_render.cpp
- audioclient
- client
- cwctype
- AudioArrivedCallback
- ActionRequest
- WakeWordConfig
- vad_wakeword.cpp
- EverythingIpc
- BmpFileHeader
- ComPtr
- on_barge_in_
- CapturedFrame
- BmpInfoHeader
- Item2
- Circuit Breaker Lesson
- EpochSessionWorker
- dxgi1_4
- Impl
- _FakeTransport
- cstdio
- HINSTANCE
- gpu_guard.cpp
- DxgiCapture
- protocol_types.hpp
- DWORD
- Audio Pipe (\\.\pipe\jarvis_audio)
- fixture
- fixture
- HDESK
- ActionTier
- on_speech_frame_
- VolumeResult
- on_event_
- AudioFrameHeader
- EverythingIpcItem2
- EverythingIpcList2Header
- Banned Architectural Patterns
- Control Pipe (\\.\pipe\jarvis_ctrl)
- Routes on-demand screen queries acro...
- Task 3: Audio Resampling & SPSC Play...
- GpuGuard::on_vram_sample()
- ActionKind
- EverythingResult
- StartupAuditEntry
- ControlEmitCallback
- GpuGuardState
- on_sample_
- HRESULT
- HRESULT
- HWND
- Hybrid SQLite WAL Memory
- _bmp_file_to_webp()
- AntigravityBridge
- _TrieNode
- KokoroCpuTts
- Jarvis E2E Stabilization Implementat...
- CliRule
- AppController::enqueue_task()
- wchar_t
- wchar_t
- app_paths.cpp
- Agents Repo Map and Lessons Artifacts
- TranscriptionResult
- CaptureState
- on_drain_vram_
- string_view
- SpeechFrameCallback
- VadWakeword::evaluate_vad()
- AuditCallback
- vcpkg.json
- PipeTransport
- WasapiRender::WasapiRender()
- MANIFEST.json
- GpuGuard::timer_thread_proc()
- on_emit_control_
- jarvis-brain

## God Nodes (most connected - your core abstractions)
1. `AppController` - 106 edges
2. `NamedPipeServer` - 76 edges
3. `JarvisBrainWorker` - 62 edges
4. `GpuGuard` - 56 edges
5. `VadWakeword` - 53 edges
6. `WasapiRender` - 49 edges
7. `PolicyEngine` - 49 edges
8. `ProcessWatcher` - 39 edges
9. `MainWindow` - 37 edges
10. `BargeInController` - 36 edges

## Surprising Connections (you probably didn't know these)
- `IOCP-Thread Audio Resampling` --conceptually_related_to--> `Audio Pipe (\\.\pipe\jarvis_audio)`  [EXTRACTED]
  docs/superpowers/specs/2026-12-01-jarvis-e2e-stabilization-design.md → AGENTS.md
- `Root CMake Project (jarvis)` --references--> `jarvis_core_lib (Static Library)`  [EXTRACTED]
  CMakeLists.txt → native/CMakeLists.txt
- `Jarvis E2E Stabilization Design Spec` --references--> `Jarvis Desktop Assistant`  [EXTRACTED]
  docs/superpowers/specs/2026-12-01-jarvis-e2e-stabilization-design.md → AGENTS.md
- `Optimized Antigravity Harness Integration Spec` --references--> `Jarvis Desktop Assistant`  [EXTRACTED]
  docs/superpowers/specs/2026-12-02-optimized-antigravity-harness-design.md → AGENTS.md
- `jarvis_core (WIN32 Executable)` --implements--> `Process A (jarvis_core.exe)`  [EXTRACTED]
  native/CMakeLists.txt → AGENTS.md

## Import Cycles
- None detected.

## Communities (124 total, 31 thin omitted)

### Community 0 - "AppController Core Orchestration"
Cohesion: 0.03
Nodes (37): AppController, barge_in_, capture_ring_, current_connection_status_, dxgi_capture_, epoch_mirror_, everything_ipc_, gpu_guard_ (+29 more)

### Community 1 - "SQLite Brain Storage & Loops"
Cohesion: 0.08
Nodes (33): open_jarvis_db(), FastCommandTrie, HybridRouter, _FailingOllama, _FakeTts, _StubGemini, test_audio_frame_before_speech_start_is_preserved(), _scenario() (+25 more)

### Community 2 - "IPC Audio Protocol Framing"
Cohesion: 0.10
Nodes (14): AudioFrameHeader, encode_audio_frame(), encode_ctrl_message(), is_system_scoped(), is_turn_scoped(), generate_test_tone_pcm(), FastCommand, RouteDecision (+6 more)

### Community 3 - "Win32 Job Sandbox"
Cohesion: 0.05
Nodes (32): JobSandbox, job_handle_, CloseOutcome, ClosedCleanly, EscalateTier2Confirm, NeedsForceKillConfirmation, ProcessNotFound, LaunchResult (+24 more)

### Community 4 - "Async DualPipe Client"
Cohesion: 0.08
Nodes (21): _close_overlapped_pipe_handles(), DualPipeClient, _open_overlapped_pipe(), _OVERLAPPED, _overlapped_read_exact(), _overlapped_write_all(), _OverlappedPipe, decode_ctrl_payload() (+13 more)

### Community 5 - "Memory Consolidation Pipeline"
Cohesion: 0.07
Nodes (17): MemoryConsolidator, _chunk_text(), _compute_file_sha256(), CpuEmbedder, FolderIndexer, IndexStats, _iter_files_fast(), HybridSearcher (+9 more)

### Community 6 - "E2E Stabilization & Reports"
Cohesion: 0.05
Nodes (30): Final Review Fix Wave Report, Task 7 Verification and DXGI VSync Jitter Finding, Jarvis E2E Stabilization SDD Ledger, Pre-Flight Conflict and Self-Consistency Scan, Task 1 Brief: Dual-Pipe Lifecycle and Overlapped I/O Races, Task 1 Report: Dual-Pipe Lifecycle and Overlapped I/O Races, NamedPipeServer::issue_read and Single write_mu Critical Section, Task 1 Python Verification and CMake Access Restriction (+22 more)

### Community 7 - "JarvisBrainWorker Turn Lifecycle"
Cohesion: 0.08
Nodes (4): _is_screen_vision_query(), JarvisBrainWorker, test_worker_aclose_closes_owned_db_and_http_clients(), _scenario()

### Community 8 - "Gemini Cloud Router Client"
Cohesion: 0.07
Nodes (14): GeminiClient, WhisperCpuStt, PiperCpuTts, stream_tts_chunks(), iter_sentence_chunks(), SentenceChunker, _piper_fallback_microbench_impl(), _real_piper_ttfa_impl() (+6 more)

### Community 9 - "Native Concurrency Primitives"
Cohesion: 0.06
Nodes (21): WorkerLaunchConfig, initial_backoff_ms, max_backoff_ms, module_name, python_executable, working_directory, WorkerSupervisor, config_ (+13 more)

### Community 10 - "Ollama Local LLM Client"
Cohesion: 0.07
Nodes (10): OllamaClient, UnloadableClient, VlmSwapper, test_gpu_guard_blocks_ollama_and_vlm_directly(), test_ollama_stream_chat_sends_repeat_penalty_and_history(), _run(), test_ollama_warmup_auto_pulls_missing_model(), _run() (+2 more)

### Community 11 - "Named Pipe Channel Callbacks"
Cohesion: 0.07
Nodes (12): NamedPipeServer, audio_ch_, ctrl_ch_, io_thread_, iocp_, playback_sample_rate_, resample_scratch_, running_ (+4 more)

### Community 12 - "Privacy Window Blocklist Filter"
Cohesion: 0.10
Nodes (14): PrivacyCheckResult, allowed, executable, reason, window_title, PrivacyFilter, blocked_executables_, blocked_title_keywords_ (+6 more)

### Community 13 - "Audio Capture & Barge-In"
Cohesion: 0.07
Nodes (12): WasapiRender, audio_event_, flush_requested_, kChannels, kDefaultSampleRate, ready_event_, running_, sample_rate_ (+4 more)

### Community 14 - "GpuGuard State & Timers"
Cohesion: 0.07
Nodes (10): GpuGuard, active_pids_, cooldown_duration_, cooldown_started_at_, cooldown_timer_, kDefaultCooldown, mu_, stop_event_ (+2 more)

### Community 15 - "VAD & Wake-Word Detection"
Cohesion: 0.07
Nodes (8): VadWakeword, config_, data_event_, kVadFrameSamples, ort_state_, running_, stop_event_, thread_

### Community 16 - "Qt6 MainWindow Companion UI"
Cohesion: 0.08
Nodes (10): MainWindow, force_quit_, prompt_input_, ptt_btn_, public, send_btn_, status_label_, tabs_ (+2 more)

### Community 17 - "Overlapped IOCP Write Queue"
Cohesion: 0.08
Nodes (20): NamedPipeServer::PipeChannel, connected, generation, handle, kind, pending_audio_header, read_ctx, read_in_flight (+12 more)

### Community 18 - "3-Tier Policy Engine"
Cohesion: 0.11
Nodes (9): PolicyEngine, core_protected_prefixes_, mutation_protected_prefixes_, on_confirm_card_, pending_actions_, pending_mu_, tier1_apps_, tier2_cli_ (+1 more)

### Community 19 - "Named Pipe Read Pipeline"
Cohesion: 0.15
Nodes (14): on_audio_arrived_, on_ctrl_message_, NamedPipeServer::begin_connect(), NamedPipeServer::begin_read_header(), NamedPipeServer::begin_read_payload(), NamedPipeServer::create_pipe_instance(), NamedPipeServer::handle_audio_read(), NamedPipeServer::handle_ctrl_read() (+6 more)

### Community 20 - "cstddef"
Cohesion: 0.12
Nodes (7): "Phase 1A: Live WASAPI PTT barge-in cutoff latency p99 < 20 ms and clean resume", AudioFrame160, samples, "Linear PCM resampler converts 22050 Hz mono and 48000 Hz stereo to 24000 Hz mono accurately", operator delete(), operator new(), "Phase 1A: SPSC ring buffer performs 0 heap allocations across 100,000 audio frames"

### Community 21 - "cstdlib"
Cohesion: 0.11
Nodes (8): OllamaSupervisor, job_handle_, process_handle_, close_handle_if_valid(), OllamaSupervisor::is_server_listening(), OllamaSupervisor::resolve_ollama_path(), OllamaSupervisor::shutdown(), OllamaSupervisor::start()

### Community 22 - "BargeInController"
Cohesion: 0.10
Nodes (8): BargeInController, kHotkeyId, listening_, ready_event_, thread_, thread_id_, BargeInController::hotkey_thread_proc(), BargeInController::start()

### Community 23 - "catch_test_macros"
Cohesion: 0.11
Nodes (9): "Pass 1: Live C++ <-> Python dual-pipe concurrent control + audio round-trip", find_config_file(), "Phase 2: GPU Guard transitions, alt-tab latch, and 10s cooldown hysteresis", "Phase 2: Live Win32 waitable timer automatically clears Cooldown -> LocalReady", find_child_pids(), find_repo_file(), "Phase 5: PrivacyFilter blocks blacklisted executables and window titles", "Phase 5: Single-shot DXGI capture completes under 15 ms and releases handles" (+1 more)

### Community 24 - "WasapiCapture"
Cohesion: 0.09
Nodes (8): WasapiCapture, audio_event_, data_ready_event_, kChannels, kSampleRate, running_, stop_event_, thread_

### Community 25 - "ProcessEventCallback"
Cohesion: 0.10
Nodes (6): ProcessWatcher, running_, stop_event_, thread_, watchlist_, ProcessWatcher::start()

### Community 26 - "IoDirection"
Cohesion: 0.10
Nodes (19): IoDirection, Read, Write, PipeKind, Audio, Ctrl, NamedPipeServer::enqueue_write(), NamedPipeServer::IoContext (+11 more)

### Community 27 - "ConfirmationCard"
Cohesion: 0.10
Nodes (10): ConfirmationCard, approve_btn_, command_label_, current_action_id_, header_label_, public, reject_btn_, ConfirmationCard::clear_request() (+2 more)

### Community 28 - "charconv"
Cohesion: 0.13
Nodes (10): AppController::AppController(), AppController::arm_vision_idle_timer(), AppController::cancel_vision_idle_timer(), AppController::handle_confirmation_decision(), AppController::handle_ctrl_json(), AppController::trigger_ptt(), AppController::worker_loop(), parse_action_kind() (+2 more)

### Community 29 - "iomanip"
Cohesion: 0.16
Nodes (10): PolicyEngine::basename_lower(), PolicyEngine::canonicalize_path_lower(), PolicyEngine::consume_confirmation(), PolicyEngine::generate_uuid_v4(), PolicyEngine::has_path_traversal(), PolicyEngine::has_shell_metacharacters(), PolicyEngine::is_protected_path(), PolicyEngine::join_argv() (+2 more)

### Community 30 - "span"
Cohesion: 0.13
Nodes (5): SpscRingBuffer, buffer_, head_, mask_, tail_

### Community 31 - "Q_OBJECT"
Cohesion: 0.10
Nodes (8): MemoryEditorTab, folders_list_, profile_editor_, public, save_btn_, MemoryEditorTab::MemoryEditorTab(), MemoryEditorTab::set_indexed_folders(), MemoryEditorTab::set_profile_text()

### Community 32 - "main.cpp"
Cohesion: 0.11
Nodes (6): main(), MainWindow::closeEvent(), MainWindow::MainWindow(), MainWindow::set_connection_status(), MainWindow::setup_tray_icon(), MainWindow::submit_current_prompt()

### Community 34 - "GeminiBackend"
Cohesion: 0.13
Nodes (6): GeminiBackend, GuardAwareBackend, OllamaBackend, _StubGemini, _StubOllama, test_hybrid_router_gpu_guard_decisions()

### Community 35 - "BSTR"
Cohesion: 0.13
Nodes (4): ProcessEventSink, is_start_, ref_count_, STDMETHODCALLTYPE

### Community 36 - "VramSampleCallback"
Cohesion: 0.11
Nodes (7): VramMonitor, kDefaultIntervalMs, kDefaultThresholdMb, running_, stop_event_, thread_, timer_

### Community 37 - "Q_OBJECT"
Cohesion: 0.13
Nodes (9): TranscriptPanel, gpu_badge_, public, state_badge_, transcript_view_, TranscriptPanel::append_message(), TranscriptPanel::set_assistant_state(), TranscriptPanel::set_gpu_guard_mode() (+1 more)

### Community 38 - "audit_log_tab.hpp"
Cohesion: 0.14
Nodes (7): AuditLogTab, filter_input_, public, table_, AuditLogTab::add_entry(), AuditLogTab::apply_filter(), AuditLogTab::AuditLogTab()

### Community 39 - "phase3_policy_fuzz_test.cpp"
Cohesion: 0.12
Nodes (10): "EverythingIpc parses synthetic EVERYTHING_IPC_LIST2 binary payload", find_config_file(), find_dirty_window_helper(), "Phase 3: PolicyEngine rejects 100% of shell metacharacters, path traversal, and unlisted binaries", "Phase 3: Windowed process rejecting WM_CLOSE waits 2.5s and escalates without TerminateProcess", "PolicyEngine preserves epoch_id across Tier-2 confirmation", probe_visible_window(), WindowProbe (+2 more)

### Community 40 - "memory"
Cohesion: 0.13
Nodes (8): OcrResult, error, ok, text, WinrtOcr::Impl, initialized, WinrtOcr::initialize(), WinrtOcr::recognize_bgra()

### Community 41 - "wasapi_render.cpp"
Cohesion: 0.14
Nodes (11): close_event(), WasapiRender::flush_and_reset(), WasapiRender::flush_count(), WasapiRender::has_audio_device(), WasapiRender::is_running(), WasapiRender::is_stream_paused(), WasapiRender::notify_audio_ready(), WasapiRender::render_thread_proc() (+3 more)

### Community 42 - "audioclient"
Cohesion: 0.17
Nodes (8): close_event(), WasapiCapture::capture_thread_proc(), WasapiCapture::dropped_samples(), WasapiCapture::is_running(), WasapiCapture::set_data_ready_event(), WasapiCapture::start(), WasapiCapture::stop(), WasapiCapture::WasapiCapture()

### Community 43 - "client"
Cohesion: 0.15
Nodes (3): format_hr(), ScopedComInit, hr

### Community 44 - "cwctype"
Cohesion: 0.15
Nodes (7): ProcessWatcher::is_running(), ProcessWatcher::is_watchlisted(), ProcessWatcher::load_watchlist(), ProcessWatcher::ProcessWatcher(), ProcessWatcher::stop(), ProcessWatcher::watchlist_size(), ProcessWatcher::wmi_thread_proc()

### Community 45 - "AudioArrivedCallback"
Cohesion: 0.20
Nodes (5): NamedPipeServer::dropped_stale_audio(), NamedPipeServer::dropped_stale_ctrl(), NamedPipeServer::NamedPipeServer(), NamedPipeServer::send_audio(), resample_pcm_linear_mono()

### Community 46 - "ActionRequest"
Cohesion: 0.15
Nodes (12): ActionRequest, argv, epoch_id, executable, kind, target_path, PolicyDecision, action_id (+4 more)

### Community 48 - "WakeWordConfig"
Cohesion: 0.17
Nodes (10): WakeWordConfig, vad_model_path, vad_threshold, wake_words, WakeWordSpec, enabled, id, model_path (+2 more)

### Community 49 - "vad_wakeword.cpp"
Cohesion: 0.17
Nodes (8): VadWakeword::load_config(), VadWakeword::notify_audio_ready(), VadWakeword::OnnxRuntimeState, initialized, VadWakeword::start(), VadWakeword::stop(), VadWakeword::vad_invocations(), VadWakeword::wakeword_invocations()

### Community 50 - "EverythingIpc"
Cohesion: 0.19
Nodes (5): EverythingIpc, kDefaultMaxResults, EverythingIpc::find_files(), EverythingIpc::find_files_async(), EverythingIpc::is_available()

### Community 51 - "BmpFileHeader"
Cohesion: 0.15
Nodes (8): BmpFileHeader, off_bits, reserved1, reserved2, size, type, make_worker_launch_config(), write_bgra_bmp()

### Community 52 - "ComPtr"
Cohesion: 0.17
Nodes (6): DxgiCapture::Impl, context, device, init_error, mu, output1

### Community 53 - "on_barge_in_"
Cohesion: 0.20
Nodes (7): on_barge_in_, BargeInController::active_epoch(), BargeInController::advance_epoch(), BargeInController::BargeInController(), BargeInController::is_listening(), BargeInController::stop(), BargeInController::trigger_barge_in()

### Community 54 - "CapturedFrame"
Cohesion: 0.17
Nodes (8): CapturedFrame, bgra_pixels, blocked_by_privacy, error, height, ok, stride_bytes, width

### Community 55 - "BmpInfoHeader"
Cohesion: 0.17
Nodes (11): BmpInfoHeader, bit_count, clr_important, clr_used, compression, height, planes, size_image (+3 more)

### Community 56 - "Item2"
Cohesion: 0.17
Nodes (11): Item2, data_offset, flags, List2Header, numfiles, numfolders, numitems, offset (+3 more)

### Community 57 - "Circuit Breaker Lesson"
Cohesion: 0.20
Nodes (9): Project Lessons Log, Repository Architecture Map, Optimized Antigravity Harness Implementation Plan, Task 1: Deterministic Venv Resolution in run_phase_gates.ps1, Task 2: Bootstrap repo-map.md & lessons.md, Task 3: Generate graphify-out Knowledge Graph, Task 4: Rebuild win-release & Run Full Gate, Active Harness Tooling Integration (+1 more)

### Community 58 - "EpochSessionWorker"
Cohesion: 0.27
Nodes (3): EpochSessionWorker, InMemoryTransport, test_epoch_cancel_aborts_stale_stream()

### Community 59 - "dxgi1_4"
Cohesion: 0.25
Nodes (6): close_handle_if_valid(), VramMonitor::last_sampled_mb(), VramMonitor::sample_used_mb(), VramMonitor::stop(), VramMonitor::threshold_mb(), VramMonitor::VramMonitor()

### Community 60 - "Impl"
Cohesion: 0.18
Nodes (3): WinrtOcr, impl_, AppController::initialize()

### Community 61 - "_FakeTransport"
Cohesion: 0.20
Nodes (3): _FakeTransport, test_worker_aclose_closes_resources_when_caller_task_is_cancelled(), _scenario()

### Community 62 - "cstdio"
Cohesion: 0.24
Nodes (3): DxgiCapture::capture_frame(), DxgiCapture::has_device(), DxgiCapture::release_device()

### Community 64 - "gpu_guard.cpp"
Cohesion: 0.24
Nodes (6): GpuGuard::active_watchlist_count(), GpuGuard::cancel_cooldown_timer_locked(), GpuGuard::evaluate_cooldown(), GpuGuard::is_zero_vram_active(), GpuGuard::maybe_enter_cooldown_locked(), GpuGuard::on_window_focus_changed()

### Community 65 - "DxgiCapture"
Cohesion: 0.20
Nodes (3): DxgiCapture, impl_, AppController::vision_timer_thread_proc()

### Community 67 - "protocol_types.hpp"
Cohesion: 0.25
Nodes (7): ControlMessageType, Cancel, GpuStateUpdate, Ping, ToolConfirmation, is_system_scoped_message(), is_turn_scoped_message()

### Community 68 - "DWORD"
Cohesion: 0.22
Nodes (8): EverythingIpcQuery2Header, max_results, offset, reply_copydata_message, reply_hwnd, request_flags, search_flags, sort_type

### Community 69 - "Audio Pipe (\\.\pipe\jarvis_audio)"
Cohesion: 0.32
Nodes (8): Audio Pipe (\\.\pipe\jarvis_audio), Audio & Barge-In Subsystem Contract, GPU Guard State Machine, Process B (jarvis_brain), Process A (jarvis_core.exe), 3-Tier OS Security Sandbox, Sentence-Chunked Streaming Voice, jarvis_core (WIN32 Executable)

### Community 70 - "fixture"
Cohesion: 0.39
Nodes (6): run_sandboxed_async(), _close_self_pipe(), _loop_self_reading(), _make_self_pipe(), _runner(), _write_to_self()

### Community 71 - "fixture"
Cohesion: 0.39
Nodes (6): run_sandboxed_async(), _close_self_pipe(), _loop_self_reading(), _make_self_pipe(), _runner(), _write_to_self()

### Community 72 - "HDESK"
Cohesion: 0.25
Nodes (4): ScopedInputDesktop, input_, prev_, switched_

### Community 73 - "ActionTier"
Cohesion: 0.25
Nodes (6): ActionTier, Tier1Auto, Tier2Confirm, Tier3Deny, AppController::submit_text_query(), tier_label()

### Community 74 - "on_speech_frame_"
Cohesion: 0.25
Nodes (5): on_speech_frame_, on_state_change_, VadWakeword::on_ptt_pressed(), VadWakeword::reset_to_idle(), VadWakeword::worker_thread_proc()

### Community 75 - "VolumeResult"
Cohesion: 0.25
Nodes (5): VolumeResult, detail, ok, WasapiVolume, WasapiVolume::execute()

### Community 76 - "on_event_"
Cohesion: 0.36
Nodes (4): on_event_, ProcessWatcher::notify_process_exited(), ProcessWatcher::notify_process_started(), ProcessWatcher::to_lower_ascii()

### Community 77 - "AudioFrameHeader"
Cohesion: 0.25
Nodes (5): AudioFrameHeader, channels, epoch_id, payload_bytes, sample_rate

### Community 78 - "EverythingIpcItem2"
Cohesion: 0.25
Nodes (7): EverythingIpcItem2, data_offset, flags, IpcReplyContext, max_results, received, results

### Community 79 - "EverythingIpcList2Header"
Cohesion: 0.25
Nodes (8): EverythingIpcList2Header, numfiles, numfolders, numitems, offset, totfiles, totfolders, totitems

### Community 80 - "Banned Architectural Patterns"
Cohesion: 0.29
Nodes (5): Jarvis Desktop Assistant, _jarvis_collect_all_targets, Root CMake Project (jarvis), _jarvis_verify_no_banned_qt_modules, Task 7: Runtime Deps & Unsandboxed Hardware Gate Verification

### Community 81 - "Control Pipe (\\.\pipe\jarvis_ctrl)"
Cohesion: 0.29
Nodes (6): Control Pipe (\\.\pipe\jarvis_ctrl), Task 1: Dual-Pipe Lifecycle & Overlapped Races, Task 2: Voice Utterance Framing & Error Isolation, Generation-Guarded Pipe Lifecycle, Turn-Scoped Utterance Lifecycle, phase1_dual_pipe_roundtrip_test

### Community 82 - "Routes on-demand screen queries acro..."
Cohesion: 0.33
Nodes (3): VisionRouteDecision, VisionRouter, test_vision_router_decisions()

### Community 83 - "Task 3: Audio Resampling & SPSC Play..."
Cohesion: 0.29
Nodes (7): Task 3: Audio Resampling & SPSC Playback Ring, IOCP-Thread Audio Resampling, jarvis_core_lib (Static Library), phase1_barge_in_bench, phase1_spsc_alloc_test, phase2_gpu_guard_test, phase5_dxgi_bench

### Community 84 - "GpuGuard::on_vram_sample()"
Cohesion: 0.33
Nodes (3): GpuGuard::on_vram_sample(), GpuGuard::on_watchlist_process_exited(), GpuGuard::on_watchlist_process_started()

### Community 85 - "ActionKind"
Cohesion: 0.29
Nodes (7): ActionKind, CloseApp, FileMutation, LaunchGuiApp, ReadOnlyQuery, RunCliTool, VolumeMedia

### Community 86 - "EverythingResult"
Cohesion: 0.29
Nodes (4): EverythingResult, full_path, is_folder, EverythingIpc::parse_list2_payload()

### Community 87 - "StartupAuditEntry"
Cohesion: 0.33
Nodes (6): StartupAuditEntry, argv, exe, outcome, tier, ts

### Community 89 - "GpuGuardState"
Cohesion: 0.33
Nodes (6): GpuGuardState, Cooldown, DrainingVram, LocalReady, ZeroVramStandby, GpuGuard::state()

### Community 90 - "on_sample_"
Cohesion: 0.33
Nodes (3): on_sample_, VramMonitor::sampler_thread_proc(), VramMonitor::start()

### Community 94 - "Hybrid SQLite WAL Memory"
Cohesion: 0.40
Nodes (5): Hybrid SQLite WAL Memory, Task 4: Volume, Everything LIST2, Confirmation & Vision Seams, Volume, Everything LIST2 & Vision Wiring, dirty_window_helper, phase3_policy_fuzz_test

### Community 99 - "Jarvis E2E Stabilization Implementat..."
Cohesion: 0.40
Nodes (4): Jarvis E2E Stabilization Implementation Plan, Task 5: CWD-Independent Path Resolution & Cleanup, Task 6: MainWindow Prompt Bar, PTT & Status Strip, Jarvis E2E Stabilization Design Spec

### Community 100 - "CliRule"
Cohesion: 0.40
Nodes (3): CliRule, allowed_arg_patterns, require_confirmation

### Community 101 - "AppController::enqueue_task()"
Cohesion: 0.40
Nodes (3): AppController::enqueue_task(), AppController::execute_action_request(), size

### Community 105 - "Agents Repo Map and Lessons Artifacts"
Cohesion: 0.40
Nodes (3): Agents Repo Map and Lessons Artifacts, run_phase_gates.ps1 Verification Runner, Optimized Antigravity Harness SDD Ledger

### Community 108 - "CaptureState"
Cohesion: 0.50
Nodes (4): CaptureState, Idle, StreamingSpeech, VadWakeword::state()

### Community 114 - "vcpkg.json"
Cohesion: 0.50
Nodes (3): dependencies, name, version-string

## Knowledge Gaps
- **343 isolated node(s):** `jarvis-brain`, `public`, `ts`, `tier`, `exe` (+338 more)
  These have ≤1 connection - possible missing edges or undocumented components. (Counts symbols only; 949 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **31 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `AppController` connect `AppController Core Orchestration` to `Win32 Job Sandbox`, `Native Concurrency Primitives`, `Named Pipe Channel Callbacks`, `Privacy Window Blocklist Filter`, `Audio Capture & Barge-In`, `GpuGuard State & Timers`, `VAD & Wake-Word Detection`, `Qt6 MainWindow Companion UI`, `3-Tier Policy Engine`, `cstdlib`, `BargeInController`, `WasapiCapture`, `ProcessEventCallback`, `charconv`, `span`, `main.cpp`, `cstdint`, `VramSampleCallback`, `EverythingIpc`, `Impl`, `DxgiCapture`, `QString`, `ActionTier`, `StartupAuditEntry`, `AppController::enqueue_task()`?**
  _High betweenness centrality (0.189) - this node is a cross-community bridge._
- **Are the 7 inferred relationships involving `NamedPipeServer` (e.g. with `AppController::bind_ui()` and `AppController::execute_action_request()`) actually correct?**
  _`NamedPipeServer` has 7 INFERRED edges - model-reasoned connections that need verification._
- **What connects `jarvis-brain`, `public`, `ts` to the rest of the system?**
  _343 weakly-connected nodes found - possible documentation gaps or missing edges._
- **Should `AppController Core Orchestration` be split into smaller, more focused modules?**
  _Cohesion score 0.03076923076923077 - nodes in this community are weakly interconnected._
- **Why does `NamedPipeServer` connect `Named Pipe Channel Callbacks` to `AppController Core Orchestration`, `cstdint`, `Win32 Job Sandbox`, `AppController::enqueue_task()`, `ActionTier`, `AudioArrivedCallback`, `string_view`, `Impl`, `Qt6 MainWindow Companion UI`, `Named Pipe Read Pipeline`, `IoDirection`, `charconv`, `span`?**
  _High betweenness centrality (0.071) - this node is a cross-community bridge._
- **Are the 12 inferred relationships involving `JarvisBrainWorker` (e.g. with `MemoryConsolidator` and `HybridSearcher`) actually correct?**
  _`JarvisBrainWorker` has 12 INFERRED edges - model-reasoned connections that need verification._
- **Should `SQLite Brain Storage & Loops` be split into smaller, more focused modules?**
  _Cohesion score 0.07987711213517665 - nodes in this community are weakly interconnected._