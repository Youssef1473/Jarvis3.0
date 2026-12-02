from __future__ import annotations

from collections.abc import AsyncIterator
from dataclasses import dataclass
from typing import Protocol

from jarvis_brain.router.fast_trie import FastCommand, FastCommandTrie

TERSE_SYSTEM_PROMPT = (
    "You are Jarvis. GPU Guard standby is active. "
    "Respond concisely in plain spoken English (1 to 2 sentences maximum, no markdown)."
)
LOCAL_SYSTEM_PROMPT = (
    "You are Jarvis, a helpful, concise male desktop assistant on Windows 11. "
    "Answer the user's actual question directly in natural spoken English without markdown "
    "asterisks or long lists unless explicitly asked. Do not invent system telemetry or "
    "unrelated diagnostics, and keep replies brief (typically 1 to 4 sentences)."
)


class OllamaBackend(Protocol):
    async def unload(self) -> bool: ...
    def stream_chat(self, prompt: str, system_prompt: str) -> AsyncIterator[str]: ...


class GeminiBackend(Protocol):
    def stream_generate(self, prompt: str, system_prompt: str) -> AsyncIterator[str]: ...


class GuardAwareBackend(Protocol):
    def set_gpu_guard_mode(self, mode: str) -> None: ...


@dataclass(frozen=True, slots=True)
class RouteDecision:
    stage: str  # "stage1_trie" | "stage2_ollama" | "stage2_gemini"
    fast_command: FastCommand | None = None
    persona: str = "normal"


class HybridRouter:
    """Stage-1 Trie (<5 ms) + Stage-2 GPU-Guard-aware LLM router."""

    def __init__(
        self,
        trie: FastCommandTrie,
        ollama: OllamaBackend,
        gemini: GeminiBackend,
        vlm_swapper: GuardAwareBackend | None = None,
    ) -> None:
        self._trie = trie
        self._ollama = ollama
        self._gemini = gemini
        self._vlm_swapper = vlm_swapper
        self.gpu_guard_mode: str = "local_ready"

    async def set_gpu_guard_mode(self, mode: str) -> None:
        self.gpu_guard_mode = mode
        if hasattr(self._ollama, "set_gpu_guard_mode"):
            self._ollama.set_gpu_guard_mode(mode)
        if self._vlm_swapper is not None:
            self._vlm_swapper.set_gpu_guard_mode(mode)
        if mode != "local_ready":
            await self._ollama.unload()

    def decide(self, utterance: str, prefer_local: bool = True) -> RouteDecision:
        cmd = self._trie.match(utterance)
        if cmd is not None:
            return RouteDecision(stage="stage1_trie", fast_command=cmd, persona="normal")

        if self.gpu_guard_mode != "local_ready" or not prefer_local:
            return RouteDecision(stage="stage2_gemini", persona="terse")

        return RouteDecision(stage="stage2_ollama", persona="normal")

    async def stream_reply(
        self,
        utterance: str,
        prefer_local: bool = True,
        history: list[dict[str, str]] | None = None,
    ) -> AsyncIterator[str]:
        decision = self.decide(utterance, prefer_local=prefer_local)
        if decision.fast_command is not None:
            yield decision.fast_command.reply_text
            return

        if decision.stage == "stage2_ollama":
            if history and getattr(self._ollama, "supports_history", False):
                async for token in self._ollama.stream_chat(
                    utterance, LOCAL_SYSTEM_PROMPT, history=history  # type: ignore[call-arg]
                ):
                    yield token
            else:
                async for token in self._ollama.stream_chat(utterance, LOCAL_SYSTEM_PROMPT):
                    yield token
            return

        async for token in self._gemini.stream_generate(utterance, TERSE_SYSTEM_PROMPT):
            yield token
