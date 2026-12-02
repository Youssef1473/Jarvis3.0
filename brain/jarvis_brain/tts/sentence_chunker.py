from __future__ import annotations

from collections.abc import AsyncIterator
from typing import Final


class SentenceChunker:
    """Splits streamed LLM tokens on sentence boundaries or clause breaks after 12 words."""

    _SENTENCE_ENDINGS: Final[tuple[str, ...]] = (".", "!", "?")
    _CLAUSE_BREAKS: Final[tuple[str, ...]] = (",", ";", ":")

    def __init__(self, clause_word_threshold: int = 12) -> None:
        self._clause_word_threshold = clause_word_threshold
        self._buffer: list[str] = []

    def push(self, token: str) -> list[str]:
        if not token:
            return []
        self._buffer.append(token)
        joined = "".join(self._buffer)
        chunks: list[str] = []

        while joined:
            split_idx = self._find_split_index(joined)
            if split_idx < 0:
                break
            chunk = joined[: split_idx + 1].strip()
            if chunk:
                chunks.append(chunk)
            joined = joined[split_idx + 1 :].lstrip()

        self._buffer = [joined] if joined else []
        return chunks

    def flush(self) -> str | None:
        rem = "".join(self._buffer).strip()
        self._buffer.clear()
        return rem if rem else None

    def _find_split_index(self, text: str) -> int:
        for idx, ch in enumerate(text):
            if ch in self._SENTENCE_ENDINGS:
                return idx
            if ch in self._CLAUSE_BREAKS:
                word_count = len(text[:idx].split())
                if word_count >= self._clause_word_threshold:
                    return idx
        return -1


async def iter_sentence_chunks(
    token_stream: AsyncIterator[str],
    clause_word_threshold: int = 12,
) -> AsyncIterator[str]:
    chunker = SentenceChunker(clause_word_threshold=clause_word_threshold)
    async for token in token_stream:
        for chunk in chunker.push(token):
            yield chunk
    tail = chunker.flush()
    if tail is not None:
        yield tail
