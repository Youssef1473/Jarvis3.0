from __future__ import annotations

import _overlapped
import asyncio
import signal
import sqlite3
import sys
from collections.abc import AsyncIterator, Callable, Coroutine
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

import pytest

BRAIN_ROOT = Path(__file__).resolve().parents[1]
if str(BRAIN_ROOT) not in sys.path:
    sys.path.insert(0, str(BRAIN_ROOT))

from jarvis_brain.ipc.protocol import (
    AudioFrameHeader,
    encode_ctrl_message,
    is_turn_scoped,
)
from jarvis_brain.main import JarvisBrainWorker
from jarvis_brain.memory.sqlite_store import open_jarvis_db
from jarvis_brain.router.fast_trie import FastCommandTrie
from jarvis_brain.router.hybrid_router import HybridRouter
from jarvis_brain.stt.whisper_cpu import TranscriptionResult


@pytest.fixture
def run_sandboxed_async() -> Callable[[Coroutine[Any, Any, Any]], Any]:
    """Run async coroutines on a real ProactorEventLoop without socketpair() in AppContainer."""

    def _make_self_pipe(loop: Any) -> None:
        loop._ssock = SimpleNamespace(close=lambda: None)
        loop._csock = SimpleNamespace(fileno=lambda: -1, close=lambda: None)
        loop._wakeup_ov = _overlapped.Overlapped(0)

    def _close_self_pipe(loop: Any) -> None:
        loop._self_reading_future = None
        loop._ssock = None
        loop._csock = None
        loop._wakeup_ov = None

    def _write_to_self(loop: Any) -> None:
        if (
            getattr(loop, "_proactor", None) is not None
            and not loop.is_closed()
            and getattr(loop, "_wakeup_ov", None) is not None
        ):
            _overlapped.PostQueuedCompletionStatus(
                loop._proactor._iocp, 0, 0, loop._wakeup_ov.address
            )

    def _loop_self_reading(loop: Any, _future: Any = None) -> None:
        return

    def _runner(coro: Coroutine[Any, Any, Any]) -> Any:
        with (
            patch.object(asyncio.ProactorEventLoop, "_make_self_pipe", _make_self_pipe),
            patch.object(asyncio.ProactorEventLoop, "_close_self_pipe", _close_self_pipe),
            patch.object(asyncio.ProactorEventLoop, "_write_to_self", _write_to_self),
            patch.object(asyncio.ProactorEventLoop, "_loop_self_reading", _loop_self_reading),
            patch.object(signal, "set_wakeup_fd", lambda _fd: -1),
        ):
            return asyncio.run(coro)

    return _runner


class _FakeTransport:
    def __init__(self) -> None:
        self.ctrl_inbox: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=32)
        self.audio_inbox: asyncio.Queue[tuple[AudioFrameHeader, bytes]] = asyncio.Queue(
            maxsize=64
        )
        self.sent_ctrl: list[dict[str, Any]] = []
        self.sent_audio: list[tuple[int, bytes, int, int]] = []
        self.ctrl_sent_event = asyncio.Event()

    async def send_ctrl(self, payload: dict[str, Any]) -> None:
        self.sent_ctrl.append(payload)
        self.ctrl_sent_event.set()

    async def send_audio(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        sample_rate: int = 16000,
        channels: int = 1,
    ) -> None:
        self.sent_audio.append((epoch_id, pcm_bytes, sample_rate, channels))


class _FakeStt:
    def __init__(self, text: str = "what time is it") -> None:
        self.calls: int = 0
        self.pcms: list[bytes] = []
        self._text = text

    def transcribe(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        active_epoch_fn: Callable[[], int],
    ) -> TranscriptionResult:
        self.calls += 1
        self.pcms.append(pcm_bytes)
        if active_epoch_fn() != epoch_id:
            return TranscriptionResult(epoch_id=epoch_id, text="", aborted=True)
        return TranscriptionResult(epoch_id=epoch_id, text=self._text, aborted=False)


