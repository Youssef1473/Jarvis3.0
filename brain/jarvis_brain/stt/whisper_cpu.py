from __future__ import annotations

import array
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any


@dataclass(frozen=True, slots=True)
class TranscriptionResult:
    epoch_id: int
    text: str
    aborted: bool = False


class WhisperCpuStt:
    """English-only int8 quantized CPU STT (faster-whisper) with epoch_id abort."""

    def __init__(
        self,
        model_size: str = "tiny.en",
        cpu_threads: int = 4,
    ) -> None:
        self._model_size = model_size
        self._cpu_threads = cpu_threads
        self._model: Any = None

    def _ensure_model(self) -> Any:
        if self._model is not None:
            return self._model
        try:
            from faster_whisper import WhisperModel  # type: ignore[import-not-found]
        except ImportError as exc:
            raise RuntimeError(
                "faster-whisper is required for CPU STT (device='cpu', compute_type='int8')"
            ) from exc

        self._model = WhisperModel(
            self._model_size,
            device="cpu",
            compute_type="int8",
            cpu_threads=self._cpu_threads,
        )
        return self._model

    @staticmethod
    def pcm16_to_float32_list(pcm_bytes: bytes) -> list[float]:
        samples = array.array("h")
        samples.frombytes(pcm_bytes)
        return [s / 32768.0 for s in samples]

    def transcribe(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        active_epoch_fn: Callable[[], int],
    ) -> TranscriptionResult:
        """Transcribe 16 kHz mono int16 PCM; aborts immediately if epoch_id changes."""
        if active_epoch_fn() != epoch_id or not pcm_bytes:
            return TranscriptionResult(epoch_id=epoch_id, text="", aborted=True)

        model = self._ensure_model()
        if active_epoch_fn() != epoch_id:
            return TranscriptionResult(epoch_id=epoch_id, text="", aborted=True)

        try:
            import numpy as np  # type: ignore[import-not-found]

            audio_arr: Any = np.frombuffer(pcm_bytes, dtype=np.int16).astype(np.float32) / 32768.0
        except ImportError:
            audio_arr = self.pcm16_to_float32_list(pcm_bytes)

        segments, _ = model.transcribe(
            audio_arr,
            language="en",
            beam_size=1,
            vad_filter=False,
        )

        parts: list[str] = []
        for seg in segments:
            if active_epoch_fn() != epoch_id:
                return TranscriptionResult(epoch_id=epoch_id, text="", aborted=True)
            text = str(getattr(seg, "text", "")).strip()
            if text:
                parts.append(text)

        return TranscriptionResult(
            epoch_id=epoch_id,
            text=" ".join(parts).strip(),
            aborted=False,
        )
