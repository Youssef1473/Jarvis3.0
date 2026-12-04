from __future__ import annotations

import json
import os
from collections.abc import AsyncIterator
from typing import Any


class GeminiClient:
    """Async streaming client for gemini-3.5-flash-lite using GEMINI_API_KEY."""

    def __init__(
        self,
        model: str = "gemini-3.5-flash-lite",
        api_key: str | None = None,
    ) -> None:
        self._model = model
        self._api_key = api_key if api_key is not None else os.environ.get("GEMINI_API_KEY", "")
        self._client: Any = None

    def _get_client(self) -> Any:
        if self._client is None:
            import httpx  # type: ignore[import-not-found]

            self._client = httpx.AsyncClient(timeout=30.0)
        return self._client

    async def close(self) -> None:
        if self._client is not None:
            await self._client.aclose()
            self._client = None

    async def stream_generate(
        self,
        prompt: str,
        system_prompt: str,
        history: list[dict[str, str]] | None = None,
    ) -> AsyncIterator[str]:
        if not self._api_key:
            raise RuntimeError("GEMINI_API_KEY is not set")

        client = self._get_client()
        url = (
            f"https://generativelanguage.googleapis.com/v1beta/models/"
            f"{self._model}:streamGenerateContent?alt=sse&key={self._api_key}"
        )
        contents: list[dict[str, Any]] = []
        if history:
            for turn in history:
                content = str(turn.get("content", "")).strip()
                if not content:
                    continue
                raw_role = str(turn.get("role", "user")).strip().lower()
                role = "model" if raw_role in ("assistant", "model") else "user"
                contents.append({"role": role, "parts": [{"text": content}]})
        contents.append({"role": "user", "parts": [{"text": prompt}]})
        body = {
            "systemInstruction": {"parts": [{"text": system_prompt}]},
            "contents": contents,
        }
        async with client.stream("POST", url, json=body) as resp:
            resp.raise_for_status()
            async for line in resp.aiter_lines():
                if not line.startswith("data:"):
                    continue
                raw = line[5:].strip()
                if not raw or raw == "[DONE]":
                    continue
                obj = json.loads(raw)
                for cand in obj.get("candidates", []):
                    for part in cand.get("content", {}).get("parts", []):
                        text = str(part.get("text", ""))
                        if text:
                            yield text
