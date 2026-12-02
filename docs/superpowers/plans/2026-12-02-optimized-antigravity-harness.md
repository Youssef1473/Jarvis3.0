# Optimized Antigravity Harness Integration Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Integrate the global `optimized_anti_gravity` harness (`repo-bootstrap`, `harness-improver`, `graphify`, `te`) into Jarvis and run the full C++/Python build and test verification gate.

**Architecture:** Fix `scripts/run_phase_gates.ps1` to resolve the project virtualenv deterministically, generate `.agents/repo-map.md`, `.agents/lessons.md`, and `graphify-out/` without touching `AGENTS.md` or `.git`, and close the unverified Round 2 C++ gap (`app_controller.cpp`, `gpu_guard.hpp`, `gpu_guard.cpp`) via a clean `win-release` CMake build and full `ctest` + `pytest` gate run.

**Tech Stack:** PowerShell, Python 3.12 (`brain\.venv`), `bootstrap_repo.py`, `improve_harness.py`, `graphifyy`, CMake/Ninja/MSVC, Qt 6, Catch2/CTest, pytest, `te` (TokenEconomizer).

**Spec:** [docs/superpowers/specs/2026-12-02-optimized-antigravity-harness-design.md](file:///c:/Users/Youssef/Projects/Jarvis/docs/superpowers/specs/2026-12-02-optimized-antigravity-harness-design.md)

## Global Constraints
- Confine all file writes to `c:\Users\Youssef\Projects\Jarvis`.
- Do NOT overwrite `AGENTS.md` (preserve existing hardware budgets, IPC contracts, and phase rules).
- Do NOT run `git init` or modify Jarvis's C++/Python runtime behavior.
- Do NOT weaken tests or verification assertions.
- Run native CMake/CTest steps (`C:\Qt\Tools\CMake_64\bin\cmake.exe`) with `BypassSandbox: true` if sandbox blocks execution under `C:\Qt\Tools\`.

## Review Focus
- `AGENTS.md` accidentally overwritten by `repo-bootstrap` -> Task 2 explicitly verifies `agents_md_written == false` and preserves `AGENTS.md` byte-for-byte.
- `scripts/run_phase_gates.ps1` invoking system `python` missing `pytest` instead of `brain\.venv\Scripts\python.exe` -> Task 1 adds deterministic venv-first resolution and tests it directly.
- `graphify` indexing `build/` or `brain/.venv/` (bloating graph with third-party deps) -> Task 3 inspects `graphify-out/.graphify_detect.json` counts before extraction and ensures build/venv directories are excluded.
- `harness-improver` writing empty or ungrounded lessons -> Task 2 runs dry-run first, verifies evidence citations in `.agents/lessons.md`, and checks formatting.
- `win-release` CMake/CTest running without MSVC `vcvars64` or `CMAKE_PREFIX_PATH` -> Task 4 dot-sources `scripts/setup_dev.ps1` in the same PowerShell session before `cmake --build` and `run_phase_gates.ps1`.

---

### Task 1: Resolve `brain\.venv` Deterministically in `scripts/run_phase_gates.ps1`

**Files:**
- Modify: `scripts/run_phase_gates.ps1:1-11`

**Interfaces:**
- Consumes: `brain\.venv\Scripts\python.exe` (created by `scripts/setup_dev.ps1`)
- Produces: `scripts/run_phase_gates.ps1` (used by Task 4 full verification gate)

- [ ] **Step 1: Inspect `scripts/run_phase_gates.ps1` behavior today**

Verify line 11 currently invokes bare `python -m pytest brain/tests -q --tb=short` (observed in spec discovery).

- [ ] **Step 2: Update `scripts/run_phase_gates.ps1` to prefer `brain\.venv\Scripts\python.exe`**

Compute `$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")`, check `$VenvPython = Join-Path $RepoRoot "brain\.venv\Scripts\python.exe"`, select `$VenvPython` if `Test-Path $VenvPython` else `"python"`, and invoke `& $PythonExe -m pytest (Join-Path $RepoRoot "brain\tests") -q --tb=short`. Fail immediately (`if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }`) if either `ctest` or `pytest` exits non-zero.

- [ ] **Step 3: Verify Python test invocation via the updated script logic**

Run: `brain\.venv\Scripts\python.exe -m pytest brain/tests -q --tb=short`
Expected: Exit code `0`, all Python unit tests passing.

---

### Task 2: Bootstrap `.agents/repo-map.md` and `.agents/lessons.md`

**Files:**
- Create: `.agents/repo-map.md`
- Create: `.agents/lessons.md`
- Preserve unchanged: `AGENTS.md`

**Interfaces:**
- Consumes: `C:\Users\Youssef\.gemini\config\skills\repo-bootstrap\scripts\bootstrap_repo.py`, `C:\Users\Youssef\.gemini\config\skills\harness-improver\scripts\improve_harness.py`
- Produces: `.agents/repo-map.md`, `.agents/lessons.md`

- [ ] **Step 1: Dry-run `bootstrap_repo.py` and verify `AGENTS.md` is protected**

Run: `python C:\Users\Youssef\.gemini\config\skills\repo-bootstrap\scripts\bootstrap_repo.py --repo . --dry-run --generate-map`
Expected: JSON output with `"agents_md_written": false` and `"skip_reason": "AGENTS.md already exists (use --force to overwrite)"`.

- [ ] **Step 2: Generate `.agents/repo-map.md`**

Run: `python C:\Users\Youssef\.gemini\config\skills\repo-bootstrap\scripts\bootstrap_repo.py --repo . --generate-map`
Expected: `"agents_md_written": false`, `"map_result.repo_map_written": true`, file `.agents/repo-map.md` created (<= 120 lines).

- [ ] **Step 3: Dry-run `improve_harness.py` to inspect mined telemetry and transcripts**

Run: `python C:\Users\Youssef\.gemini\config\skills\harness-improver\scripts\improve_harness.py --repo . --limit 10`
Expected: Exit code `0` with counts of real telemetry events, mined transcripts, failed commands, and proposed lessons.

- [ ] **Step 4: Apply evidence-backed lessons to `.agents/lessons.md`**

Run: `python C:\Users\Youssef\.gemini\config\skills\harness-improver\scripts\improve_harness.py --repo . --limit 10 --apply-lessons`
Inspect `.agents/lessons.md` via `read_file` to verify every entry is concise, deduplicated, and cites observed evidence.

---

### Task 3: Generate Persistent Knowledge Graph (`graphify-out/`)

**Files:**
- Create: `graphify-out/graph.json`, `graphify-out/GRAPH_REPORT.md`, `graphify-out/graph.html` (plus `.graphify_*` sidecars)

**Interfaces:**
- Consumes: `C:\Users\Youssef\.gemini\config\skills\graphify\SKILL.md`, `.gitignore`
- Produces: Queryable `graphify-out/` knowledge graph for `native/`, `brain/`, `config/`, and `docs/`

- [ ] **Step 1: Check whether `graphify` is installed and detect corpus files**

Follow Steps 1–2 of `C:\Users\Youssef\.gemini\config\skills\graphify\SKILL.md`: locate `graphify` Python interpreter (install via `uv`/`pip` only if missing and approved), run `detect(Path('.'), ...)` writing `graphify-out/.graphify_detect.json`, and verify `build/` and `brain/.venv/` are excluded from the detected file list.

- [ ] **Step 2: Run structural AST extraction + semantic extraction (for `docs/` / `AGENTS.md`)**

Run AST extraction (`graphify.extract.extract`) for `native/` + `brain/` code files and semantic extraction (via subagent or inline per `graphify/SKILL.md` Part B) for project markdown docs (`AGENTS.md`, `docs/`), saving `.graphify_ast.json` and `.graphify_semantic.json`.

- [ ] **Step 3: Build graph, cluster communities, and export `GRAPH_REPORT.md` + `graph.html`**

Run `graphify` merge/cluster/report/viz pipeline to produce `graphify-out/graph.json`, `graphify-out/GRAPH_REPORT.md`, and `graphify-out/graph.html`.

- [ ] **Step 4: Smoke-test graph query on Jarvis cross-process boundary**

Run a `graphify` query for `"AppController GpuGuard JarvisBrainWorker"` and verify it returns connected nodes across `native/` and `brain/`.

---

### Task 4: Rebuild Native C++ (`build\win-release`) & Run Full Phase Verification Gate

**Files:**
- Verify (no edits expected): `native/src/app_controller.cpp`, `native/include/jarvis/guard/gpu_guard.hpp`, `native/src/guard/gpu_guard.cpp`, `scripts/run_phase_gates.ps1`

**Interfaces:**
- Consumes: `scripts/setup_dev.ps1`, `scripts/run_phase_gates.ps1`, `CMakePresets.json`
- Produces: Verified `build\win-release` binaries and full `ctest` + `pytest` pass evidence

- [ ] **Step 1: Rebuild `build\win-release` with MSVC + Qt6 environment loaded**

Run (with `BypassSandbox: true` since `C:\Qt\Tools\CMake_64\bin\cmake.exe` is outside the sandbox):
`. .\scripts\setup_dev.ps1; te cmake --build build\win-release`
Expected: Exit code `0`, clean build of `jarvis_core` and all Catch2 test targets (`phase1_*`, `phase2_*`, `phase3_*`, `phase5_*`).

- [ ] **Step 2: Run full CTest + Pytest verification gate**

Run (with `BypassSandbox: true` for `ctest` under `C:\Qt\Tools\`):
`. .\scripts\setup_dev.ps1; te pwsh -NoProfile -File .\scripts\run_phase_gates.ps1 -Preset win-release` (or `powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run_phase_gates.ps1 -Preset win-release`)
Expected: Exit code `0`; all CTest suites and `brain/tests` pytest suites pass with zero skipped/relaxed assertions.
