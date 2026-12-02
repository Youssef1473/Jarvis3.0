# Project Lessons

- **2026-12-02 | `freshness-gate` stops (cid:1599d6df, hits:23):** Stopped after editing code before running verification. **Fix:** Run the repo's canonical test/lint command before concluding.
- **2026-12-02 | `circuit-breaker` trips (cid:1599d6df, hits:4):** 2+ consecutive command failures occurred. **Fix:** Pause edits after the second failure and isolate root cause with a read-only probe.
