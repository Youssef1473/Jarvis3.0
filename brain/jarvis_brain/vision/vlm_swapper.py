from __future__ import annotations

import base64
from typing import Any, Protocol


class UnloadableClient(Protocol):
    async def unload(self) -> bool: ...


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
        self.vlm_loaded: bool = False
        self.gpu_guard_mode: str = "local_ready"

    def set_gpu_guard_mode(self, mode: str) -> None:
        self.gpu_guard_mode = mode

    def _get_client(self) -> Any:
        if self._client is None:
            import httpx  # type: ignore[import-not-found]

            self._client = httpx.AsyncClient(base_url=self._base_url, timeout=60.0)
        return self._client

    async def close(self) -> None:
        if self._client is not None:
            await self._client.aclose()
            self._client = None

    async def unload_vlm(self) -> bool:
        self.vlm_loaded = False
        try:
            client = self._get_client()
            resp = await client.post(
                "/api/generate",
                json={"model": self._vlm_model, "keep_alive": 0},
            )
            return bool(resp.status_code == 200)
        except Exception:
            return False

    async def infer_single_frame(self, prompt: str, image_bytes: bytes) -> str:
        if self.gpu_guard_mode != "local_ready":
            raise RuntimeError(
                f"VlmSwapper blocked by GPU Guard (mode={self.gpu_guard_mode})"
            )

        await self._text_llm.unload()
        client = self._get_client()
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
