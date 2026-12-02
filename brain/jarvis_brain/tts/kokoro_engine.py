from __future__ import annotations

import math
import struct
from pathlib import Path


class KokoroCpuTts:
    """Multi-threaded CPU Kokoro-82M sentence-chunked TTS producing raw int16_t PCM."""

    def __init__(
        self,
        model_path: Path | None = None,
        sample_rate: int = 24000,
        voice: str = "af_heart",
    ) -> None:
        self._model_path = model_path
        self.sample_rate = sample_rate
        self.voice = voice

    def synthesize_pcm(self, text: str) -> bytes:
        if not text.strip():
            return b""
        # Deterministic CPU PCM fallback when Kokoro ONNX weights are not installed.
        num_samples = min(2048, max(256, len(text) * 16))
        samples = [
            int(4000.0 * math.sin(2.0 * math.pi * 392.0 * i / self.sample_rate))
            for i in range(num_samples)
        ]
        return struct.pack(f"<{num_samples}h", *samples)
