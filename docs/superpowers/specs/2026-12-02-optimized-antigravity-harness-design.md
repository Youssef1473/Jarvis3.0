# Optimized Antigravity Harness Integration for Jarvis

**Date:** 2026-12-02  
**Status:** Approved  
**Size:** Small change (tooling setup + verification gate, no runtime feature redesign)

## Intent & Why
Activate the globally installed `optimized_anti_gravity` tooling (`graphify`, `harness-improver`, `repo-bootstrap`, `te`, `orchestration.md`) inside **Jarvis** so future sessions can query C++ ↔ Python boundaries via a persistent knowledge graph, retain empirical failure lessons in `.agents/lessons.md`, and close the unverified Round 2 C++ gap recorded in `.superpowers/sdd/final-fix-report.md`.

## Goals
1. Generate `graphify-out/` (`graph.json`, `GRAPH_REPORT.md`, `graph.html`) covering `native/`, `brain/`, `config/`, and `docs/`.
2. Generate `.agents/repo-map.md` (via `repo-bootstrap`) and `.agents/lessons.md` (via `harness-improver`).
3. Update `scripts/run_phase_gates.ps1` to prefer `brain\.venv\Scripts\python.exe` when present before falling back to `python`.
4. Rebuild `build\win-release` (`native/src/app_controller.cpp`, `native/include/jarvis/guard/gpu_guard.hpp`, `native/src/guard/gpu_guard.cpp`) and run the full `ctest` + `pytest` gate via `te`.

## Non-Goals & Anti-Goals
- Do not modify Jarvis's C++/Python runtime behavior.
- Do not overwrite `AGENTS.md` (preserve existing hardware budgets, IPC contracts, and phase rules).
- Do not run `git init` (user did not opt into initializing git).
- Do not weaken tests or verification gates.

## Constraints
- Confine all file writes to `c:\Users\Youssef\Projects\Jarvis`.
- `C:\Qt\Tools\CMake_64\bin\cmake.exe` previously failed inside the sandbox (`Access is denied`), so native CMake/CTest build & test steps require unsandboxed execution (`BypassSandbox: true`).

## Approaches Considered
1. **Apply active global `optimized_anti_gravity` harness + verification loop to Jarvis (Selected):** Fastest payoff inside workspace boundaries.
2. **Audit external `optimized_anti_gravity` repo first:** Deferred to avoid cross-repo discovery overhead when core harness tools are already active in `~/.gemini/config/`.
3. **Combined repo audit + Jarvis integration:** Deferred for the same reason.

## Decisions Made
- Preserve `.git` uninitialized state (as-is).
- Save this approved design document to `docs/superpowers/specs/2026-12-02-optimized-antigravity-harness-design.md`.
