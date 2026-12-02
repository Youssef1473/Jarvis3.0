from __future__ import annotations

import asyncio
import sys
from pathlib import Path
from typing import Any

import pytest

BRAIN_ROOT = Path(__file__).resolve().parents[1]
if str(BRAIN_ROOT) not in sys.path:
    sys.path.insert(0, str(BRAIN_ROOT))

from jarvis_brain.ipc.protocol import (
    AUDIO_HEADER_STRUCT,
    AudioFrameHeader,
    encode_audio_frame,
    encode_ctrl_message,
    is_system_scoped,
    is_turn_scoped,
)
from jarvis_brain.main import EpochSessionWorker, generate_test_tone_pcm
from jarvis_brain.router.ollama_client import OllamaClient
from jarvis_brain.vision.vlm_swapper import VlmSwapper


class InMemoryTransport:
    def __init__(self) -> None:
        self.ctrl_inbox: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=16)
        self.audio_inbox: asyncio.Queue[tuple[AudioFrameHeader, bytes]] = asyncio.Queue(maxsize=16)
        self.sent_audio: list[tuple[int, bytes]] = []
        self.send_gate = asyncio.Event()

    async def send_audio(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        sample_rate: int = 16000,
        channels: int = 1,
    ) -> None:
        await self.send_gate.wait()
        self.sent_audio.append((epoch_id, pcm_bytes))


def test_audio_frame_header_pack_unpack_16_bytes() -> None:
    assert AUDIO_HEADER_STRUCT.size == 16
    raw = encode_audio_frame(
        epoch_id=7, pcm_bytes=b"\x01\x02\x03\x04", sample_rate=16000, channels=1
    )
    assert len(raw) == 20
    hdr = AudioFrameHeader.unpack(raw[:16])
    assert hdr.epoch_id == 7
    assert hdr.sample_rate == 16000
    assert hdr.channels == 1
    assert hdr.payload_bytes == 4

    assert is_system_scoped("gpu_guard")
    assert is_system_scoped("worker_ready")
    assert is_turn_scoped("cancel")
    assert is_turn_scoped("tool_request")

    with pytest.raises(ValueError, match="epoch_id"):
        _ = encode_ctrl_message({"type": "cancel"})

    ctrl = encode_ctrl_message({"type": "cancel", "epoch_id": 8})
    assert len(ctrl) > 4


@pytest.mark.asyncio
async def test_epoch_cancel_aborts_stale_stream() -> None:
    transport = InMemoryTransport()
    worker = EpochSessionWorker(transport)

    ctrl_task = asyncio.create_task(worker.handle_ctrl_loop())
    audio_task = asyncio.create_task(worker.handle_audio_loop())

    tone = generate_test_tone_pcm(num_samples=160)
    # System-scoped gpu_guard update without epoch_id must be applied cleanly.
    await transport.ctrl_inbox.put({"type": "gpu_guard", "mode": "zero_vram"})
    await asyncio.sleep(0.01)
    assert worker.gpu_guard_mode == "zero_vram"

    # Epoch 1 frame enters and blocks on send_gate
    await transport.audio_inbox.put(
        (AudioFrameHeader(epoch_id=1, sample_rate=16000, channels=1, payload_bytes=len(tone)), tone)
    )
    await asyncio.sleep(0.01)

    # Cancel epoch 1 -> advance to epoch 2 before send_gate opens
    await transport.ctrl_inbox.put({"type": "cancel", "epoch_id": 2})
    await asyncio.sleep(0.01)

    # Stale epoch 1 frame arriving after cancel must be dropped
    await transport.audio_inbox.put(
        (AudioFrameHeader(epoch_id=1, sample_rate=16000, channels=1, payload_bytes=len(tone)), tone)
    )
    # Valid epoch 2 frame must be echoed once gate opens
    await transport.audio_inbox.put(
        (AudioFrameHeader(epoch_id=2, sample_rate=16000, channels=1, payload_bytes=len(tone)), tone)
    )
    transport.send_gate.set()
    await asyncio.sleep(0.02)

    ctrl_task.cancel()
    audio_task.cancel()
    await asyncio.gather(ctrl_task, audio_task, return_exceptions=True)

    assert worker.active_epoch == 2
    assert worker.aborted_epochs == [1]
    assert len(transport.sent_audio) == 1
    assert transport.sent_audio[0][0] == 2


@pytest.mark.asyncio
async def test_gpu_guard_blocks_ollama_and_vlm_directly() -> None:
    ollama = OllamaClient()
    vlm = VlmSwapper(text_llm=ollama)

    for mode in ("zero_vram", "draining", "cooldown"):
        ollama.set_gpu_guard_mode(mode)
        vlm.set_gpu_guard_mode(mode)

        with pytest.raises(RuntimeError, match="GPU Guard"):
            async for _ in ollama.stream_chat("hi", "sys"):
                pass

        with pytest.raises(RuntimeError, match="GPU Guard"):
            _ = await vlm.infer_single_frame("describe", b"123")
