from __future__ import annotations

import asyncio
import inspect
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
    async def unload(self, timeout_s: float = 2.0) -> bool: ...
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
        self._unload_tasks: set[asyncio.Task[None]] = set()

    async def _unload_local_models(self) -> None:
        coros: list[object] = []

        async def _unload_ollama() -> None:
            sig = inspect.signature(self._ollama.unload)
            if "timeout_s" in sig.parameters:
                await asyncio.wait_for(self._ollama.unload(timeout_s=2.0), timeout=2.0)
            else:
                await asyncio.wait_for(self._ollama.unload(), timeout=2.0)

        coros.append(_unload_ollama())

        if self._vlm_swapper is not None and hasattr(self._vlm_swapper, "unload_vlm"):
            unload_vlm = getattr(self._vlm_swapper, "unload_vlm")

            async def _unload_vlm() -> None:
                await asyncio.wait_for(unload_vlm(), timeout=2.0)

            coros.append(_unload_vlm())

        await asyncio.gather(*coros, return_exceptions=True)  # type: ignore[arg-type]

    async def set_gpu_guard_mode(self, mode: str) -> None:
        self.gpu_guard_mode = mode
        if hasattr(self._ollama, "set_gpu_guard_mode"):
            self._ollama.set_gpu_guard_mode(mode)
        if self._vlm_swapper is not None:
            self._vlm_swapper.set_gpu_guard_mode(mode)
        if mode != "local_ready":
            if hasattr(self._ollama, "cancel_active_tasks"):
                self._ollama.cancel_active_tasks()
            if self._vlm_swapper is not None and hasattr(
                self._vlm_swapper, "cancel_active_tasks"
            ):
                getattr(self._vlm_swapper, "cancel_active_tasks")()
            task = asyncio.create_task(self._unload_local_models())
            self._unload_tasks.add(task)
            task.add_done_callback(self._unload_tasks.discard)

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

        sig = inspect.signature(self._gemini.stream_generate)
        if "history" in sig.parameters or any(
            p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values()
        ):
            async for token in self._gemini.stream_generate(
                utterance, TERSE_SYSTEM_PROMPT, history=history  # type: ignore[call-arg]
            ):
                yield token
            return

        async for token in self._gemini.stream_generate(utterance, TERSE_SYSTEM_PROMPT):
            yield token
