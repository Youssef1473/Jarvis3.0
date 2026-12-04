from __future__ import annotations

import asyncio
import json
from collections.abc import AsyncIterator
from typing import Any


class OllamaClient:
    """Persistent async Ollama client for llama3.2:3b (num_ctx=4096) with keep_alive: 0 unload."""

    supports_history: bool = True

    def __init__(
        self,
        base_url: str = "http://127.0.0.1:11434",
        model: str = "llama3.2:3b",
        num_ctx: int = 4096,
    ) -> None:
        self._base_url = base_url.rstrip("/")
        self._model = model
        self._num_ctx = num_ctx
        self._client: Any = None
        self._client_lock = asyncio.Lock()
        self._active_tasks: set[asyncio.Task[Any]] = set()
        self.vram_loaded: bool = False
        self.gpu_guard_mode: str = "local_ready"

    def set_gpu_guard_mode(self, mode: str) -> None:
        self.gpu_guard_mode = mode
        if mode != "local_ready":
            self.cancel_active_tasks()

    def cancel_active_tasks(self) -> None:
        for task in list(self._active_tasks):
            if not task.done():
                task.cancel()

    async def _get_client(self) -> Any:
        if self._client is not None:
            return self._client
        async with self._client_lock:
            if self._client is None:
                import httpx  # type: ignore[import-not-found]

                self._client = httpx.AsyncClient(
                    base_url=self._base_url,
                    timeout=30.0,
                    verify=self._base_url.lower().startswith("https://"),
                )
            return self._client

    async def close(self) -> None:
        self.cancel_active_tasks()
        async with self._client_lock:
            if self._client is not None:
                await self._client.aclose()
                self._client = None

    async def warmup(self, max_attempts: int = 20, retry_delay_s: float = 0.5) -> bool:
        """Pre-load the configured model into VRAM, pulling it first if missing."""
        pulled = False
        for attempt in range(max_attempts):
            if self.gpu_guard_mode != "local_ready":
                return False
            try:
                client = await self._get_client()
                resp = await client.post(
                    "/api/generate",
                    json={
                        "model": self._model,
                        "options": {"num_ctx": self._num_ctx},
                    },
                    timeout=60.0,
                )
                if resp.status_code == 200:
                    self.vram_loaded = True
                    return True
                if resp.status_code == 404 and not pulled:
                    pulled = True
                    pull_resp = await client.post(
                        "/api/pull",
                        json={"model": self._model, "stream": False},
                        timeout=600.0,
                    )
                    if pull_resp.status_code == 200:
                        continue
                return False
            except asyncio.CancelledError:
                raise
            except Exception:
                if attempt + 1 >= max_attempts:
                    return False
                await asyncio.sleep(retry_delay_s)
        return False

    async def unload(self, timeout_s: float = 2.0) -> bool:
        """Immediately evict model from VRAM using keep_alive: 0."""
        self.vram_loaded = False
        try:
            client = await self._get_client()
            resp = await asyncio.wait_for(
                client.post(
                    "/api/generate",
                    json={"model": self._model, "keep_alive": 0},
                    timeout=timeout_s,
                ),
                timeout=timeout_s,
            )
            return bool(resp.status_code == 200)
        except asyncio.CancelledError:
            raise
        except Exception:
            return False

    async def stream_chat(
        self,
        prompt: str,
        system_prompt: str,
        history: list[dict[str, str]] | None = None,
    ) -> AsyncIterator[str]:
        if self.gpu_guard_mode != "local_ready":
            raise RuntimeError(
                f"OllamaClient blocked by GPU Guard (mode={self.gpu_guard_mode})"
            )

        current_task = asyncio.current_task()
        if current_task is not None:
            self._active_tasks.add(current_task)
        try:
            client = await self._get_client()
            self.vram_loaded = True
            messages: list[dict[str, str]] = [{"role": "system", "content": system_prompt}]
            if history:
                messages.extend(history)
            messages.append({"role": "user", "content": prompt})
            payload = {
                "model": self._model,
                "stream": True,
                "options": {
                    "num_ctx": self._num_ctx,
                    "repeat_penalty": 1.15,
                    "repeat_last_n": 128,
                    "num_predict": 320,
                },
                "messages": messages,
            }
            async with client.stream("POST", "/api/chat", json=payload) as resp:
                resp.raise_for_status()
                async for line in resp.aiter_lines():
                    if not line:
                        continue
                    obj = json.loads(line)
                    token = str(obj.get("message", {}).get("content", ""))
                    if token:
                        yield token
                    if obj.get("done"):
                        break
        finally:
            if current_task is not None:
                self._active_tasks.discard(current_task)
