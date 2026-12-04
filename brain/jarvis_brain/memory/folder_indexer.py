from __future__ import annotations

import hashlib
import logging
import os
import sqlite3
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

from jarvis_brain.memory.sqlite_store import get_connection_lock

logger = logging.getLogger(__name__)


class CpuEmbedder:
    """CPU embedder wiring ONNX Runtime when model is configured, else logged fallback."""

    def __init__(
        self,
        model_path: Path | None = None,
        dim: int = 64,
    ) -> None:
        self._model_path = model_path
        self.dim = dim
        self._session: Any = None
        self._warned_fallback: bool = False

    def _try_load_onnx(self) -> Any:
        if self._session is not None:
            return self._session
        if self._model_path is None or not self._model_path.exists():
            return None
        try:
            import onnxruntime as ort  # type: ignore[import-not-found]

            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 2
            self._session = ort.InferenceSession(
                str(self._model_path),
                sess_options=opts,
                providers=["CPUExecutionProvider"],
            )
            return self._session
        except ImportError:
            return None

    def embed_text(self, text: str) -> bytes:
        session = self._try_load_onnx()
        if session is not None:
            try:
                token_ids = [
                    (int.from_bytes(
                        hashlib.blake2b(tok.encode("utf-8"), digest_size=4).digest(),
                        "little",
                    ) % 30000) + 1
                    for tok in text.lower().split()[:128]
                ] or [0]
                ids_arr = np.array([token_ids], dtype=np.int64)
                mask_arr = np.ones_like(ids_arr, dtype=np.int64)
                inputs = {
                    session.get_inputs()[0].name: ids_arr,
                }
                if len(session.get_inputs()) > 1:
                    inputs[session.get_inputs()[1].name] = mask_arr
                outputs = session.run(None, inputs)
                emb = np.asarray(outputs[0], dtype=np.float32).reshape(-1)[: self.dim]
                norm = float(np.linalg.norm(emb))
                if norm > 0.0:
                    emb = emb / norm
                return emb.tobytes()
            except Exception as exc:
                logger.warning("ONNX embedding inference failed (%s); falling back to hash", exc)

        if not self._warned_fallback:
            logger.warning(
                "CpuEmbedder operating in deterministic blake2b hash fallback mode "
                "(no ONNX embedding model loaded at %s)",
                self._model_path,
            )
            self._warned_fallback = True

        vec = np.zeros(self.dim, dtype=np.float32)
        for token in text.lower().split():
            digest = hashlib.blake2b(token.encode("utf-8"), digest_size=8).digest()
            idx = int.from_bytes(digest[:4], "little") % self.dim
            sign = 1.0 if (digest[4] & 1) == 0 else -1.0
            vec[idx] += sign
        norm = float(np.linalg.norm(vec))
        if norm > 0.0:
            vec /= norm
        return vec.tobytes()


@dataclass(frozen=True, slots=True)
class IndexStats:
    scanned_files: int
    skipped_unchanged: int
    indexed_files: int
    indexed_chunks: int


def _compute_file_sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            block = f.read(65536)
            if not block:
                break
            h.update(block)
    return h.hexdigest()


def _iter_files_fast(root: str) -> list[tuple[str, float]]:
    results: list[tuple[str, float]] = []
    stack = [root]
    while stack:
        current = stack.pop()
        with os.scandir(current) as it:
            for entry in it:
                if entry.is_dir(follow_symlinks=False):
                    stack.append(entry.path)
                elif entry.is_file(follow_symlinks=False):
                    results.append((entry.path, entry.stat(follow_symlinks=False).st_mtime))
    return results


def _chunk_text(text: str, max_chars: int = 800) -> list[str]:
    stripped = text.strip()
    if not stripped:
        return []
    return [stripped[i : i + max_chars] for i in range(0, len(stripped), max_chars)]


class FolderIndexer:
    """Incremental SHA-256 on-demand folder scanner skipping unchanged (path, mtime, sha256) rows."""

    def __init__(
        self,
        conn: sqlite3.Connection,
        embedder: CpuEmbedder | None = None,
    ) -> None:
        self._conn = conn
        self._embedder = embedder or CpuEmbedder()

    def index_folder(self, folder: Path | str) -> IndexStats:
        with get_connection_lock(self._conn):
            existing: dict[str, tuple[float, str]] = {
                row["path"]: (float(row["mtime"]), str(row["sha256"]))
                for row in self._conn.execute("SELECT path, mtime, sha256 FROM files")
            }

        scanned = 0
        skipped = 0
        indexed_files = 0
        indexed_chunks = 0

        entries = _iter_files_fast(str(folder))
        for file_path, mtime in entries:
            if file_path.endswith((".db", ".db-wal", ".db-shm")):
                continue
            scanned += 1
            try:
                sha256 = _compute_file_sha256(file_path)
            except OSError:
                continue
            prev = existing.get(file_path)
            if prev is not None and prev[0] == mtime and prev[1] == sha256:
                skipped += 1
                continue

            try:
                content = Path(file_path).read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue

            chunks = _chunk_text(content)
            chunk_rows = [
                (file_path, chunk, self._embedder.embed_text(chunk))
                for chunk in chunks
            ]
            with get_connection_lock(self._conn):
                self._conn.execute("DELETE FROM chunks WHERE source_path = ?", (file_path,))
                if chunk_rows:
                    self._conn.executemany(
                        "INSERT INTO chunks(source_path, content, embedding) VALUES (?, ?, ?)",
                        chunk_rows,
                    )
                self._conn.execute(
                    """
                    INSERT INTO files(path, mtime, sha256) VALUES (?, ?, ?)
                    ON CONFLICT(path) DO UPDATE SET mtime = excluded.mtime, sha256 = excluded.sha256
                    """,
                    (file_path, mtime, sha256),
                )
            indexed_chunks += len(chunk_rows)
            indexed_files += 1

        if indexed_files > 0:
            with get_connection_lock(self._conn):
                self._conn.commit()

        return IndexStats(
            scanned_files=scanned,
            skipped_unchanged=skipped,
            indexed_files=indexed_files,
            indexed_chunks=indexed_chunks,
        )
