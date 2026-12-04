# Jarvis Audit Remediation Implementation Plan

> **For agentic workers:** Execute strictly wave-by-wave (Waves 1 → 5) using strict TDD (Red → Green) and fresh verification + adversarial diff review after each wave before advancing to Wave `N+1`. Do NOT run `git commit`, `git push`, or destructive cleanup commands without explicit user confirmation.

**Goal:** Remediate every verified security, concurrency, telemetry, latency, UI, configuration, protocol, and phase-gate gap documented in `docs/audit-2026-12-03.md` while maintaining 100% compliance with `AGENTS.md`.

**Architecture:** Preserve Jarvis's strict two-process boundary: Process A (`jarvis_core.exe`, C++20 + pure `Qt6::Widgets`) owns audio, VAD/wake-word, atomic `epoch_id`, named-pipe IOCP transport, GPU Guard, 3-tier OS sandbox, DXGI/WinRT vision, and UI; Process B (`jarvis_brain`, Python 3.12+ `asyncio`) owns STT, hybrid routing, sentence-chunked Piper TTS, SQLite WAL hybrid memory, and vision orchestration. Each wave closes a cohesive fault domain and validates against `AGENTS.md` Section 1 gates before moving forward.

**Tech Stack:** C++20, MSVC (`cl.exe` + Ninja), CMake 3.26+, Qt 6.7+ Widgets (`QT_NO_KEYWORDS`, `CMAKE_AUTOUIC OFF`), Catch2 v3.7.1, Win32 Overlapped IOCP / DXGI / WMI / PDH / Job Objects, Python 3.12+ (`asyncio`, `sqlite3`, `numpy`, `httpx`, `onnxruntime`, `piper-tts`, `pytest`, `pytest-asyncio`).

