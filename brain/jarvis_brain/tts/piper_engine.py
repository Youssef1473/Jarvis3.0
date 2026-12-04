from __future__ import annotations

import asyncio
import math
import re
import struct
import threading
from collections.abc import Callable
from pathlib import Path
from typing import Any

from jarvis_brain.ipc.protocol import MAX_AUDIO_PAYLOAD_BYTES

_MARKDOWN_HEADING_RE = re.compile(r"(?m)^\s{0,3}#{1,6}\s+")
_MARKDOWN_BULLET_RE = re.compile(r"(?m)^\s*[-*+]\s+")
_MARKDOWN_DECORATION_RE = re.compile(r"[`*_~]+")


def sanitize_text_for_speech(text: str) -> str:
    """Strip markdown symbols so TTS does not read formatting characters aloud."""
    cleaned = _MARKDOWN_HEADING_RE.sub("", text)
    cleaned = _MARKDOWN_BULLET_RE.sub("", cleaned)
    cleaned = _MARKDOWN_DECORATION_RE.sub("", cleaned)
    return " ".join(cleaned.split())


class PiperCpuTts:
    """Low-latency CPU Piper TTS engine producing raw mono int16_t PCM."""

    def __init__(
        self,
        model_path: Path | None = None,
        sample_rate: int = 22050,
    ) -> None:
        self._model_path = model_path
        self.sample_rate = sample_rate
        self._voice: Any = None
        self._load_lock = threading.Lock()
        self._load_attempted: bool = False

    def _try_load_voice(self) -> Any:
        if self._voice is not None or self._load_attempted:
            return self._voice
        with self._load_lock:
            if self._voice is not None or self._load_attempted:
                return self._voice
            if self._model_path is None or not self._model_path.exists():
                self._load_attempted = True
                return None
            try:
                from piper.voice import PiperVoice  # type: ignore[import-not-found]

                voice = PiperVoice.load(str(self._model_path))
                # Publish sample_rate before _voice/_load_attempted for lock-free fast-path readers.
                self.sample_rate = int(voice.config.sample_rate)
                self._voice = voice
                self._load_attempted = True
                return self._voice
            except ImportError:
                self._load_attempted = True
                return None

    def synthesize_pcm(self, text: str) -> bytes:
        spoken = sanitize_text_for_speech(text)
        if not spoken:
            return b""
        voice = self._try_load_voice()
        if voice is not None:
            chunks: list[bytes] = []
            if hasattr(voice, "synthesize_stream_raw"):
                for audio_bytes in voice.synthesize_stream_raw(spoken):
                    chunks.append(bytes(audio_bytes))
            else:
                for audio_chunk in voice.synthesize(spoken):
                    chunks.append(bytes(audio_chunk.audio_int16_bytes))
            return b"".join(chunks)

        # Deterministic CPU PCM fallback when Piper ONNX weights are not installed.
        num_samples = min(2048, max(256, len(spoken) * 16))
        samples = [
            int(4000.0 * math.sin(2.0 * math.pi * 330.0 * i / self.sample_rate))
            for i in range(num_samples)
        ]
        return struct.pack(f"<{num_samples}h", *samples)


async def stream_tts_chunks(
    tts: PiperCpuTts,
    chunks: list[str] | Any,
    epoch_id: int,
    active_epoch_fn: Callable[[], int],
    send_audio_fn: Callable[[int, bytes, int, int], Any],
) -> int:
    """Synthesize and stream chunks over jarvis_audio until epoch_id changes."""
    sent_frames = 0
    max_frame_bytes = MAX_AUDIO_PAYLOAD_BYTES - (MAX_AUDIO_PAYLOAD_BYTES % 2)
    async for chunk in chunks:
        if active_epoch_fn() != epoch_id:
            break
        pcm = await asyncio.to_thread(tts.synthesize_pcm, chunk)
        if not pcm or active_epoch_fn() != epoch_id:
            break
        for offset in range(0, len(pcm), max_frame_bytes):
            if active_epoch_fn() != epoch_id:
                return sent_frames
            await send_audio_fn(
                epoch_id,
                pcm[offset : offset + max_frame_bytes],
                tts.sample_rate,
                1,
            )
            sent_frames += 1
    return sent_frames
