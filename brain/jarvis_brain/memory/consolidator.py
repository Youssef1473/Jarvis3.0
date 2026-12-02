from __future__ import annotations

import re
import sqlite3
from datetime import UTC, datetime
from pathlib import Path

from jarvis_brain.memory.profile_sync import sync_facts_to_markdown

_PREFERENCE_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"\bi\s+prefer\s+(.+)", re.IGNORECASE),
    re.compile(r"\bmy\s+favorite\s+(\w+)\s+is\s+(.+)", re.IGNORECASE),
    re.compile(r"\balways\s+(.+)", re.IGNORECASE),
)


class MemoryConsolidator:
    """Idle-only preference/routine extractor; paused whenever GPU Guard is active."""

    def __init__(
        self,
        conn: sqlite3.Connection,
        profile_path: Path | str = Path("data/user_profile.md"),
    ) -> None:
        self._conn = conn
        self._profile_path = Path(profile_path)

    @staticmethod
    def extract_facts(utterances: list[str]) -> list[tuple[str, str]]:
        extracted: list[tuple[str, str]] = []
        for idx, text in enumerate(utterances):
            cleaned = text.strip().rstrip(".!?")
            if not cleaned:
                continue
            m_fav = _PREFERENCE_PATTERNS[1].search(cleaned)
            if m_fav is not None:
                extracted.append((f"favorite_{m_fav.group(1).lower()}", m_fav.group(2).strip()))
                continue
            m_pref = _PREFERENCE_PATTERNS[0].search(cleaned)
            if m_pref is not None:
                extracted.append((f"preference_{idx + 1}", m_pref.group(1).strip()))
                continue
            m_always = _PREFERENCE_PATTERNS[2].search(cleaned)
            if m_always is not None:
                extracted.append((f"routine_{idx + 1}", m_always.group(1).strip()))
        return extracted

    def consolidate_if_idle(
        self,
        utterances: list[str],
        is_idle: bool,
        gpu_guard_mode: str,
    ) -> int:
        if not is_idle or gpu_guard_mode != "local_ready":
            return 0

        facts = self.extract_facts(utterances)
        if not facts:
            return 0

        now_iso = datetime.now(UTC).isoformat()
        for key, val in facts:
            self._conn.execute(
                """
                INSERT INTO profile_facts(fact_key, fact_value, updated_at)
                VALUES (?, ?, ?)
                ON CONFLICT(fact_key) DO UPDATE SET
                    fact_value = excluded.fact_value,
                    updated_at = excluded.updated_at
                """,
                (key, val, now_iso),
            )
        self._conn.commit()
        sync_facts_to_markdown(self._conn, self._profile_path)
        return len(facts)