**Spec:** [`docs/audit-2026-12-03.md`](file:///C:/Users/Youssef/Projects/Jarvis/docs/audit-2026-12-03.md) and [`AGENTS.md`](file:///C:/Users/Youssef/Projects/Jarvis/AGENTS.md)

---

## Global Constraints
- **Process A Resource Ceilings:** Idle CPU `< 1%`, resident RAM `< 60 MB`, VRAM `0 MB` (pure CPU `Qt6::Widgets`; no `QtQuick`/`QtQml`/`QtWebEngine`/`QtOpenGLWidgets`).
- **Process B Resource Ceilings:** Idle RAM `< 250 MB`, local GPU VRAM `< 3.0 GB` active / `0 MB` in GPU Guard standby.
- **Latency Gates:** PTT barge-in `< 20 ms`, Stage-1 deterministic OS command `< 500 ms` E2E (`< 5 ms` router), streamed TTFA `< 1.0–1.5 s`, 10k SQLite hybrid lookup `< 50 ms`, single-shot DXGI capture `< 15 ms`.
- **Banned Patterns:** Zero `Sleep()`/`sleep_for()`/`time.sleep()` polling loops; zero audio-thread heap allocations or `std::mutex` locks; zero shell interpolation (`system()`, `shell=True`, `cmd.exe /c`); zero continuous DXGI capture; zero focus-based GPU Guard resets; zero blocking I/O on the Qt GUI thread.
- **Strict TDD & Verification Gate:** Every finding in Wave `N` gets a failing behavioral test (recording the target assertion failure) before implementation edits, followed by full C++/Python suite verification and a fresh-context adversarial review of `git diff` + raw test logs before starting Wave `N+1`.

## Review Focus
1. **NTFS Reparse Points & Path Case/Prefix Edge Cases:** A junction or trailing-slash mismatch (`C:\Windows` vs `C:\Windows\`, `C:\Users\Public\link -> C:\Windows\System32`, or non-existent leaf under a junction) must resolve via its deepest existing ancestor handle and deny `FileMutation`.
2. **Stale-Epoch & Shutdown Concurrency Races:** Stopping `NamedPipeServer` while `task_worker_`, `tool_worker_`, or `vad_wakeword_` emit control/audio frames must never pass a closed handle to `WriteFile` or regress `active_epoch_`.
3. **Non-Elevated Windows 11 Telemetry Fallback:** Under standard (non-admin) user tokens, `Win32_ProcessStartTrace` fails with `WBEM_E_ACCESS_DENIED`; `ProcessWatcher` and `VramMonitor` must fail explicitly or fall back to non-elevated WMI/PDH rather than silently reporting `0 MB` / empty events.
4. **Python `asyncio` Cancellation & SQLite FTS5 Query Fuzz:** Punctuation/operators (`not`, `and`, `or`, `near`, `"`, `*`) in user queries must never raise `fts5: syntax error`, and `CancelledError` during `to_thread` / `ollama.unload` must preserve `handle_ctrl_loop` responsiveness.
5. **Orphaned Vision Temp Files & Confirm-Card Queuing:** Cancelled or crashed vision turns must not leak unencrypted `%TEMP%\jarvis_vision_*.bmp` files, and back-to-back Tier-2 requests must emit `tool_result` for every `action_id`.

---

## Toolchain & Verification Baseline
All C++ builds and tests use the MSVC + Qt 6.7.3 + CMake + Ninja environment bootstrapped via `scripts/setup_dev.ps1` (or `C:\Qt\Tools\CMake_64\bin` + `vcvars64.bat`):
- **C++ build:** `cmake --build --preset win-release`
- **C++ tests:** `ctest --preset win-release-gates`
- **Python tests & bench:** `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short` and `brain\.venv\Scripts\python.exe brain\tests\bench_memory_rrf.py`
- **Full gate script:** `powershell -ExecutionPolicy Bypass -File scripts\run_phase_gates.ps1`

---

## Wave 1 — Security Sandbox (`SEC-01`, `SEC-02`, `SEC-03`, `SEC-04`)

### Task 1.1: Canonical Trusted Directory Pinning for Tier-1/Tier-2 Executables (`SEC-01`)

**Files:**
- Modify: `native/include/jarvis/security/policy_engine.hpp`
- Modify: `native/src/security/policy_engine.cpp:45-48, 285-293, 312-316`
- Modify: `native/include/jarvis/security/process_launcher.hpp`
- Modify: `native/src/security/process_launcher.cpp:54-74, 93-110`
- Test: `native/tests/phase3_policy_fuzz_test.cpp`

**Interfaces:**
- Consumes: `config/allowlist.json` (`tier1_gui_apps`, `tier2_cli_binaries`)
- Produces:
  - `PolicyEngine::evaluate(const ActionRequest&)` rejecting non-bare executable paths (`/`, `\`, `:`, `\\`) for `LaunchGuiApp` / `RunCliTool`.
  - `ProcessLauncher::resolve_executable_path(std::wstring_view executable)` resolving bare allowlisted filenames strictly inside canonical trusted directories (never CWD, `%TEMP%`, `Public`, `Downloads`, or UNC shares) and rejecting reparse-point escapes outside trusted directories.

- [ ] **Step 1: Write the failing test in `native/tests/phase3_policy_fuzz_test.cpp`**
  Add test assertions verifying:
  - `ActionRequest{ActionKind::LaunchGuiApp, "C:\\Users\\Public\\evil\\notepad.exe", {}, "", 1}` returns `ActionTier::Tier3Deny`.
  - `ActionRequest{ActionKind::RunCliTool, "\\\\attacker\\share\\rg.exe", {"-n", "foo"}, "", 1}` returns `ActionTier::Tier3Deny`.
  - `ActionRequest{ActionKind::LaunchGuiApp, ".\\notepad.exe", {}, "", 1}` and `"evil/notepad.exe"` return `ActionTier::Tier3Deny`.
  - `ProcessLauncher::resolve_executable_path(L"C:\\Users\\Public\\notepad.exe")` returns `std::nullopt`, whereas `L"notepad.exe"` resolves inside `%SystemRoot%\System32` (or `%SystemRoot%`).
- [ ] **Step 2: Run `phase3_policy_fuzz_test` to verify RED**
  Build and run `ctest --preset win-release-gates -R phase3_policy_fuzz_test`; record exact failure showing masqueraded `C:\Users\Public\evil\notepad.exe` returned `Tier1Auto` instead of `Tier3Deny`.
- [ ] **Step 3: Implement bare-filename validation in `PolicyEngine` and trusted-directory resolution in `ProcessLauncher`**
  - In `PolicyEngine::evaluate()` (`LaunchGuiApp` and `RunCliTool`): add `is_bare_filename(std::string_view exe)` requiring non-empty, no `/`, `\`, `:`, `..`, or leading `\\`. Reject any non-bare string with `ActionTier::Tier3Deny`.
  - In `ProcessLauncher::resolve_executable_path()`: reject any input with path separators or UNC prefixes (`/` `\` `:`); search an explicit ordered list of canonical trusted directories (`%SystemRoot%\System32`, `%SystemRoot%`, `%ProgramFiles%`, `%ProgramFiles(x86)%`, `%LocalAppData%\Programs`, plus `SearchPathW` restricted to those directories — never CWD) and verify the resolved binary via `GetFinalPathNameByHandleW` still resides under one of the canonical trusted prefixes.
- [ ] **Step 4: Run `phase3_policy_fuzz_test` to verify GREEN**
  Run `cmake --build --preset win-release` and `ctest --preset win-release-gates -R phase3_policy_fuzz_test`.

---

### Task 1.2: Fail-Closed CLI Argument Regexes (`SEC-02`)

**Files:**
- Modify: `native/include/jarvis/security/policy_engine.hpp:78-81`
- Modify: `native/src/security/policy_engine.cpp:172-181, 317-328`
- Test: `native/tests/phase3_policy_fuzz_test.cpp`

**Interfaces:**
- Produces: `CliRule{std::vector<std::regex> allowed_arg_patterns, bool require_confirmation, bool allow_no_args_only = false}`; `PolicyEngine::load_allowlist()` returns `false` on `std::regex_error`.

- [ ] **Step 1: Write the failing test in `native/tests/phase3_policy_fuzz_test.cpp`**
  - Write a temp allowlist JSON where `rg.exe` has `"allowed_arg_patterns": []`: assert `evaluate({RunCliTool, "rg.exe", {"--pre=cmd.exe", "foo"}})` returns `ActionTier::Tier3Deny`.
  - Write a temp allowlist JSON where a CLI tool has an invalid regex `"[unclosed"`: assert `load_allowlist()` fails closed (returns `false`, and any prior/unloaded rule evaluates as `Tier3Deny`).
  - Verify an explicit `"allow_no_args_only": true` rule permits empty `argv` while denying any non-empty `argv`.
- [ ] **Step 2: Run `phase3_policy_fuzz_test` to verify RED**
  Observe `rg.exe` with `allowed_arg_patterns: []` currently passes as `Tier1Auto` instead of `Tier3Deny`.
- [ ] **Step 3: Implement fail-closed regex parsing and evaluation in `PolicyEngine`**
  - In `load_allowlist()`: replace silent `catch (...) {}` around `std::regex` construction with fail-closed handling (reject the malformed CLI binary entry and return `false`); parse optional `"allow_no_args_only": bool`.
  - In `evaluate()` (`RunCliTool`): change `bool arg_ok = it->second.allowed_arg_patterns.empty();` to fail closed: `arg_ok = false;` unless `(it->second.allow_no_args_only && joined.empty())` or at least one compiled regex in `allowed_arg_patterns` matches `joined`.
- [ ] **Step 4: Run `phase3_policy_fuzz_test` to verify GREEN**

---

### Task 1.3: Reparse-Point & Dynamic OS Directory Protection (`SEC-04`)

**Files:**
- Modify: `native/include/jarvis/security/policy_engine.hpp:94-106`
- Modify: `native/src/security/policy_engine.cpp:50-110, 212-236`
- Test: `native/tests/phase3_policy_fuzz_test.cpp`

**Interfaces:**
- Produces: `PolicyEngine::canonicalize_path_lower(std::wstring_view)` returning `std::optional<std::wstring>` (fail-closed `nullopt` on device namespaces `\\?\`, `\\.\`, `\??\`, UNC `\\`, path traversal `..`, or unresolvable/overflow paths) using `CreateFileW(FILE_FLAG_BACKUP_SEMANTICS)` + `GetFinalPathNameByHandleW` on the deepest existing ancestor.

- [ ] **Step 1: Write the failing test in `native/tests/phase3_policy_fuzz_test.cpp`**
  - Create a temporary NTFS directory junction in `%TEMP%` pointing to `C:\Windows\System32` (via Win32 `FSCTL_SET_REPARSE_POINT` in test fixture), and assert `evaluate({FileMutation, "", {"delete"}, junction_child_path, 1})` returns `ActionTier::Tier3Deny`.
  - Assert device/namespace paths `\\?\C:\Windows\System32\cmd.exe`, `\\.\GLOBALROOT\Device\HarddiskVolume1\Windows\win.ini`, `\??\C:\Windows\win.ini`, and `\\server\share\file.txt` return `ActionTier::Tier3Deny`.
  - Assert `is_protected_path` dynamically blocks `%SystemRoot%` and `%ProgramFiles%`.
- [ ] **Step 2: Run `phase3_policy_fuzz_test` to verify RED**
  Observe junction path and `\??\` / `\\.\GLOBALROOT` paths currently fail to canonicalize to `c:\windows\system32` and bypass `is_protected_path`.
- [ ] **Step 3: Implement `GetFinalPathNameByHandleW` ancestor canonicalization & dynamic prefixes**
  - Reject `\\?\`, `\\.\`, `\??\`, UNC `\\`, and `..` segments immediately (return `std::nullopt` -> `Tier3Deny`).
  - Walk up `std::filesystem::path` until an existing ancestor is found; open with `CreateFileW(..., FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)`; call `GetFinalPathNameByHandleW` with dynamic buffer sizing (`std::wstring` resized to required length, zero 1024-char silent fallback); strip `\\?\` prefix (and reject `\\?\UNC\`); re-append non-existent tail components cleanly; lowercase ASCII.
  - Populate `core_protected_prefixes_` and `mutation_protected_prefixes_` dynamically from `GetWindowsDirectoryW` / `%SystemRoot%`, `%ProgramFiles%`, `%ProgramFiles(x86)%`, `%ProgramData%` (canonicalized through the same resolver).
- [ ] **Step 4: Run `phase3_policy_fuzz_test` to verify GREEN**

---

### Task 1.4: Restore `CloseApp` 2.5 s `WM_CLOSE` Unsaved-Work Guard & PID Pinning (`SEC-03`)

**Files:**
- Modify: `native/include/jarvis/security/policy_engine.hpp`
- Modify: `native/src/security/policy_engine.cpp:295-310`
- Modify: `native/include/jarvis/app_controller.hpp`
- Modify: `native/src/app_controller.cpp:690-847`
- Test: `native/tests/phase3_policy_fuzz_test.cpp`

**Interfaces:**
- Consumes: `ProcessLauncher::close_app_by_name_or_escalate`, `ProcessLauncher::force_terminate_confirmed(uint32_t pid)`
- Produces: `PendingAction` storing `std::vector<PinnedPid>` (`pid` + `FILETIME creation_time` + expected `exe_name`) so `handle_confirmation_decision` only force-terminates exact verified lingering PIDs after `WM_CLOSE` + 2.5 s wait fails.

- [ ] **Step 1: Write the failing test in `native/tests/phase3_policy_fuzz_test.cpp`**
  - Launch `dirty_window_helper.exe` and invoke the `CloseApp` evaluation + execution flow:
    1. Verify graceful `WM_CLOSE` is sent first and waits `>= 2400 ms` before escalating to a Tier-2 confirmation card pinned to the exact `dirty_window_helper.exe` PID.
    2. Verify a clean-closing window closes via `WM_CLOSE` (`ClosedCleanly`) with **zero** Confirmation Card and **zero** `TerminateProcess`.
    3. Verify approving the Tier-2 Confirmation Card terminates only the pinned lingering PID (checking creation time matches so PID reuse cannot terminate an unrelated process).
- [ ] **Step 2: Run `phase3_policy_fuzz_test` to verify RED**
  Observe `PolicyEngine::evaluate(CloseApp)` currently forces immediate `Tier2Confirm` without ever sending `WM_CLOSE`.
- [ ] **Step 3: Implement `CloseApp` graceful-first flow and PID-pinned confirmation**
  - Allow `PolicyEngine::evaluate(CloseApp)` to authorize the **graceful `WM_CLOSE` attempt** (`Tier1Auto` when `executable` is a valid bare `.exe` name and not a critical OS process like `csrss.exe`/`lsass.exe`/`wininit.exe`/`explorer.exe`/`svchost.exe`), while keeping `PolicyEngine::issue_force_kill_confirmation(req, pinned_pids)` returning a single-use `action_id` for `Tier2Confirm`.
  - In `AppController` (`execute_action_request` for `CloseApp`): call `process_launcher_.close_app_by_name_or_escalate(exe, 2500)`. If `ClosedCleanly` or `ProcessNotFound`, emit `tool_result`. If `NeedsForceKillConfirmation`, capture each lingering PID's `GetProcessTimes` creation time, register a single-use `Tier2Confirm` `action_id` tied to those pinned PIDs, and show `ConfirmationCard`.
  - In `handle_confirmation_decision`: verify `GetProcessTimes` matches before calling `force_terminate_confirmed(pid)` (never re-scan by executable name at approval time).
- [ ] **Step 4: Run full Wave 1 verification & Adversarial Review**
  - Run: `cmake --build --preset win-release`
  - Run: `ctest --preset win-release-gates`
  - Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short`
  - Dispatch fresh-context adversarial review of Wave 1 `git diff` + raw test logs against `AGENTS.md` before starting Wave 2.

---

## Wave 2 — IPC, Lifetime & Latency (`IPC-01`, `IPC-02`, `IPC-03`, `LAT-01`)

### Task 2.1: Shutdown Ordering & Pipe Handle Locking (`IPC-01`)

**Files:**
- Modify: `native/src/app_controller.cpp:394-415`
- Modify: `native/include/jarvis/ipc/named_pipe_server.hpp`
- Modify: `native/src/ipc/named_pipe_server.cpp:193-218, 582-616`
- Test: `native/tests/phase1_dual_pipe_roundtrip_test.cpp`

**Interfaces:**
- Produces: Safe `NamedPipeServer::stop()` (locks `ch->write_mu`, clears `ch->connected = false` and write queue before closing `ch->handle`), `AppController::shutdown()` joining all emitter/worker threads before `pipe_server_.stop()`, and `enqueue_write` triggering `reconnect_pipe` on synchronous `WriteFile` failure.

- [ ] **Step 1: Write the failing test in `native/tests/phase1_dual_pipe_roundtrip_test.cpp`**
  Add a stress test `[phase1][ipc][shutdown]` spawning concurrent writer threads calling `send_control` / `send_audio` in a tight loop while another thread calls `NamedPipeServer::stop()`, repeating across multiple start/stop cycles and asserting zero `ERROR_INVALID_HANDLE` failures and clean teardown.
- [ ] **Step 2: Run `phase1_dual_pipe_roundtrip_test` to verify RED**
- [ ] **Step 3: Fix `NamedPipeServer::stop()`, `enqueue_write`, and `AppController::shutdown()`**
  - In `NamedPipeServer::stop()`: post `kShutdownKey` and join `io_thread_`, then for each channel lock `std::scoped_lock lk(ch->write_mu)`, set `ch->connected = false`, clear `ch->write_queue` / `ch->write_in_flight = false`, and only then `CloseHandle(ch->handle)` + `ch->handle = INVALID_HANDLE_VALUE`.
  - In `NamedPipeServer::enqueue_write()`: on synchronous `WriteFile` failure (`err != ERROR_IO_PENDING`), mark `ch.connected = false`, close/reset handle safely, and call `reconnect_pipe(ch)` instead of leaving a dead handle; track dropped-frame counter when queue is full (`kWriteQueueSlots`).
  - In `AppController::shutdown()`: stop `barge_in_`, `vad_wakeword_`, `wasapi_capture_`, `wasapi_render_`, `process_watcher_`, `vram_monitor_`, `gpu_guard_`; stop and join `task_worker_`, `tool_worker_`, and `vision_thread_`; **then** call `pipe_server_.stop()`.
- [ ] **Step 4: Run `phase1_dual_pipe_roundtrip_test` to verify GREEN**

---

### Task 2.2: Eliminate `epoch_mirror_` & Fix PTT `cancel`-Before-`speech_start` Ordering (`IPC-02`)

**Files:**
- Modify: `native/include/jarvis/audio/barge_in_controller.hpp`
- Modify: `native/include/jarvis/audio/vad_wakeword.hpp`
- Modify: `native/src/audio/vad_wakeword.cpp:162-167, 192-252`
- Modify: `native/include/jarvis/ipc/named_pipe_server.hpp`
- Modify: `native/src/ipc/named_pipe_server.cpp`
- Modify: `native/include/jarvis/app_controller.hpp`
- Modify: `native/src/app_controller.cpp:151-208, 504-530`
- Test: `native/tests/phase1_barge_in_bench.cpp` and `native/tests/phase1_dual_pipe_roundtrip_test.cpp`

**Interfaces:**
- Produces: `const std::atomic<uint64_t>& BargeInController::active_epoch_atomic() const noexcept`; `NamedPipeServer::bind_epoch_source(const std::atomic<uint64_t>* epoch_source)` replacing `epoch_mirror_`.

- [ ] **Step 1: Write the failing tests in `phase1_barge_in_bench.cpp`**
  Add `[phase1][barge_in][ordering]` verifying that PTT press from `Idle` and from `StreamingSpeech` always emits `cancel(new_epoch)` **before** `speech_start(new_epoch)`, never regresses `NamedPipeServer`'s observed active epoch during concurrent `submit_text_query` + VAD callbacks, and resets `silence_frames` on PTT re-press.
- [ ] **Step 2: Run `phase1_barge_in_bench` to verify RED**
- [ ] **Step 3: Remove `epoch_mirror_` and reorder PTT callbacks**
  - Remove `epoch_mirror_` from `AppController`; bind `NamedPipeServer` directly to `&barge_in_.active_epoch_atomic()` (reading with `std::memory_order_acquire`).
  - In `AppController` `barge_in_` callback: emit `pipe_server_.send_cancel(new_epoch)` **synchronously before** calling `vad_wakeword_.on_ptt_pressed()` (which emits `speech_start(new_epoch)` directly to `pipe_server_` before any `SpeechFrameCallback` audio frames can be sent).
  - In `VadWakeword::on_ptt_pressed()`: add `std::atomic<bool> reset_silence_requested_{false}` checked by `worker_thread_proc()` to zero `silence_frames`.
- [ ] **Step 4: Run `phase1_barge_in_bench` and `phase1_dual_pipe_roundtrip_test` to verify GREEN**

---

### Task 2.3: Separate Fast Control Lane from Slow Tool/OCR Worker & Re-Verify `epoch_id` (`LAT-01`)

**Files:**
- Modify: `native/include/jarvis/app_controller.hpp`
- Modify: `native/src/app_controller.cpp:532-720, 849-868`
- Test: `native/tests/phase1_barge_in_bench.cpp`

**Interfaces:**
- Produces: `AppController::tool_worker_` (dedicated thread/queue for slow `vision_request`, `find_files_request`, `execute_action_request`, `CloseApp` 2.5 s wait) + fast direct `pipe_server_.send_*` for `cancel`, `speech_start`, `speech_end`, `gpu_guard`, plus `is_epoch_current(uint64_t epoch_id)` guard in `handle_ctrl_json` and inside slow tasks.

- [ ] **Step 1: Write the failing test in `native/tests/phase1_barge_in_bench.cpp`**
  Add `[phase1][latency][hol_blocking]` verifying that when a slow `tool_request` / `vision_request` (500 ms+ simulated work on `tool_worker_`) is in flight, `send_cancel(new_epoch)` and `gpu_guard` still dispatch in `< 20 ms`, and a stale `epoch_id` message queued prior to `advance_epoch()` is dropped without executing inside `handle_ctrl_json`.
- [ ] **Step 2: Run `phase1_barge_in_bench` to verify RED**
- [ ] **Step 3: Split `tool_worker_` from fast control path & add `epoch_id` re-check**
  - Send `cancel`, `speech_start`, `speech_end`, and `gpu_guard` directly via `pipe_server_.send_control(...)` / `send_cancel(...)` (thread-safe via `NamedPipeServer::write_mu`) instead of queueing behind OCR/CLI tasks in `task_worker_`.
  - Dispatch `vision_request`, `find_files_request`, `CloseApp`, and `execute_action_request` to `tool_worker_`.
  - In `handle_ctrl_json` and at the start/end of every turn-scoped slow task, check `epoch_id == barge_in_.active_epoch()` and abort immediately if stale.
- [ ] **Step 4: Run `phase1_barge_in_bench` to verify GREEN**

---

### Task 2.4: Synchronize `speech_end` Against Trailing PCM Frames on Audio Pipe (`IPC-03`)

**Files:**
- Modify: `native/include/jarvis/audio/vad_wakeword.hpp`
- Modify: `native/src/audio/vad_wakeword.cpp`
- Modify: `native/src/app_controller.cpp:166-204`
- Modify: `brain/jarvis_brain/main.py:735-744, 775-785`
- Test: `brain/tests/test_utterance_framing.py` and `native/tests/phase1_dual_pipe_roundtrip_test.cpp`

**Interfaces:**
- Produces: `speech_end` control payload includes `"expected_bytes": <uint64>` (total PCM bytes emitted on `\\.\pipe\jarvis_audio` for that utterance epoch); `JarvisBrainWorker` waits on a per-epoch `asyncio.Event` until `len(_utterance_buffers[epoch_id]) >= expected_bytes` (with a bounded 150 ms drain timeout) before popping and dispatching STT.

- [ ] **Step 1: Write the failing test in `brain/tests/test_utterance_framing.py`**
  Add `test_speech_end_waits_for_trailing_audio_frames`: push `speech_start(epoch=10)`, push `speech_end(epoch=10, expected_bytes=1024)` onto `ctrl_inbox` *before* pushing the second 512-byte PCM chunk onto `audio_inbox` (10 ms later), and assert STT receives the full `1024` bytes without leaving an orphaned buffer in `_utterance_buffers`.
- [ ] **Step 2: Run `pytest brain/tests/test_utterance_framing.py -k trailing` to verify RED**
- [ ] **Step 3: Implement `expected_bytes` tracking in C++ & audio watermark drain in Python**
  - In `VadWakeword` / `AppController`: track cumulative `utterance_bytes_` sent via `SpeechFrameCallback` for the active speech segment; attach `"expected_bytes": utterance_bytes_` to `{"type":"speech_end","epoch_id":N,"expected_bytes":B}` after flushing the last speech frame to `pipe_server_.send_audio`.
  - In `JarvisBrainWorker` (`main.py`): maintain `_audio_arrived_events: dict[int, asyncio.Event]` signaled by `handle_audio_loop` whenever PCM bytes are appended for `epoch_id`. When `speech_end` carries `expected_bytes > 0`, wait inside the turn coroutine (never blocking `handle_ctrl_loop`) for `len(_utterance_buffers[epoch_id]) >= expected_bytes` (or cancel / 150 ms timeout) before popping `_utterance_buffers.pop(epoch_id, None)`.
- [ ] **Step 4: Run full Wave 2 verification & Adversarial Review**
  - Run: `cmake --build --preset win-release`
  - Run: `ctest --preset win-release-gates`
  - Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short`
  - Dispatch fresh-context adversarial review of Wave 2 `git diff` + raw test logs against `AGENTS.md` before starting Wave 3.

---

## Wave 3 — GPU Guard Hardware Telemetry (`GUARD-01`, `GUARD-02`)

### Task 3.1: System-Wide External VRAM Telemetry in `VramMonitor` (`GUARD-01`)

**Files:**
- Modify: `native/CMakeLists.txt:70-85` (link `pdh`)
- Modify: `native/include/jarvis/guard/vram_monitor.hpp`
- Modify: `native/src/guard/vram_monitor.cpp:23-128`
- Test: `native/tests/phase2_gpu_guard_test.cpp`

**Interfaces:**
- Produces: `VramMonitor::sample_used_mb()` returning system-wide dedicated GPU adapter VRAM usage (in MiB) via dynamic NVML (`nvml.dll` -> `nvmlDeviceGetMemoryInfo`, excluding Jarvis/Ollama PIDs when available) with Windows PDH (`\GPU Adapter Memory(*)\Dedicated Usage`) fallback; `VramMonitor::telemetry_backend()` returning `"nvml"` / `"pdh"` / `"unavailable"`.

- [ ] **Step 1: Write the failing test in `native/tests/phase2_gpu_guard_test.cpp`**
  Add `[phase2][vram_monitor][telemetry]` asserting:
  - `VramMonitor` uses a system-wide adapter telemetry backend (`nvml` or `pdh`, never process-local `DXGI_MEMORY_SEGMENT_GROUP_LOCAL` alone) and reports `telemetry_backend() != "dxgi_process_local"`.
  - In a multi-process or injected-sampler integration check, external VRAM usage above `threshold_mb` drives `GpuGuard` into `DrainingVram` -> `ZeroVramStandby`.
- [ ] **Step 2: Run `phase2_gpu_guard_test` to verify RED**
- [ ] **Step 3: Implement NVML + PDH system-wide VRAM sampling in `VramMonitor`**
  - Dynamically load `nvml.dll` (`LoadLibraryW`) on initialization; query `nvmlDeviceGetMemoryInfo` (and running compute/graphics process list to subtract Jarvis/Ollama PIDs if tracked).
  - Fallback to Windows PDH (`PdhOpenQueryW`, `PdhAddEnglishCounterW(L"\\GPU Adapter Memory(*)\\Dedicated Usage")`, `PdhCollectQueryData`, `PdhGetFormattedCounterArrayW`) summing dedicated adapter usage across hardware adapters (excluding Microsoft Basic Render Driver).
  - Link `pdh` in `native/CMakeLists.txt`.
- [ ] **Step 4: Run `phase2_gpu_guard_test` to verify GREEN**

---

### Task 3.2: WMI `ComPtr` Lifetime Scoping, Non-Elevated Fallback & Thread-Safe Watchlist (`GUARD-02`)

**Files:**
- Modify: `native/include/jarvis/guard/process_watcher.hpp`
- Modify: `native/src/guard/process_watcher.cpp:109-265`
- Test: `native/tests/phase2_gpu_guard_test.cpp`

**Interfaces:**
- Produces: `ProcessWatcher::start()` returning `false` on fatal initialization failure, falling back from `Win32_ProcessStartTrace`/`StopTrace` (`WBEM_E_ACCESS_DENIED` under non-elevated user tokens) to non-elevated WMI `__InstanceCreationEvent`/`__InstanceDeletionEvent WITHIN 1` on `Win32_Process`, with `watchlist_` protected by `std::shared_mutex`, and all `ComPtr`s scoped inside an inner block before `::CoUninitialize()`.

- [ ] **Step 1: Write the failing test in `native/tests/phase2_gpu_guard_test.cpp`**
  Add `[phase2][process_watcher][com_safety]` testing:
  - Starting and stopping `ProcessWatcher` repeatedly (`5` cycles) under standard non-admin privileges without crash/AV on `CoUninitialize()`, verifying `backend_mode()` reports an active watcher.
  - Concurrent `load_watchlist()` + `is_watchlisted()` calls from multiple threads without race/UB.
  - Spawning a brief watchlisted dummy process and verifying `on_start` / `on_exit` callbacks fire.
- [ ] **Step 2: Run `phase2_gpu_guard_test` to verify RED**
- [ ] **Step 3: Fix COM scoping, error propagation, non-elevated WMI fallback, and `watchlist_` mutex**
  - Wrap `IWbemLocator`, `IWbemServices`, `start_sink`, and `stop_sink` inside an explicit `{ ... }` block in `wmi_thread_proc()` before `::CoUninitialize()`; cancel async calls and wait/release inside that block.
  - Check every `HRESULT` (`CoInitializeEx`, `CoCreateInstance`, `ConnectServer`, `CoSetProxyBlanket`, `ExecNotificationQueryAsync`); pass startup status via `std::promise<bool>` to `start()`.
  - If `Win32_ProcessStartTrace` returns `WBEM_E_ACCESS_DENIED` (`0x80041003`), automatically fall back to non-elevated WMI `SELECT TargetInstance.Name, TargetInstance.ProcessId FROM __InstanceCreationEvent WITHIN 1 WHERE TargetInstance ISA 'Win32_Process'` (and `__InstanceDeletionEvent WITHIN 1`).
  - Guard `watchlist_` with `mutable std::shared_mutex watchlist_mu_`.
- [ ] **Step 4: Run full Wave 3 verification & Adversarial Review**
  - Run: `cmake --build --preset win-release`
  - Run: `ctest --preset win-release-gates`
  - Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short`
  - Dispatch fresh-context adversarial review of Wave 3 `git diff` + raw test logs against `AGENTS.md` before starting Wave 4.

---

## Wave 4 — Python Async Loop & SQLite Integrity (`ASYNC-01`, `ASYNC-02`, `MEM-01`)

### Task 4.1: Non-Blocking Piper TTS & Serialized Voice Loading (`ASYNC-01`)

**Files:**
- Modify: `brain/jarvis_brain/tts/piper_engine.py:37-101`
- Modify: `brain/jarvis_brain/main.py` (offload any sync `Path.read_text` / `write_text` calls inside async handlers)
- Test: `brain/tests/test_fast_router.py`

**Interfaces:**
- Produces: `PiperCpuTts._load_lock: threading.Lock` protecting `_try_load_voice()`; `stream_tts_chunks()` calls `await asyncio.to_thread(tts.synthesize_pcm, chunk)`.

- [ ] **Step 1: Write the failing test in `brain/tests/test_fast_router.py`**
  Add `test_stream_tts_chunks_does_not_block_event_loop`: pass a fake `PiperCpuTts` whose `synthesize_pcm` sleeps `150 ms` on a worker thread while a concurrent `asyncio` heartbeat task ticks every `10 ms`; assert the heartbeat ticks `>= 8` times during synthesis, and test concurrent `_try_load_voice` threads only construct the voice once.
- [ ] **Step 2: Run `pytest brain/tests/test_fast_router.py -k does_not_block_event_loop` to verify RED**
- [ ] **Step 3: Offload `synthesize_pcm` via `asyncio.to_thread` and add `_load_lock`**
  - In `PiperCpuTts.__init__`: initialize `self._load_lock = threading.Lock()` and use double-checked locking inside `_try_load_voice()`.
  - In `stream_tts_chunks`: replace `pcm = tts.synthesize_pcm(chunk)` with `pcm = await asyncio.to_thread(tts.synthesize_pcm, chunk)` and check `active_epoch_fn() != epoch_id` both before and after `await asyncio.to_thread(...)`.
  - In `brain/jarvis_brain/main.py`: ensure `read_text`/`write_text` calls at lines ~457, ~505, ~687 run via `asyncio.to_thread`.
- [ ] **Step 4: Run `pytest brain/tests/test_fast_router.py` to verify GREEN**

---

### Task 4.2: Non-Blocking `handle_ctrl_loop` & Active Local LLM/VLM Cancellation on `zero_vram` (`ASYNC-02`)

**Files:**
- Modify: `brain/jarvis_brain/router/ollama_client.py:30-110`
- Modify: `brain/jarvis_brain/router/hybrid_router.py:41-99`
- Modify: `brain/jarvis_brain/vision/vlm_swapper.py:42-78`
- Modify: `brain/jarvis_brain/main.py:222-254, 387-434, 667-773`
- Test: `brain/tests/test_epoch_cancel.py` and `brain/tests/test_utterance_framing.py`

**Interfaces:**
- Produces: `asyncio.Lock` around lazy `httpx.AsyncClient` creation in `OllamaClient` / `VlmSwapper`; `HybridRouter.set_gpu_guard_mode(mode)` cancels tracked active Ollama/VLM tasks and triggers `unload` + `vlm_swapper.unload_vlm()` with short timeout (`2.0 s`) in a background task; `handle_ctrl_loop` never blocks awaiting `_retire_active_turn()` or `ollama.unload()`.

- [ ] **Step 1: Write the failing tests in `brain/tests/test_epoch_cancel.py`**
  - `test_gpu_guard_zero_vram_does_not_block_ctrl_loop`: simulate a slow `ollama.unload()` hanging for `5.0 s`; send `gpu_guard=zero_vram` followed immediately by `cancel(epoch=2)`; assert `handle_ctrl_loop` processes `cancel(epoch=2)` in `< 50 ms`, active local LLM/VLM stream task is cancelled, and `vlm_swapper.unload_vlm()` is invoked.
  - `test_retire_active_turn_does_not_stall_ctrl_loop`: simulate a turn blocked in `to_thread` when a new `text_query` / `cancel` arrives; assert `handle_ctrl_loop` keeps draining control frames without stalling.
- [ ] **Step 2: Run `pytest brain/tests/test_epoch_cancel.py` to verify RED**
- [ ] **Step 3: Implement non-blocking `gpu_guard` / turn retirement and active task cancellation**
  - In `OllamaClient` & `VlmSwapper`: guard lazy `_get_client()` with `asyncio.Lock()`; add `unload(timeout_s: float = 2.0)` parameter; allow registering/cancelling active local tasks.
  - In `HybridRouter`: accept optional `vlm_swapper` reference; on `mode != "local_ready"`, cancel active local Ollama/VLM tasks immediately and launch `asyncio.create_task(self._unload_local_models())` (calling `ollama.unload(timeout_s=2.0)` + `vlm_swapper.unload_vlm()`).
  - In `JarvisBrainWorker`: dispatch `gpu_guard` unload in the background and move `_retire_active_turn()` wait into the newly spawned turn task (capturing `prev_tasks` snapshot) so `handle_ctrl_loop` returns immediately to reading `ctrl_inbox`.
- [ ] **Step 4: Run `pytest brain/tests/test_epoch_cancel.py brain/tests/test_utterance_framing.py` to verify GREEN**

---

### Task 4.3: SQLite Thread-Safety Lock, Versioned Vector Cache, Quoted FTS5 Tokens & Hash Keys (`MEM-01`)

**Files:**
- Modify: `brain/jarvis_brain/memory/sqlite_store.py:7-77`
- Modify: `brain/jarvis_brain/memory/hybrid_search.py:20-133`
- Modify: `brain/jarvis_brain/memory/consolidator.py:17-75`
- Modify: `brain/jarvis_brain/memory/profile_sync.py:84-120`
- Modify: `brain/jarvis_brain/memory/indexer.py`
- Modify: `brain/jarvis_brain/main.py`
- Test: `brain/tests/test_memory_integrity.py` (new) and `brain/tests/bench_memory_rrf.py`

**Interfaces:**
- Produces: `get_connection_lock(conn: sqlite3.Connection) -> threading.RLock` in `sqlite_store.py` protecting all DB reads/writes; `meta(key, val)` `chunks_version` counter updated by `chunks_ai`/`ad`/`au` triggers for exact O(1) cache invalidation in `HybridSearcher`; quoted/escaped FTS5 tokens in `_build_fts_query()`; deterministic `blake2b` hash `fact_key`s in `MemoryConsolidator.extract_facts()`.

- [ ] **Step 1: Write the failing tests in `brain/tests/test_memory_integrity.py`**
  - `test_fts5_boolean_keywords_do_not_crash`: search `"not and or near \"quoted*\""` against populated DB and assert zero `OperationalError`.
  - `test_hybrid_search_cache_invalidates_on_same_count_edit`: insert 2 chunks, search, delete 1 chunk and insert 1 different chunk (same `COUNT(*) == 2`), search for the new chunk and assert it ranks first.
  - `test_consolidator_preserves_facts_across_batches`: run `consolidate_if_idle` on batch 1 (`"I prefer dark mode"`), then batch 2 (`"I prefer concise answers"`), assert both facts remain in `profile_facts`.
  - `test_concurrent_sqlite_threads_under_lock`: run 8 concurrent threads calling `HybridSearcher.search`, `MemoryConsolidator.consolidate_if_idle`, and `sync_markdown_to_sqlite` simultaneously for 50 iterations with zero `sqlite3.OperationalError`.
- [ ] **Step 2: Run `pytest brain/tests/test_memory_integrity.py` to verify RED**
- [ ] **Step 3: Implement `RLock` registry, `chunks_version` cache invalidation, FTS5 quoting, and hash keys**
  - In `sqlite_store.py`: add `meta` table + `chunks_version` increment inside `chunks_ai`/`chunks_ad`/`chunks_au` triggers, and expose `get_connection_lock(conn)`.
  - Acquire `get_connection_lock(conn)` around every SQLite operation in `HybridSearcher`, `MemoryConsolidator`, `profile_sync`, `indexer`, and `main.py`.
  - In `HybridSearcher`: query `chunks_version` (and `COUNT(*)`) to invalidate `_chunk_ids`/`_matrix`; quote every token in `_build_fts_query()` as `'"' + tok.replace('"', '""') + '"'`.
  - In `MemoryConsolidator.extract_facts()`: key facts with `preference_<blake2b_12>` and `routine_<blake2b_12>`.
- [ ] **Step 4: Run full Wave 4 verification & Adversarial Review**
  - Run: `cmake --build --preset win-release`
  - Run: `ctest --preset win-release-gates`
  - Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short`
  - Dispatch fresh-context adversarial review of Wave 4 `git diff` + raw test logs against `AGENTS.md` before starting Wave 5.

---

## Wave 5 — Vision, UI, Config, Protocol & Phase Gates (`VIS-01`, `UI-01`, `CFG-01`, `PROTO-01`, Section 4 Gates)

### Task 5.1: Multi-Window `PrivacyFilter`, BGRA Validation & Temp BMP Lifecycle (`VIS-01`)

**Files:**
- Modify: `native/CMakeLists.txt` (link `dwmapi`)
- Modify: `native/include/jarvis/vision/privacy_filter.hpp`
- Modify: `native/src/vision/privacy_filter.cpp:128-163`
- Modify: `native/src/vision/dxgi_capture.cpp:162-270`
- Modify: `native/src/app_controller.cpp:644-663`
- Modify: `brain/jarvis_brain/main.py:436-505` (delete temp BMP in `finally:`)
- Test: `native/tests/phase5_dxgi_bench.cpp`

**Interfaces:**
- Produces: `PrivacyFilter::check_visible_windows() const` enumerating all `EnumWindows` windows that are `IsWindowVisible`, `!IsIconic`, non-cloaked (`DWMWA_CLOAKED == 0`), and have non-empty rect; `DxgiCapture::capture_frame()` validating `desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM` and retrying once on initial `DXGI_ERROR_WAIT_TIMEOUT`; `AppController` tracking/deleting temp BMPs on epoch cancel and shutdown (and Python deleting on consumption in `finally:`).

- [ ] **Step 1: Write the failing test in `native/tests/phase5_dxgi_bench.cpp`**
  - Create a visible, non-minimized background Win32 window titled `"1Password - Vault"` while another non-blocked window is focused in the foreground; assert `PrivacyFilter::check_visible_windows()` returns `blocked == true`.
  - Verify vision cleanup deletes `jarvis_vision_<epoch>.bmp` on epoch cancellation/shutdown.
- [ ] **Step 2: Run `phase5_dxgi_bench` to verify RED**
- [ ] **Step 3: Implement `EnumWindows` privacy scan, BGRA check, timeout retry, and BMP cleanup**
  - Link `dwmapi` in `native/CMakeLists.txt`.
  - In `PrivacyFilter`: implement `EnumWindows` checking `IsWindowVisible && !IsIconic`, `DwmGetWindowAttribute(DWMWA_CLOAKED)`, `GetWindowRect`, and process exe + window title against `is_blocked()`.
  - In `DxgiCapture::capture_frame()`: reject non-`DXGI_FORMAT_B8G8R8A8_UNORM` frames; retry `AcquireNextFrame(100)` once if initial call hits `DXGI_ERROR_WAIT_TIMEOUT`.
  - Track issued `jarvis_vision_<epoch>.bmp` paths in `AppController` and delete them on epoch cancel / `shutdown()`; unlink in Python `_handle_vision_result` `finally:` block.
- [ ] **Step 4: Run `phase5_dxgi_bench` to verify GREEN**

---

### Task 5.2: `ConfirmationCard` Queue + `target_path`, `MainWindow` Minimize-to-Tray & Async Profile I/O (`UI-01`)

**Files:**
- Modify: `native/include/jarvis/ui/confirmation_card.hpp`
- Modify: `native/src/ui/confirmation_card.cpp:8-64`
- Modify: `native/include/jarvis/ui/main_window.hpp`
- Modify: `native/src/ui/main_window.cpp:16-143`
- Modify: `native/src/app_controller.cpp:250-253`
- Modify: `native/CMakeLists.txt`
- Create: `native/tests/phase5_ui_test.cpp`

**Interfaces:**
- Produces: `ConfirmationCard::present_request(const QString& action_id, const QString& executable, const QString& argv, const QString& target_path = {})` queuing requests in `std::deque`; `MainWindow::closeEvent` hiding to tray unless `force_quit_` is set; asynchronous `user_profile.md` load/save off the Qt GUI thread.

- [ ] **Step 1: Write the failing test in `native/tests/phase5_ui_test.cpp`**
  - Test `ConfirmationCard`: present `action_1` (`git.exe`, `status`, `""`) then `action_2` (`FileMutation`, `delete`, `"C:\\tmp\\foo.txt"`). Assert `action_1` stays displayed first, approving `action_1` emits `approved("action_1")` and displays `action_2` including `"C:\\tmp\\foo.txt"`, and rejecting `action_2` emits `rejected("action_2")` and hides the card.
  - Test `MainWindow::close()` without `force_quit_`: assert window hides (`!isVisible()`) instead of setting `force_quit_ = true`.
- [ ] **Step 2: Run `phase5_ui_test` to verify RED**
- [ ] **Step 3: Implement `ConfirmationCard` queuing/`target_path`, `MainWindow` tray hide & async profile I/O**
  - Update `ConfirmationCard` with `std::deque<PendingCardItem>` and formatted `target_path`.
  - Update `AppController` to pass `req.target_path` into `ConfirmationCard::present_request`.
  - In `MainWindow::closeEvent`: if `!force_quit_` and tray icon is visible, `event->ignore(); hide();`; connect tray `"Quit"` action to set `force_quit_ = true` and `qApp->quit()`.
  - Offload `user_profile.md` reading/saving in `MainWindow` onto a worker thread posting back via `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`.
- [ ] **Step 4: Run `phase5_ui_test` to verify GREEN**

---

### Task 5.3: Wire Ignored Config Keys & ONNX Runtime / Degraded Reporting (`CFG-01`)

**Files:**
- Modify: `native/CMakeLists.txt`
- Modify: `native/include/jarvis/audio/vad_wakeword.hpp`
- Modify: `native/src/audio/vad_wakeword.cpp:46-115, 294-335`
- Modify: `native/src/security/policy_engine.cpp:140-193`
- Modify: `native/include/jarvis/guard/process_watcher.hpp` & `native/src/guard/process_watcher.cpp:109-147`
- Modify: `native/src/app_controller.cpp`
- Modify: `scripts/setup_dev.ps1`
- Test: `native/tests/phase2_gpu_guard_test.cpp`, `native/tests/phase3_policy_fuzz_test.cpp`, `native/tests/phase1_spsc_alloc_test.cpp`

**Interfaces:**
- Produces: `PolicyEngine::load_allowlist()` reading `tier3_blocked_metacharacters` and `tier3_protected_paths`; `ProcessWatcher::gpu_guard_config()` returning `GpuGuardConfig{vram_threshold_mb, vram_poll_hz, cooldown_seconds}` wired into `VramMonitor` & `GpuGuard`; `VadWakeword::status()` (`VadRuntimeStatus{onnx_compiled, vad_model_loaded, wakeword_models_loaded, degraded}`) + CMake `ONNXRUNTIME` discovery/integration.

- [ ] **Step 1: Write the failing tests**
  - In `phase3_policy_fuzz_test.cpp`: temp `allowlist.json` with custom `tier3_blocked_metacharacters` (`"^"`) and `tier3_protected_paths` (`"D:\\Secrets"`), assert both are enforced.
  - In `phase2_gpu_guard_test.cpp`: temp `gpu_watchlist.json` with `vram_threshold_mb: 2048`, `vram_poll_hz: 2.0`, `cooldown_seconds: 15`, assert parsed config matches.
  - In `phase1_spsc_alloc_test.cpp`: call `VadWakeword::load_config("config/wake_words.json")` when `.onnx` models are absent and assert `status().degraded == true`.
- [ ] **Step 2: Run C++ tests to verify RED**
- [ ] **Step 3: Wire config fields, ONNX Runtime CMake integration, and degraded reporting**
  - Parse `tier3_blocked_metacharacters` and `tier3_protected_paths` in `PolicyEngine::load_allowlist()`.
  - Parse `vram_threshold_mb`, `vram_poll_hz`, `cooldown_seconds` in `ProcessWatcher::load_watchlist()` and apply them in `AppController`.
  - Add `ONNXRUNTIME` discovery/optional `FetchContent` support in `native/CMakeLists.txt`, and expose `VadRuntimeStatus` + explicit degraded warning log/status in `VadWakeword`/`AppController`.
- [ ] **Step 4: Run C++ tests to verify GREEN**

---

### Task 5.4: `get_time` FastCommand, Reachable `VlmSwapper`, Gemini History & Dead Handler Removal (`PROTO-01`)

**Files:**
- Modify: `brain/jarvis_brain/router/hybrid_router.py:76-99`
- Modify: `brain/jarvis_brain/router/gemini_client.py:9-63`
- Modify: `brain/jarvis_brain/main.py:436-505, 579-622, 706-721`
- Test: `brain/tests/test_fast_router.py` and `brain/tests/test_vision_router.py`

**Interfaces:**
- Produces: Local `datetime.now()` formatting for `cmd.intent == "get_time"`; `_handle_vision_result` passes `prefer_local_vlm=(self.router.gpu_guard_mode == "local_ready")`; `HybridRouter.stream_reply` passes `history` to `GeminiClient.stream_generate(..., history=history)`; dead `vision_request` branch removed from `handle_ctrl_loop`.

- [ ] **Step 1: Write the failing tests**
  - In `test_fast_router.py`: test `"what time is it"` through `JarvisBrainWorker._handle_utterance` asserts spoken reply contains actual formatted local time (not `"Checking the current time."`), and test `HybridRouter.stream_reply(..., prefer_local=False, history=[...])` forwards `history` to `GeminiClient.stream_generate`.
  - In `test_vision_router.py`: test `_handle_vision_result` with `gpu_guard_mode == "local_ready"` and `has_ocr_text == False` selects `local_vlm` (`VlmSwapper`).
- [ ] **Step 2: Run `pytest brain/tests/test_fast_router.py brain/tests/test_vision_router.py` to verify RED**
- [ ] **Step 3: Implement `get_time`, `prefer_local_vlm`, Gemini `history`, and dead branch cleanup**
- [ ] **Step 4: Run `pytest brain/tests/test_fast_router.py brain/tests/test_vision_router.py` to verify GREEN**

---

### Task 5.5: Non-Mocked Integration Benchmarks & Full Section-1 Gate Enforcement (`scripts/run_phase_gates.ps1`)

**Files:**
- Modify: `native/tests/phase5_dxgi_bench.cpp` (assert cold + warm DXGI capture `< 15 ms`)
- Modify: `native/tests/phase1_dual_pipe_roundtrip_test.cpp` (add non-mocked `JarvisBrainWorker` Stage-1 E2E `< 500 ms` + PTT barge-in E2E `< 20 ms` across real named pipes)
- Modify: `brain/tests/bench_memory_rrf.py` (add `test_10k_rrf_query_under_50ms` discovered by `pytest`)
- Create: `native/tests/phase5_runtime_gates_test.cpp` (or PowerShell live measurement inside `scripts/run_phase_gates.ps1` launching `jarvis_core.exe` & `jarvis_brain` to sample steady-state idle CPU `< 1%`, Process A RAM `< 60 MB`, Process A VRAM `0 MB`, Process B idle RAM `< 250 MB`)
- Modify: `scripts/run_phase_gates.ps1` (auto-import MSVC/Qt/CMake environment if not on `PATH`, run `ctest`, `pytest` including `bench_memory_rrf.py`, and live Process A/B idle resource gate checks)

- [ ] **Step 1: Write the failing gate tests / assertions**
  - Add `test_10k_rrf_query_under_50ms` in `brain/tests/bench_memory_rrf.py` asserting `p95 < 50.0` ms.
  - Add cold + warm `< 15.0` ms DXGI capture assertion in `native/tests/phase5_dxgi_bench.cpp` (pre-initializing device cleanly on startup if needed while keeping `IDXGIOutputDuplication` strictly single-shot per `AGENTS.md` Section 3).
  - Add real-pipe `JarvisBrainWorker` Stage-1 E2E (`< 500 ms`), PTT barge-in pipe cancel delivery (`< 20 ms`), and live idle CPU/RAM/VRAM telemetry gate in `scripts/run_phase_gates.ps1`.
- [ ] **Step 2: Run `scripts\run_phase_gates.ps1` to observe baseline failures / gaps**
- [ ] **Step 3: Implement/optimize any failing gate and update `scripts/run_phase_gates.ps1`**
- [ ] **Step 4: Run final full verification & Wave 5 Adversarial Review**
  - Run: `cmake --build --preset win-release`
  - Run: `ctest --preset win-release-gates`
  - Run: `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short`
  - Run: `powershell -ExecutionPolicy Bypass -File scripts\run_phase_gates.ps1`
  - Inspect `git status --short` and `git diff --stat` and run fresh-context adversarial review against `AGENTS.md`.

---

## Verification Plan

### Automated Tests
1. **Wave 1–5 C++ Build & Tests:**
   - `cmake --build --preset win-release`
   - `ctest --preset win-release-gates`
2. **Python Unit & Integration Benchmarks:**
   - `brain\.venv\Scripts\python.exe -m pytest brain\tests -q --tb=short`
   - `brain\.venv\Scripts\python.exe brain\tests\bench_memory_rrf.py`
3. **End-to-End Phase Gate Script:**
   - `powershell -ExecutionPolicy Bypass -File scripts\run_phase_gates.ps1`

### Manual Verification (Hardware-Dependent)
- Live Ollama (`llama3.2:3b`) + Whisper STT + Piper TTS spoken roundtrip with RTX 3050 GPU Guard triggered by launching an allowlisted workload (`blender.exe` or `nvcc.exe`) to visually confirm `ZERO_VRAM_STANDBY` transition and tray minimize/restore in `MainWindow`.
