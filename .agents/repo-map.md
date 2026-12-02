<!-- graphify_head_sha: 0000000 | generated_utc: 2026-12-02T13:39:38Z | stale_after_commits: 10 -->
# Repository Architecture Map

> Generated from `graphify-out/GRAPH_REPORT.md` (123 files, 1,883 nodes, 3,429 edges, 124 communities).

## Subsystems & Directory Structure
| Subsystem | Files | Role |
| :--- | :---: | :--- |
| `native/` | 60 code + 1 CMake | Process A (`jarvis_core.exe`): WASAPI, VAD/wakeword, IOCP pipes, GpuGuard, 3-Tier Sandbox, DXGI/OCR, Qt6 UI |
| `brain/` | 26 code | Process B (`jarvis_brain`): STT, FastCommandTrie/Ollama/Gemini router, Piper/Kokoro TTS, SQLite WAL RRF memory |
| `config/` | 4 JSON | `allowlist.json`, `gpu_watchlist.json`, `privacy_blocklist.json`, `wake_words.json` |
| `data/` & `models/` | 4 + 5 | SQLite WAL DB, `user_profile.md`, Piper ONNX voices + manifest |
| `scripts/` | 3 PS1 | `setup_dev.ps1`, `run_phase_gates.ps1`, `package_release.ps1` |
| `docs/` & `.agents/` | 4 + 2 | Specs, plans, architecture map, and harness lessons |

## God Nodes (High Centrality)
| Symbol | Degree | Community Hub |
| :--- | :---: | :--- |
| `AppController` | 106 | AppController Core Orchestration |
| `NamedPipeServer` | 76 | Overlapped IOCP Pipe Server |
| `JarvisBrainWorker` | 62 | JarvisBrainWorker Turn Lifecycle |
| `GpuGuard` | 56 | GpuGuard State & Timers |
| `VadWakeword` | 53 | VAD & Wake-Word Detection |
| `WasapiRender` | 49 | Audio Capture & Barge-In |
| `PolicyEngine` | 49 | 3-Tier Policy Engine |
| `ProcessWatcher` | 39 | GPU Guard Process Watchlist |
| `MainWindow` | 37 | Qt6 MainWindow Companion UI |
| `BargeInController` | 36 | Audio Capture & Barge-In |

## Key Architectural Invariants
- Query `graphify-out/graph.json` (`graphify query "<question>"`) before multi-file exploratory reads across `native/` and `brain/`.
- High-centrality God Nodes (`AppController`, `NamedPipeServer`, `JarvisBrainWorker`, `GpuGuard`) sit on cross-process/thread boundaries; inspect callers and `AGENTS.md` invariants before editing.
- Keep `.agents/repo-map.md` and `graphify-out/` refreshed (`graphify . --update`) after major edits.
