from __future__ import annotations

import base64
import io
import json
import os
from collections.abc import AsyncIterator
from dataclasses import dataclass
from typing import Any

from jarvis_brain.vision.vlm_swapper import VlmSwapper

_TEXT_OCR_KEYWORDS = (
    "read",
    "error",
    "text",
    "stack trace",
    "traceback",
    "what does it say",
    "copy",
)

_DENSE_UI_KEYWORDS = (
    "multi-window",
    "dense",
    "entire screen",
    "all windows",
    "compare",
    "spreadsheet",
)


@dataclass(frozen=True, slots=True)
class VisionRouteDecision:
    backend: str  # "winrt_ocr" | "local_vlm" | "gemini_webp"
    reason: str


def encode_webp_max_1280(
    bgra_bytes: bytes,
    width: int,
    height: int,
    quality: int = 80,
) -> bytes:
    """Downscale BGRA frame to max 1280 px long edge and encode as WebP (quality 80)."""
    from PIL import Image  # type: ignore[import-not-found]

    img = Image.frombuffer("RGBA", (width, height), bgra_bytes, "raw", "BGRA", 0, 1)
    rgb = img.convert("RGB")
    long_edge = max(width, height)
    if long_edge > 1280:
        scale = 1280.0 / float(long_edge)
        new_size = (max(1, int(round(width * scale))), max(1, int(round(height * scale))))
        rgb = rgb.resize(new_size, Image.Resampling.LANCZOS)

    out = io.BytesIO()
    rgb.save(out, format="WEBP", quality=quality)
    return out.getvalue()


class VisionRouter:
    """Routes on-demand screen queries across WinRT OCR, local VLM swap, and Gemini WebP."""

    def __init__(
        self,
        vlm_swapper: VlmSwapper | None = None,
        gemini_model: str = "gemini-3.5-flash-lite",
        api_key: str | None = None,
    ) -> None:
        self._vlm_swapper = vlm_swapper
        self._gemini_model = gemini_model
        self._api_key = api_key if api_key is not None else os.environ.get("GEMINI_API_KEY", "")

    @staticmethod
    def decide_route(
        query: str,
        gpu_guard_mode: str,
        prefer_local_vlm: bool = False,
        has_ocr_text: bool = True,
    ) -> VisionRouteDecision:
        q_lower = query.lower()
        if has_ocr_text and any(kw in q_lower for kw in _TEXT_OCR_KEYWORDS):
            return VisionRouteDecision("winrt_ocr", "Text/error query resolved via 0-VRAM WinRT OCR")

        if gpu_guard_mode != "local_ready":
            return VisionRouteDecision("gemini_webp", "GPU Guard active; routing to Gemini WebP")

        if any(kw in q_lower for kw in _DENSE_UI_KEYWORDS) or not prefer_local_vlm:
            return VisionRouteDecision("gemini_webp", "Dense/cloud visual query via Gemini WebP")

        return VisionRouteDecision("local_vlm", "Local visual UI query via VlmSwapper")

    async def stream_gemini_webp(
        self,
        query: str,
        webp_bytes: bytes,
    ) -> AsyncIterator[str]:
        if not self._api_key:
            raise RuntimeError("GEMINI_API_KEY is not set")

        import httpx  # type: ignore[import-not-found]

        url = (
            f"https://generativelanguage.googleapis.com/v1beta/models/"
            f"{self._gemini_model}:streamGenerateContent?alt=sse&key={self._api_key}"
        )
        body: dict[str, Any] = {
            "contents": [
                {
                    "role": "user",
                    "parts": [
                        {"text": query},
                        {
                            "inlineData": {
                                "mimeType": "image/webp",
                                "data": base64.b64encode(webp_bytes).decode("ascii"),
                            }
                        },
                    ],
                }
            ]
        }
        async with httpx.AsyncClient(timeout=30.0) as client:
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