class _FakeTts:
    def __init__(self, sample_rate: int = 22050) -> None:
        self.sample_rate = sample_rate
        self.synthesized: list[str] = []

    def synthesize_pcm(self, text: str) -> bytes:
        if not text.strip():
            return b""
        self.synthesized.append(text)
        return b"\x01\x00" * 16


class _FailingOllama:
    def __init__(self) -> None:
        self.calls = 0

    async def unload(self) -> bool:
        return True

    async def stream_chat(self, prompt: str, system_prompt: str) -> AsyncIterator[str]:
        self.calls += 1
        raise RuntimeError("ollama offline")
        yield ""  # pragma: no cover


class _StubGemini:
    async def stream_generate(self, prompt: str, system_prompt: str) -> AsyncIterator[str]:
        yield "Terse reply."


def test_protocol_speech_start_end_text_query_are_turn_scoped() -> None:
    for msg_type in ("speech_start", "speech_end", "text_query"):
        assert is_turn_scoped(msg_type), f"{msg_type} must be turn-scoped"
        with pytest.raises(ValueError, match="epoch_id"):
            _ = encode_ctrl_message({"type": msg_type})
        encoded = encode_ctrl_message({"type": msg_type, "epoch_id": 4})
        assert len(encoded) > 4


def test_audio_frames_buffered_until_speech_end(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        stt = _FakeStt(text="what time is it")
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_FailingOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            stt=stt,  # type: ignore[arg-type]
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                audio_task = tg.create_task(worker.handle_audio_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {"type": "speech_start", "epoch_id": 1, "trigger": "jarvis"}
                    )
                    frame = b"\x02\x00" * 512  # 512 samples = 1024 bytes
                    assert len(frame) == 1024
                    for _ in range(3):
                        hdr = AudioFrameHeader(
                            epoch_id=1,
                            sample_rate=16000,
                            channels=1,
                            payload_bytes=len(frame),
                        )
                        await transport.audio_inbox.put((hdr, frame))

                    # Allow audio_inbox to drain before speech_end arrives.
                    while not transport.audio_inbox.empty():
                        await asyncio.sleep(0.005)
                    await asyncio.sleep(0.01)
                    assert stt.calls == 0

                    await transport.ctrl_inbox.put(
                        {"type": "speech_end", "epoch_id": 1, "reason": "reset"}
                    )

                    # Wait until the turn completes and returns worker to idle.
                    for _ in range(50):
                        if stt.calls == 1 and worker.is_idle and any(
                            m.get("speaker") == "Jarvis" for m in transport.sent_ctrl
                        ):
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    audio_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)
                        ctrl_task.cancel()
                        audio_task.cancel()

            assert stt.calls == 1
            assert len(stt.pcms) == 1
            assert len(stt.pcms[0]) == 3 * 1024
            assert any(
                m.get("type") == "transcript"
                and m.get("epoch_id") == 1
                and m.get("speaker") == "User"
                for m in transport.sent_ctrl
            )
            assert any(
                m.get("type") == "transcript"
                and m.get("epoch_id") == 1
                and m.get("speaker") == "Jarvis"
                for m in transport.sent_ctrl
            )
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_text_query_skips_stt_and_isolates_llm_error(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        stt = _FakeStt()
        tts = _FakeTts()
        ollama = _FailingOllama()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=ollama,
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            stt=stt,  # type: ignore[arg-type]
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                audio_task = tg.create_task(worker.handle_audio_loop())
                try:
                    # First turn: LLM raises RuntimeError("ollama offline"), must not crash TaskGroup.
                    await transport.ctrl_inbox.put(
                        {"type": "text_query", "epoch_id": 2, "text": "hello"}
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "transcript" and m.get("epoch_id") == 2
                            for m in transport.sent_ctrl
                        ) and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)

                    # Second turn: subsequent text_query must still be processed cleanly.
                    await transport.ctrl_inbox.put(
                        {"type": "text_query", "epoch_id": 3, "text": "what time is it"}
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "transcript" and m.get("epoch_id") == 3
                            for m in transport.sent_ctrl
                        ) and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    audio_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)
                        ctrl_task.cancel()
                        audio_task.cancel()

            assert stt.calls == 0
            assert ollama.calls == 1
            err_msgs = [
                m
                for m in transport.sent_ctrl
                if m.get("type") == "transcript" and m.get("epoch_id") == 2
            ]
            assert len(err_msgs) == 1
            assert err_msgs[0].get("speaker") == "Jarvis"
            assert "ollama offline" in str(err_msgs[0].get("text", ""))

            ok_msgs = [
                m
                for m in transport.sent_ctrl
                if m.get("type") == "transcript" and m.get("epoch_id") == 3
            ]
            assert len(ok_msgs) == 1
            assert ok_msgs[0].get("speaker") == "Jarvis"
            assert "[Error]" not in str(ok_msgs[0].get("text", ""))
            assert worker.is_idle is True
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_audio_frame_before_speech_start_is_preserved(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        stt = _FakeStt(text="what time is it")
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_FailingOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            stt=stt,  # type: ignore[arg-type]
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                audio_task = tg.create_task(worker.handle_audio_loop())
                try:
                    frame = b"\x03\x00" * 512  # 1024 bytes
                    hdr = AudioFrameHeader(
                        epoch_id=2,
                        sample_rate=16000,
                        channels=1,
                        payload_bytes=len(frame),
                    )
                    # Leading frame arrives on audio pipe before speech_start on ctrl pipe.
                    await transport.audio_inbox.put((hdr, frame))
                    while not transport.audio_inbox.empty():
                        await asyncio.sleep(0.005)
                    await asyncio.sleep(0.01)

                    await transport.ctrl_inbox.put(
                        {"type": "speech_start", "epoch_id": 2, "trigger": "jarvis"}
                    )
                    await transport.audio_inbox.put((hdr, frame))
                    while not transport.audio_inbox.empty():
                        await asyncio.sleep(0.005)
                    await asyncio.sleep(0.01)
                    assert stt.calls == 0

                    await transport.ctrl_inbox.put(
                        {"type": "speech_end", "epoch_id": 2, "reason": "reset"}
                    )
                    for _ in range(50):
                        if stt.calls == 1 and worker.is_idle and any(
                            m.get("speaker") == "Jarvis" and m.get("epoch_id") == 2
                            for m in transport.sent_ctrl
                        ):
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    audio_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)
                        ctrl_task.cancel()
                        audio_task.cancel()

            assert stt.calls == 1
            assert len(stt.pcms) == 1
            assert len(stt.pcms[0]) == 2 * 1024
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_worker_aclose_closes_owned_db_and_http_clients(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    class _SpyAsyncHttpClient:
        def __init__(self) -> None:
            self.closed = False

        async def aclose(self) -> None:
            self.closed = True

    async def _scenario() -> None:
        owned_worker = JarvisBrainWorker(
            transport=_FakeTransport(),
            profile_path=tmp_path / "user_profile.md",
            db_path=tmp_path / "owned.db",
        )
        ollama_spy = _SpyAsyncHttpClient()
        gemini_spy = _SpyAsyncHttpClient()
        vlm_spy = _SpyAsyncHttpClient()
        owned_worker.ollama._client = ollama_spy
        owned_worker.gemini._client = gemini_spy
        owned_worker.vlm_swapper._client = vlm_spy

        await owned_worker.aclose()

        assert ollama_spy.closed is True
        assert gemini_spy.closed is True
        assert vlm_spy.closed is True
        assert owned_worker.ollama._client is None
        assert owned_worker.gemini._client is None
        assert owned_worker.vlm_swapper._client is None
        with pytest.raises(sqlite3.ProgrammingError):
            owned_worker._conn.execute("SELECT 1")

        # External db_conn must NOT be closed by worker.aclose().
        external_conn = open_jarvis_db(tmp_path / "external.db")
        try:
            borrowed_worker = JarvisBrainWorker(
                transport=_FakeTransport(),
                db_conn=external_conn,
                profile_path=tmp_path / "user_profile.md",
            )
            await borrowed_worker.aclose()
            row = external_conn.execute("SELECT 1").fetchone()
            assert row is not None and row[0] == 1
        finally:
            external_conn.close()

    run_sandboxed_async(_scenario())


def test_worker_aclose_closes_resources_when_caller_task_is_cancelled(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    class _SpyAsyncHttpClient:
        def __init__(self) -> None:
            self.closed = False

        async def aclose(self) -> None:
            self.closed = True

    async def _scenario() -> None:
        owned_worker = JarvisBrainWorker(
            transport=_FakeTransport(),
            profile_path=tmp_path / "user_profile.md",
            db_path=tmp_path / "cancelled_owned.db",
        )
        ollama_spy = _SpyAsyncHttpClient()
        gemini_spy = _SpyAsyncHttpClient()
        vlm_spy = _SpyAsyncHttpClient()
        owned_worker.ollama._client = ollama_spy
        owned_worker.gemini._client = gemini_spy
        owned_worker.vlm_swapper._client = vlm_spy

        turn_started = asyncio.Event()

        async def _in_flight_turn() -> None:
            turn_started.set()
            await asyncio.Event().wait()

        pending_turn = asyncio.create_task(_in_flight_turn())
        owned_worker._pending_turn_tasks.append(pending_turn)
        await turn_started.wait()

        outer_started = asyncio.Event()
        saw_cancelling = False
        aclose_completed = False

        async def _outer_runner() -> None:
            nonlocal saw_cancelling, aclose_completed
            try:
                outer_started.set()
                await asyncio.Event().wait()
            finally:
                current = asyncio.current_task()
                saw_cancelling = current is not None and current.cancelling() > 0
                await owned_worker.aclose()
                aclose_completed = True

        outer_task = asyncio.create_task(_outer_runner())
        await outer_started.wait()
        outer_task.cancel()
        with pytest.raises(asyncio.CancelledError):
            await outer_task

        assert saw_cancelling is True
        assert aclose_completed is True
        assert pending_turn.cancelled() or pending_turn.done()
        assert ollama_spy.closed is True
        assert gemini_spy.closed is True
        assert vlm_spy.closed is True
        with pytest.raises(sqlite3.ProgrammingError):
            owned_worker._conn.execute("SELECT 1")

    run_sandboxed_async(_scenario())


def test_speech_end_waits_for_trailing_audio_frames(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        stt = _FakeStt(text="what time is it")
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_FailingOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            stt=stt,  # type: ignore[arg-type]
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                audio_task = tg.create_task(worker.handle_audio_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {"type": "speech_start", "epoch_id": 10, "trigger": "jarvis"}
                    )
                    chunk = b"\x04\x00" * 256  # 512 bytes
                    assert len(chunk) == 512
                    hdr = AudioFrameHeader(
                        epoch_id=10,
                        sample_rate=16000,
                        channels=1,
                        payload_bytes=len(chunk),
                    )
                    await transport.audio_inbox.put((hdr, chunk))
                    while not transport.audio_inbox.empty():
                        await asyncio.sleep(0.002)
                    await asyncio.sleep(0.005)

                    # speech_end arrives with expected_bytes=1024 BEFORE the trailing 512-byte chunk.
                    await transport.ctrl_inbox.put(
                        {
                            "type": "speech_end",
                            "epoch_id": 10,
                            "reason": "reset",
                            "expected_bytes": 1024,
                        }
                    )
                    await asyncio.sleep(0.01)
                    await transport.audio_inbox.put((hdr, chunk))

                    for _ in range(50):
                        if stt.calls == 1 and worker.is_idle and any(
                            m.get("speaker") == "Jarvis" and m.get("epoch_id") == 10
                            for m in transport.sent_ctrl
                        ):
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    audio_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)
                        ctrl_task.cancel()
                        audio_task.cancel()

            assert stt.calls == 1
            assert len(stt.pcms) == 1
            assert len(stt.pcms[0]) == 1024
            assert 10 not in worker._utterance_buffers
            assert getattr(worker, "_audio_arrived_events", {}).get(10) is None
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())

