from __future__ import annotations

import asyncio
import sys
import threading
import time
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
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
from jarvis_brain.main import (
    EpochSessionWorker,
    JarvisBrainWorker,
    generate_test_tone_pcm,
)
from jarvis_brain.memory.sqlite_store import open_jarvis_db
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


class _BrainTestTransport:
    def __init__(self) -> None:
        self.ctrl_inbox: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=32)
        self.audio_inbox: asyncio.Queue[tuple[AudioFrameHeader, bytes]] = asyncio.Queue(
            maxsize=32
        )
        self.sent_ctrl: list[dict[str, Any]] = []
        self.sent_audio: list[tuple[int, bytes, int, int]] = []

    async def send_ctrl(self, payload: dict[str, Any]) -> None:
        self.sent_ctrl.append(payload)

    async def send_audio(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        sample_rate: int = 16000,
        channels: int = 1,
    ) -> None:
        self.sent_audio.append((epoch_id, pcm_bytes, sample_rate, channels))


@pytest.mark.asyncio
async def test_gpu_guard_zero_vram_does_not_block_ctrl_loop(tmp_path: Path) -> None:
    transport = _BrainTestTransport()
    db_conn = open_jarvis_db(tmp_path / "jarvis.db")
    worker = JarvisBrainWorker(
        transport,
        db_conn=db_conn,
        profile_path=tmp_path / "user_profile.md",
        db_path=tmp_path / "jarvis.db",
    )

    unload_started = asyncio.Event()
    vlm_unload_called = asyncio.Event()
    stream_started = asyncio.Event()
    stream_cancelled = asyncio.Event()

    async def slow_ollama_unload(timeout_s: float = 2.0) -> bool:
        unload_started.set()
        await asyncio.sleep(5.0)
        return True

    async def spy_vlm_unload() -> bool:
        vlm_unload_called.set()
        return True

    class _HangingStreamResp:
        def raise_for_status(self) -> None:
            return

        async def aiter_lines(self) -> AsyncIterator[str]:
            yield '{"message": {"content": "hello"}, "done": false}'
            stream_started.set()
            await asyncio.Event().wait()

    class _HangingHttpClient:
        @asynccontextmanager
        async def stream(
            self, method: str, url: str, json: dict[str, Any]
        ) -> AsyncIterator[_HangingStreamResp]:
            yield _HangingStreamResp()

        async def aclose(self) -> None:
            return

    worker.ollama._client = _HangingHttpClient()
    worker.ollama.unload = slow_ollama_unload  # type: ignore[method-assign]
    worker.vlm_swapper.unload_vlm = spy_vlm_unload  # type: ignore[method-assign]

    async def run_local_stream() -> None:
        try:
            async for _ in worker.ollama.stream_chat("hi", "sys"):
                pass
        except asyncio.CancelledError:
            stream_cancelled.set()
            raise

    llm_task = asyncio.create_task(run_local_stream())
    await asyncio.wait_for(stream_started.wait(), timeout=1.0)

    ctrl_task = asyncio.create_task(worker.handle_ctrl_loop())
    try:
        t0 = time.perf_counter()
        await transport.ctrl_inbox.put({"type": "gpu_guard", "mode": "zero_vram"})
        await transport.ctrl_inbox.put({"type": "cancel", "epoch_id": 2})

        while worker.active_epoch < 2:
            if time.perf_counter() - t0 > 0.5:
                break
            await asyncio.sleep(0.002)
        elapsed_s = time.perf_counter() - t0

        assert worker.active_epoch == 2
        assert elapsed_s < 0.05, f"ctrl loop blocked for {elapsed_s:.3f}s"

        await asyncio.wait_for(stream_cancelled.wait(), timeout=0.2)
        assert llm_task.cancelled()

        await asyncio.wait_for(unload_started.wait(), timeout=0.2)
        await asyncio.wait_for(vlm_unload_called.wait(), timeout=0.2)
    finally:
        ctrl_task.cancel()
        llm_task.cancel()
        await asyncio.gather(ctrl_task, llm_task, return_exceptions=True)
        await worker.aclose()


@pytest.mark.asyncio
async def test_retire_active_turn_does_not_stall_ctrl_loop(tmp_path: Path) -> None:
    transport = _BrainTestTransport()
    db_conn = open_jarvis_db(tmp_path / "jarvis.db")
    worker = JarvisBrainWorker(
        transport,
        db_conn=db_conn,
        profile_path=tmp_path / "user_profile.md",
        db_path=tmp_path / "jarvis.db",
    )

    thread_entered = threading.Event()
    release_thread = threading.Event()

    def blocking_search(query: str, limit: int = 3) -> list[Any]:
        thread_entered.set()
        release_thread.wait(timeout=2.0)
        return []

    orig_process_text_turn = worker.process_text_turn

    async def slow_cleanup_text_turn(epoch_id: int, text: str) -> None:
        if epoch_id == 1:
            try:
                await asyncio.to_thread(blocking_search, text, 3)
            finally:
                await asyncio.sleep(0.5)
            return
        await orig_process_text_turn(epoch_id, text)

    worker.process_text_turn = slow_cleanup_text_turn  # type: ignore[method-assign]

    ctrl_task = asyncio.create_task(worker.handle_ctrl_loop())
    try:
        await transport.ctrl_inbox.put(
            {"type": "text_query", "epoch_id": 1, "text": "tell me about quantum mechanics"}
        )
        # Wait until turn 1 is blocked inside asyncio.to_thread(searcher.search)
        for _ in range(100):
            if thread_entered.is_set():
                break
            await asyncio.sleep(0.005)
        assert thread_entered.is_set()

        t0 = time.perf_counter()
        await transport.ctrl_inbox.put(
            {"type": "text_query", "epoch_id": 2, "text": "newer query"}
        )
        await transport.ctrl_inbox.put({"type": "cancel", "epoch_id": 3})

        while worker.active_epoch < 3:
            if time.perf_counter() - t0 > 0.5:
                break
            await asyncio.sleep(0.002)
        elapsed_s = time.perf_counter() - t0

        assert worker.active_epoch == 3
        assert elapsed_s < 0.05, f"ctrl loop stalled for {elapsed_s:.3f}s"
    finally:
        release_thread.set()
        ctrl_task.cancel()
        await asyncio.gather(ctrl_task, return_exceptions=True)
        await worker.aclose()
