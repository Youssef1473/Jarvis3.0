from __future__ import annotations

import ctypes
import os
import re
import sqlite3
from datetime import UTC, datetime
from pathlib import Path

from jarvis_brain.memory.sqlite_store import get_connection_lock

_GENERIC_WRITE = 0x40000000
_CREATE_ALWAYS = 2
_FILE_ATTRIBUTE_NORMAL = 0x80
_INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
_REPLACEFILE_WRITE_THROUGH = 0x00000001

_FACT_LINE_RE = re.compile(r"^\s*-\s+\*\*(.+?)\*\*:\s*(.+?)\s*$")


def atomic_write_win32(target_path: Path | str, content_utf8: str) -> None:
    """Atomic file write using Win32 WriteFile -> FlushFileBuffers -> ReplaceFileW."""
    target = Path(target_path)
    target.parent.mkdir(parents=True, exist_ok=True)
    tmp = target.with_suffix(target.suffix + ".tmp")
    data = content_utf8.encode("utf-8")

    if os.name != "nt":
        tmp.write_bytes(data)
        os.replace(tmp, target)
        return

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    handle = kernel32.CreateFileW(
        str(tmp),
        _GENERIC_WRITE,
        0,
        None,
        _CREATE_ALWAYS,
        _FILE_ATTRIBUTE_NORMAL,
        None,
    )
    if handle == _INVALID_HANDLE_VALUE:
        raise ctypes.WinError(ctypes.get_last_error())

    try:
        written = ctypes.c_uint32(0)
        buf = ctypes.create_string_buffer(data, len(data))
        ok = kernel32.WriteFile(
            handle,
            buf,
            ctypes.c_uint32(len(data)),
            ctypes.byref(written),
            None,
        )
        if not ok or written.value != len(data):
            raise ctypes.WinError(ctypes.get_last_error())
        if not kernel32.FlushFileBuffers(handle):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel32.CloseHandle(handle)

    if target.exists():
        ok = kernel32.ReplaceFileW(
            str(target),
            str(tmp),
            None,
            _REPLACEFILE_WRITE_THROUGH,
            None,
            None,
        )
        if not ok:
            raise ctypes.WinError(ctypes.get_last_error())
    else:
        os.replace(tmp, target)


def render_profile_markdown(facts: list[tuple[str, str]]) -> str:
    lines = ["# Jarvis User Profile", ""]
    for key, val in sorted(facts, key=lambda item: item[0].lower()):
        lines.append(f"- **{key}**: {val}")
    lines.append("")
    return "\n".join(lines)


def sync_facts_to_markdown(
    conn: sqlite3.Connection,
    md_path: Path | str = Path("data/user_profile.md"),
) -> None:
    with get_connection_lock(conn):
        rows = conn.execute(
            "SELECT fact_key, fact_value FROM profile_facts ORDER BY fact_key"
        ).fetchall()
        facts = [(str(r["fact_key"]), str(r["fact_value"])) for r in rows]
        atomic_write_win32(md_path, render_profile_markdown(facts))


def sync_markdown_to_sqlite(
    conn: sqlite3.Connection,
    md_path: Path | str = Path("data/user_profile.md"),
) -> int:
    path = Path(md_path)
    with get_connection_lock(conn):
        if not path.exists():
            return 0

        text = path.read_text(encoding="utf-8")
        now_iso = datetime.now(UTC).isoformat()
        parsed: dict[str, str] = {}
        for line in text.splitlines():
            m = _FACT_LINE_RE.match(line)
            if m is not None:
                parsed[m.group(1).strip()] = m.group(2).strip()

        conn.execute("DELETE FROM profile_facts")
        for key, val in parsed.items():
            conn.execute(
                """
                INSERT INTO profile_facts(fact_key, fact_value, updated_at)
                VALUES (?, ?, ?)
                """,
                (key, val, now_iso),
            )
        conn.commit()
        return len(parsed)
