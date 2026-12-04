from __future__ import annotations

import sqlite3
import threading
import weakref
from pathlib import Path


class JarvisConnection(sqlite3.Connection):
    """Weak-referenceable sqlite3.Connection subclass used by Jarvis."""


_LOCKS_GUARD = threading.Lock()
_CONNECTION_LOCKS: weakref.WeakKeyDictionary[sqlite3.Connection, threading.RLock] = (
    weakref.WeakKeyDictionary()
)
_FALLBACK_LOCK = threading.RLock()


def get_connection_lock(conn: sqlite3.Connection) -> threading.RLock:
    """Return the re-entrant lock protecting all operations on ``conn``."""
    with _LOCKS_GUARD:
        try:
            lock = _CONNECTION_LOCKS.get(conn)
            if lock is None:
                lock = threading.RLock()
                _CONNECTION_LOCKS[conn] = lock
            return lock
        except TypeError:
            # Plain C-extension sqlite3.Connection does not support weakref;
            # fall back without retaining strong references or id(conn) keys.
            return _FALLBACK_LOCK


def open_jarvis_db(db_path: Path | str = Path("data/jarvis.db")) -> sqlite3.Connection:
    """Open SQLite WAL database with mmap_size=64MB and initialize all Jarvis tables."""
    path = Path(db_path)
    path.parent.mkdir(parents=True, exist_ok=True)

    conn = sqlite3.connect(str(path), check_same_thread=False, factory=JarvisConnection)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA journal_mode=WAL;")
    conn.execute("PRAGMA synchronous=NORMAL;")
    conn.execute("PRAGMA mmap_size=67108864;")
    conn.execute("PRAGMA temp_store=MEMORY;")

    conn.executescript(
        """
        CREATE TABLE IF NOT EXISTS files (
            path TEXT PRIMARY KEY,
            mtime REAL NOT NULL,
            sha256 TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS chunks (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            source_path TEXT NOT NULL,
            content TEXT NOT NULL,
            embedding BLOB NOT NULL
        );

        CREATE INDEX IF NOT EXISTS idx_chunks_source_path ON chunks(source_path);

        CREATE VIRTUAL TABLE IF NOT EXISTS chunks_fts USING fts5(
            content,
            source_path UNINDEXED,
            content='chunks',
            content_rowid='id'
        );

        CREATE TABLE IF NOT EXISTS meta (
            key TEXT PRIMARY KEY,
            val TEXT NOT NULL
        );

        INSERT OR IGNORE INTO meta(key, val) VALUES ('chunks_version', '0');

        DROP TRIGGER IF EXISTS chunks_ai;
        CREATE TRIGGER chunks_ai AFTER INSERT ON chunks BEGIN
            INSERT INTO chunks_fts(rowid, content, source_path)
            VALUES (new.id, new.content, new.source_path);
            UPDATE meta SET val = CAST(CAST(val AS INTEGER) + 1 AS TEXT) WHERE key = 'chunks_version';
        END;

        DROP TRIGGER IF EXISTS chunks_ad;
        CREATE TRIGGER chunks_ad AFTER DELETE ON chunks BEGIN
            INSERT INTO chunks_fts(chunks_fts, rowid, content, source_path)
            VALUES ('delete', old.id, old.content, old.source_path);
            UPDATE meta SET val = CAST(CAST(val AS INTEGER) + 1 AS TEXT) WHERE key = 'chunks_version';
        END;

        DROP TRIGGER IF EXISTS chunks_au;
        CREATE TRIGGER chunks_au AFTER UPDATE ON chunks BEGIN
            INSERT INTO chunks_fts(chunks_fts, rowid, content, source_path)
            VALUES ('delete', old.id, old.content, old.source_path);
            INSERT INTO chunks_fts(rowid, content, source_path)
            VALUES (new.id, new.content, new.source_path);
            UPDATE meta SET val = CAST(CAST(val AS INTEGER) + 1 AS TEXT) WHERE key = 'chunks_version';
        END;

        CREATE TABLE IF NOT EXISTS audit_log (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp TEXT NOT NULL,
            tier TEXT NOT NULL,
            executable TEXT NOT NULL,
            argv TEXT NOT NULL,
            outcome TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS profile_facts (
            fact_key TEXT PRIMARY KEY,
            fact_value TEXT NOT NULL,
            updated_at TEXT NOT NULL
        );
        """
    )
    conn.commit()
    return conn
