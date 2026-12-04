from __future__ import annotations

import shutil
import sys
import tempfile
import time
from pathlib import Path

BRAIN_ROOT = Path(__file__).resolve().parents[1]
if str(BRAIN_ROOT) not in sys.path:
    sys.path.insert(0, str(BRAIN_ROOT))

from jarvis_brain.memory.consolidator import MemoryConsolidator
from jarvis_brain.memory.folder_indexer import CpuEmbedder, FolderIndexer
from jarvis_brain.memory.hybrid_search import HybridSearcher
from jarvis_brain.memory.profile_sync import sync_markdown_to_sqlite
from jarvis_brain.memory.sqlite_store import open_jarvis_db


def bench_10k_rrf_query() -> dict[str, float]:
    tmp_db_dir = Path(tempfile.mkdtemp(prefix="jarvis_rrf_"))
    conn = None
    try:
        conn = open_jarvis_db(tmp_db_dir / "jarvis.db")
        embedder = CpuEmbedder()

        rows = []
        for i in range(10_000):
            content = (
                f"Chunk {i}: Jarvis local-first Windows 11 assistant architecture "
                f"module_{i % 50} telemetry latency optimization."
            )
            emb = embedder.embed_text(content)
            rows.append((f"docs/file_{i % 200}.md", content, emb))

        conn.executemany(
            "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
            rows,
        )
        conn.commit()

        searcher = HybridSearcher(conn, embedder=embedder)
        # Warm vector index cache once
        warm_hits = searcher.search("Jarvis latency optimization module_7", top_k=10)
        assert len(warm_hits) > 0

        queries = [
            "Jarvis latency optimization module_7",
            "Windows 11 assistant architecture module_12",
            "local-first telemetry module_25",
            "architecture optimization module_3",
            "Jarvis module_41 latency",
        ]
        latencies_ms: list[float] = []
        for _ in range(10):
            for q in queries:
                t0 = time.perf_counter()
                hits = searcher.search(q, top_k=10)
                t1 = time.perf_counter()
                assert len(hits) > 0
                latencies_ms.append((t1 - t0) * 1000.0)

        latencies_ms.sort()
        p50_ms = latencies_ms[(len(latencies_ms) - 1) * 50 // 100]
        p95_ms = latencies_ms[(len(latencies_ms) - 1) * 95 // 100]

        assert p95_ms < 50.0, f"10k RRF p95={p95_ms:.3f} ms >= 50.0 ms"
        return {"p50_ms": p50_ms, "p95_ms": p95_ms}
    finally:
        if conn is not None:
            conn.close()
        shutil.rmtree(tmp_db_dir, ignore_errors=True)


def bench_500_file_unchanged_reindex() -> float:
    tmp_root = Path(tempfile.mkdtemp(prefix="jarvis_idx_"))
    tmp_db_dir = Path(tempfile.mkdtemp(prefix="jarvis_idx_db_"))
    try:
        for i in range(500):
            (tmp_root / f"note_{i:03d}.txt").write_text(
                f"Sample workspace note {i} for incremental SHA-256 indexing.",
                encoding="utf-8",
            )

        conn = open_jarvis_db(tmp_db_dir / "idx.db")
        indexer = FolderIndexer(conn)

        first = indexer.index_folder(tmp_root)
        assert first.indexed_files >= 500

        t0 = time.perf_counter()
        second = indexer.index_folder(tmp_root)
        t1 = time.perf_counter()
        reindex_ms = (t1 - t0) * 1000.0
        conn.close()

        assert second.skipped_unchanged >= 500
        assert second.indexed_files == 0
        assert reindex_ms < 200.0, f"Unchanged 500-file reindex={reindex_ms:.2f} ms >= 200 ms"
        return reindex_ms
    finally:
        shutil.rmtree(tmp_root, ignore_errors=True)
        shutil.rmtree(tmp_db_dir, ignore_errors=True)


def test_consolidator_and_profile_sync() -> None:
    tmp_root = Path(tempfile.mkdtemp(prefix="jarvis_prof_"))
    try:
        conn = open_jarvis_db(tmp_root / "prof.db")
        profile_md = tmp_root / "user_profile.md"
        consolidator = MemoryConsolidator(conn, profile_path=profile_md)

        # Must pause when GPU Guard is active or system is not idle
        assert consolidator.consolidate_if_idle(
            ["I prefer concise answers"], is_idle=False, gpu_guard_mode="local_ready"
        ) == 0
        assert consolidator.consolidate_if_idle(
            ["I prefer concise answers"], is_idle=True, gpu_guard_mode="zero_vram"
        ) == 0

        # Runs when idle and LOCAL_READY
        added = consolidator.consolidate_if_idle(
            ["I prefer dark mode", "My favorite editor is Neovim"],
            is_idle=True,
            gpu_guard_mode="local_ready",
        )
        assert added == 2
        assert profile_md.exists()

        # Simulate UI edit to user_profile.md and sync back to SQLite
        profile_md.write_text(
            "# Jarvis User Profile\n\n- **favorite_editor**: VS Code\n",
            encoding="utf-8",
        )
        synced = sync_markdown_to_sqlite(conn, profile_md)
        assert synced == 1
        row = conn.execute(
            "SELECT fact_value FROM profile_facts WHERE fact_key = 'favorite_editor'"
        ).fetchone()
        assert row is not None and row["fact_value"] == "VS Code"
        conn.close()
    finally:
        shutil.rmtree(tmp_root, ignore_errors=True)


def test_10k_rrf_query_under_50ms() -> None:
    metrics = bench_10k_rrf_query()
    assert metrics["p95_ms"] < 50.0, f"10k RRF p95={metrics['p95_ms']:.3f} ms >= 50.0 ms"


def test_500_file_unchanged_reindex_under_200ms() -> None:
    reindex_ms = bench_500_file_unchanged_reindex()
    assert reindex_ms < 200.0, f"Unchanged 500-file reindex={reindex_ms:.2f} ms >= 200 ms"


if __name__ == "__main__":
    rrf = bench_10k_rrf_query()
    reindex_ms = bench_500_file_unchanged_reindex()
    test_consolidator_and_profile_sync()
    print(
        f"10k RRF Hybrid Query: p50={rrf['p50_ms']:.3f} ms, p95={rrf['p95_ms']:.3f} ms (gate < 50 ms)"
    )
    print(f"500-file unchanged re-index: {reindex_ms:.3f} ms (gate < 200 ms)")
    print("Consolidator & atomic profile sync: PASSED")
