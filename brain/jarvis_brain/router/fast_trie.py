from __future__ import annotations

import re
from dataclasses import dataclass
from typing import Final


@dataclass(frozen=True, slots=True)
class FastCommand:
    intent: str
    args: dict[str, str]
    reply_text: str


class _TrieNode:
    __slots__ = ("children", "intent")

    def __init__(self) -> None:
        self.children: dict[str, _TrieNode] = {}
        self.intent: str | None = None


class FastCommandTrie:
    """Stage-1 compiled Trie + regex matcher resolving OS commands in < 5 ms."""

    _LEADING_FILLER: Final[re.Pattern[str]] = re.compile(
        r"^(?:hey\s+jarvis|jarvis|please|can\s+you|could\s+you)\s+",
        re.IGNORECASE,
    )
    _VOLUME_SET_RE: Final[re.Pattern[str]] = re.compile(
        r"^(?:set\s+)?volume\s+(?:to\s+)?(\d{1,3})%?$",
        re.IGNORECASE,
    )

    def __init__(self) -> None:
        self._root = _TrieNode()
        self._register_prefixes()

    def _insert(self, prefix_tokens: tuple[str, ...], intent: str) -> None:
        node = self._root
        for tok in prefix_tokens:
            child = node.children.get(tok)
            if child is None:
                child = _TrieNode()
                node.children[tok] = child
            node = child
        node.intent = intent

    def _register_prefixes(self) -> None:
        for verb in ("open", "launch", "start"):
            self._insert((verb,), "open_app")
        for verb in ("close", "quit", "exit"):
            self._insert((verb,), "close_app")
        self._insert(("mute",), "volume_mute")
        self._insert(("unmute",), "volume_unmute")
        self._insert(("volume", "up"), "volume_up")
        self._insert(("volume", "down"), "volume_down")
        self._insert(("increase", "volume"), "volume_up")
        self._insert(("decrease", "volume"), "volume_down")
        for phrase in (("what", "time"), ("current", "time"), ("time",)):
            self._insert(phrase, "get_time")
        for verb in ("find", "locate", "lookup", "search"):
            self._insert((verb,), "file_lookup")

    def match(self, utterance: str) -> FastCommand | None:
        cleaned = utterance.strip().rstrip(".!?")
        while True:
            updated = self._LEADING_FILLER.sub("", cleaned).strip()
            if updated == cleaned:
                break
            cleaned = updated
        if not cleaned:
            return None

        vol_match = self._VOLUME_SET_RE.match(cleaned)
        if vol_match is not None:
            level = max(0, min(100, int(vol_match.group(1))))
            return FastCommand(
                intent="volume_set",
                args={"level": str(level)},
                reply_text=f"Volume set to {level} percent.",
            )

        tokens = cleaned.lower().split()
        node = self._root
        matched_intent: str | None = None
        matched_depth = 0

        for idx, tok in enumerate(tokens):
            child = node.children.get(tok)
            if child is None:
                break
            node = child
            if node.intent is not None:
                matched_intent = node.intent
                matched_depth = idx + 1

        if matched_intent is None:
            return None

        rest = " ".join(cleaned.split()[matched_depth:]).strip()
        if matched_intent == "open_app" and rest:
            return FastCommand("open_app", {"app": rest}, f"Opening {rest}.")
        if matched_intent == "close_app" and rest:
            return FastCommand("close_app", {"app": rest}, f"Closing {rest}.")
        if matched_intent == "file_lookup" and rest:
            return FastCommand("file_lookup", {"query": rest}, f"Looking up {rest}.")
        if matched_intent == "volume_mute":
            return FastCommand("volume_mute", {}, "Audio muted.")
        if matched_intent == "volume_unmute":
            return FastCommand("volume_unmute", {}, "Audio unmuted.")
        if matched_intent == "volume_up":
            return FastCommand("volume_up", {}, "Volume increased.")
        if matched_intent == "volume_down":
            return FastCommand("volume_down", {}, "Volume decreased.")
        if matched_intent == "get_time":
            return FastCommand("get_time", {}, "Checking the current time.")
        return None
