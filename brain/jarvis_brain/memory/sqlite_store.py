from __future__ import annotations

import sqlite3
from pathlib import Path


def open_jarvis_db(db_path: Path | str = Path("data/jarvis.db")) -> sqlite3.Connection:
    """Open SQLite WAL database with mmap_size=64MB and initialize all Jarvis tables."""
    path = Path(db_path)
    path.parent.mkdir(parents=True, exist_ok=True)

    conn = sqlite3.connect(str(path), check_same_thread=False)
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

        CREATE TRIGGER IF NOT EXISTS chunks_ai AFTER INSERT ON chunks BEGIN
            INSERT INTO chunks_fts(rowid, content, source_path)
            VALUES (new.id, new.content, new.source_path);
        END;

        CREATE TRIGGER IF NOT EXISTS chunks_ad AFTER DELETE ON chunks BEGIN
            INSERT INTO chunks_fts(chunks_fts, rowid, content, source_path)
            VALUES ('delete', old.id, old.content, old.source_path);
        END;

        CREATE TRIGGER IF NOT EXISTS chunks_au AFTER UPDATE ON chunks BEGIN
            INSERT INTO chunks_fts(chunks_fts, rowid, content, source_path)
            VALUES ('delete', old.id, old.content, old.source_path);
            INSERT INTO chunks_fts(rowid, content, source_path)
            VALUES (new.id, new.content, new.source_path);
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
