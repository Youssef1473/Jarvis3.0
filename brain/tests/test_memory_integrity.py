from __future__ import annotations

import concurrent.futures
import gc
import struct
from pathlib import Path

from jarvis_brain.memory.consolidator import MemoryConsolidator
from jarvis_brain.memory.folder_indexer import CpuEmbedder
from jarvis_brain.memory.hybrid_search import HybridSearcher
from jarvis_brain.memory.profile_sync import sync_markdown_to_sqlite
from jarvis_brain.memory.sqlite_store import (
    _CONNECTION_LOCKS,
    get_connection_lock,
    open_jarvis_db,
)


class _SemanticTestEmbedder(CpuEmbedder):
    """Deterministic embedder where 'semantic_probe' aligns with 'zephyr quantum'."""

    def embed_text(self, text: str) -> bytes:
        vec = [0.0] * self.dim
        low = text.lower()
        if "zephyr" in low or "semantic_probe" in low:
            vec[0] = 1.0
        elif "alpha" in low:
            vec[1] = 1.0
        else:
            vec[2] = 1.0
        return struct.pack(f"<{self.dim}f", *vec)


def test_fts5_boolean_keywords_do_not_crash(tmp_path: Path) -> None:
    conn = open_jarvis_db(tmp_path / "fts.db")
    try:
        embedder = CpuEmbedder()
        content = "This document mentions quoted keywords and near matches."
        conn.execute(
            "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
            ("doc.txt", content, embedder.embed_text(content)),
        )
        conn.commit()

        searcher = HybridSearcher(conn, embedder=embedder)
        hits = searcher.search('NOT AND OR NEAR "quoted*"', top_k=5)
        assert isinstance(hits, list)
    finally:
        conn.close()


def test_hybrid_search_cache_invalidates_on_same_count_edit(tmp_path: Path) -> None:
    conn = open_jarvis_db(tmp_path / "cache.db")
    try:
        embedder = _SemanticTestEmbedder()
        c1 = "alpha apples orchard harvest"
        c2 = "bravo bananas tropical smoothie"
        conn.execute(
            "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
            ("a.txt", c1, embedder.embed_text(c1)),
        )
        conn.execute(
            "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
            ("b.txt", c2, embedder.embed_text(c2)),
        )
        conn.commit()

        searcher = HybridSearcher(conn, embedder=embedder)
        initial_hits = searcher.search("apples orchard", top_k=5)
        assert initial_hits and initial_hits[0].source_path == "a.txt"

        # Delete one chunk and insert a different chunk so COUNT(*) remains 2
        conn.execute("DELETE FROM chunks WHERE source_path = ?", ("b.txt",))
        c3 = "zephyr quantum entanglement photonics"
        conn.execute(
            "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
            ("c.txt", c3, embedder.embed_text(c3)),
        )
        conn.commit()

        # Query has no FTS5 overlap with c3; only refreshed vector cache can rank c3 first.
        updated_hits = searcher.search("semantic_probe", top_k=5)
        assert updated_hits
        assert updated_hits[0].source_path == "c.txt"
        assert updated_hits[0].content == c3
    finally:
        conn.close()


def test_consolidator_preserves_facts_across_batches(tmp_path: Path) -> None:
    conn = open_jarvis_db(tmp_path / "facts.db")
    profile_md = tmp_path / "user_profile.md"
    try:
        consolidator = MemoryConsolidator(conn, profile_path=profile_md)
        added1 = consolidator.consolidate_if_idle(
            ["I prefer dark mode"],
            is_idle=True,
            gpu_guard_mode="local_ready",
        )
        added2 = consolidator.consolidate_if_idle(
            ["I prefer concise answers"],
            is_idle=True,
            gpu_guard_mode="local_ready",
        )
        assert added1 == 1
        assert added2 == 1

        rows = conn.execute(
            "SELECT fact_key, fact_value FROM profile_facts ORDER BY fact_value"
        ).fetchall()
        values = {str(r["fact_value"]) for r in rows}
        assert "dark mode" in values
        assert "concise answers" in values
        assert len(rows) == 2
    finally:
        conn.close()


def test_concurrent_sqlite_threads_under_lock(tmp_path: Path) -> None:
    conn = open_jarvis_db(tmp_path / "concurrent.db")
    profile_md = tmp_path / "user_profile.md"
    profile_md.write_text("# Jarvis User Profile\n\n- **theme**: dark\n", encoding="utf-8")
    try:
        embedder = CpuEmbedder()
        for i in range(5):
            txt = f"concurrent test chunk {i} with telemetry data"
            conn.execute(
                "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
                (f"doc_{i}.txt", txt, embedder.embed_text(txt)),
            )
        conn.commit()

        searcher = HybridSearcher(conn, embedder=embedder)
        consolidator = MemoryConsolidator(conn, profile_path=profile_md)

        def worker(tid: int) -> None:
            for it in range(50):
                mode = (tid + it) % 3
                if mode == 0:
                    hits = searcher.search("telemetry data", top_k=3)
                    assert isinstance(hits, list)
                elif mode == 1:
                    consolidator.consolidate_if_idle(
                        [f"I prefer setting_{tid}_{it}"],
                        is_idle=True,
                        gpu_guard_mode="local_ready",
                    )
                else:
                    sync_markdown_to_sqlite(conn, profile_md)

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            futures = [pool.submit(worker, tid) for tid in range(8)]
            for fut in futures:
                fut.result()
    finally:
        conn.close()


def test_connection_locks_evicted_after_connection_gc(tmp_path: Path) -> None:
    gc.collect()
    locks_seen: list[object] = []
    for idx in range(5):
        conn = open_jarvis_db(tmp_path / f"temp_{idx}.db")
        try:
            lock = get_connection_lock(conn)
            assert get_connection_lock(conn) is lock
            assert conn in _CONNECTION_LOCKS
            locks_seen.append(lock)
        finally:
            conn.close()
        del conn

    gc.collect()
    assert len({id(lk) for lk in locks_seen}) == 5
    assert len(_CONNECTION_LOCKS) == 0
