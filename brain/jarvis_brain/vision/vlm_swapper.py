from __future__ import annotations

import asyncio
import base64
from typing import Any, Protocol


class UnloadableClient(Protocol):
    async def unload(self, timeout_s: float = 2.0) -> bool: ...


class VlmSwapper:
    """Unloads llama3.2:3b before running a compact local VLM, then releases VLM VRAM."""

    def __init__(
        self,
        text_llm: UnloadableClient,
        base_url: str = "http://127.0.0.1:11434",
        vlm_model: str = "moondream",
    ) -> None:
        self._text_llm = text_llm
        self._base_url = base_url.rstrip("/")
        self._vlm_model = vlm_model
        self._client: Any = None
        self._client_lock = asyncio.Lock()
        self._active_tasks: set[asyncio.Task[Any]] = set()
        self.vlm_loaded: bool = False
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

                self._client = httpx.AsyncClient(base_url=self._base_url, timeout=60.0)
            return self._client

    async def close(self) -> None:
        self.cancel_active_tasks()
        async with self._client_lock:
            if self._client is not None:
                await self._client.aclose()
                self._client = None

    async def unload_vlm(self, timeout_s: float = 2.0) -> bool:
        self.vlm_loaded = False
        try:
            client = await self._get_client()
            resp = await asyncio.wait_for(
                client.post(
                    "/api/generate",
                    json={"model": self._vlm_model, "keep_alive": 0},
                    timeout=timeout_s,
                ),
                timeout=timeout_s,
            )
            return bool(resp.status_code == 200)
        except asyncio.CancelledError:
            raise
        except Exception:
            return False

    async def infer_single_frame(self, prompt: str, image_bytes: bytes) -> str:
        if self.gpu_guard_mode != "local_ready":
            raise RuntimeError(
                f"VlmSwapper blocked by GPU Guard (mode={self.gpu_guard_mode})"
            )

        current_task = asyncio.current_task()
        if current_task is not None:
            self._active_tasks.add(current_task)
        try:
            await self._text_llm.unload()
            client = await self._get_client()
            encoded = base64.b64encode(image_bytes).decode("ascii")
            self.vlm_loaded = True
            try:
                resp = await client.post(
                    "/api/generate",
                    json={
                        "model": self._vlm_model,
                        "prompt": prompt,
                        "images": [encoded],
                        "stream": False,
                    },
                )
                resp.raise_for_status()
                data = resp.json()
                return str(data.get("response", "")).strip()
            finally:
                await self.unload_vlm()
        finally:
            if current_task is not None:
                self._active_tasks.discard(current_task)
