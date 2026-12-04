from __future__ import annotations

import re
import sqlite3
from dataclasses import dataclass

import numpy as np

from jarvis_brain.memory.folder_indexer import CpuEmbedder
from jarvis_brain.memory.sqlite_store import get_connection_lock


@dataclass(frozen=True, slots=True)
class SearchHit:
    chunk_id: int
    source_path: str
    content: str
    rrf_score: float


class HybridSearcher:
    """Top-20 FTS5 BM25 + Top-20 cosine vector search merged via RRF (k=60)."""

    def __init__(
        self,
        conn: sqlite3.Connection,
        embedder: CpuEmbedder | None = None,
        rrf_k: int = 60,
    ) -> None:
        self._conn = conn
        self._embedder = embedder or CpuEmbedder()
        self._rrf_k = rrf_k
        self._cached_count: int = -1
        self._cached_version: str | None = None
        self._chunk_ids: np.ndarray | None = None
        self._matrix: np.ndarray | None = None

    def _refresh_vector_index_if_needed(self) -> None:
        ver_row = self._conn.execute(
            "SELECT val FROM meta WHERE key = 'chunks_version'"
        ).fetchone()
        version = str(ver_row["val"]) if ver_row is not None else None
        row = self._conn.execute("SELECT COUNT(*) AS cnt FROM chunks").fetchone()
        count = int(row["cnt"]) if row is not None else 0
        if (
            version is not None
            and version == self._cached_version
            and count == self._cached_count
            and self._matrix is not None
        ):
            return

        if count == 0:
            self._chunk_ids = np.empty(0, dtype=np.int64)
            self._matrix = np.empty((0, self._embedder.dim), dtype=np.float32)
            self._cached_count = 0
            self._cached_version = version
            return

        rows = self._conn.execute("SELECT id, embedding FROM chunks ORDER BY id").fetchall()
        ids = np.empty(len(rows), dtype=np.int64)
        mat = np.empty((len(rows), self._embedder.dim), dtype=np.float32)
        for i, r in enumerate(rows):
            ids[i] = int(r["id"])
            mat[i] = np.frombuffer(r["embedding"], dtype=np.float32, count=self._embedder.dim)

        self._chunk_ids = ids
        self._matrix = mat
        self._cached_count = len(rows)
        self._cached_version = version

    @staticmethod
    def _build_fts_query(query: str) -> str:
        tokens = [tok for tok in re.findall(r"[A-Za-z0-9_]+", query) if tok]
        if not tokens:
            return ""
        quoted = ['"' + tok.replace('"', '""') + '"' for tok in tokens]
        return " OR ".join(quoted)

    def search(self, query: str, top_k: int = 10) -> list[SearchHit]:
        fts_query = self._build_fts_query(query)
        fts_ranks: dict[int, int] = {}
        vec_ranks: dict[int, int] = {}

        with get_connection_lock(self._conn):
            if fts_query:
                fts_rows = self._conn.execute(
                    """
                    SELECT rowid AS id
                    FROM chunks_fts
                    WHERE chunks_fts MATCH ?
                    ORDER BY bm25(chunks_fts)
                    LIMIT 20
                    """,
                    (fts_query,),
                ).fetchall()
                for rank_idx, r in enumerate(fts_rows, start=1):
                    fts_ranks[int(r["id"])] = rank_idx

            self._refresh_vector_index_if_needed()
            if self._matrix is not None and self._chunk_ids is not None and len(self._chunk_ids) > 0:
                q_vec = np.frombuffer(
                    self._embedder.embed_text(query),
                    dtype=np.float32,
                    count=self._embedder.dim,
                )
                sims = self._matrix @ q_vec
                k_vec = min(20, len(sims))
                top_indices = np.argpartition(sims, -k_vec)[-k_vec:]
                ordered = top_indices[np.argsort(sims[top_indices])[::-1]]
                for rank_idx, mat_idx in enumerate(ordered, start=1):
                    vec_ranks[int(self._chunk_ids[int(mat_idx)])] = rank_idx

            candidate_ids = set(fts_ranks.keys()) | set(vec_ranks.keys())
            if not candidate_ids:
                return []

            scored: list[tuple[int, float]] = []
            for cid in candidate_ids:
                score = 0.0
                if cid in fts_ranks:
                    score += 1.0 / (self._rrf_k + fts_ranks[cid])
                if cid in vec_ranks:
                    score += 1.0 / (self._rrf_k + vec_ranks[cid])
                scored.append((cid, score))

            scored.sort(key=lambda item: item[1], reverse=True)
            top_scored = scored[:top_k]

            placeholders = ",".join("?" for _ in top_scored)
            rows = self._conn.execute(
                f"SELECT id, source_path, content FROM chunks WHERE id IN ({placeholders})",
                [cid for cid, _ in top_scored],
            ).fetchall()
            row_map = {int(r["id"]): r for r in rows}

        hits: list[SearchHit] = []
        for cid, score in top_scored:
            r = row_map.get(cid)
            if r is not None:
                hits.append(
                    SearchHit(
                        chunk_id=cid,
                        source_path=str(r["source_path"]),
                        content=str(r["content"]),
                        rrf_score=score,
                    )
                )
        return hits
