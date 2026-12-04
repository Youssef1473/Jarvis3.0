from __future__ import annotations

import _overlapped
import asyncio
import signal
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

from jarvis_brain.ipc.protocol import AudioFrameHeader
from jarvis_brain.main import JarvisBrainWorker
from jarvis_brain.memory.sqlite_store import open_jarvis_db
from jarvis_brain.router.fast_trie import FastCommandTrie
from jarvis_brain.router.hybrid_router import HybridRouter
from jarvis_brain.vision.vision_router import VisionRouter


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


class _FakeTts:
    def __init__(self, sample_rate: int = 22050) -> None:
        self.sample_rate = sample_rate
        self.synthesized: list[str] = []

    def synthesize_pcm(self, text: str) -> bytes:
        if not text.strip():
            return b""
        self.synthesized.append(text)
        return b"\x01\x00" * 16


class _StubOllama:
    def __init__(self) -> None:
        self.prompts: list[str] = []

    async def unload(self) -> bool:
        return True

    async def stream_chat(self, prompt: str, system_prompt: str) -> AsyncIterator[str]:
        self.prompts.append(prompt)
        yield f"Local answer: {prompt.splitlines()[0]}."


class _StubGemini:
    async def stream_generate(self, prompt: str, system_prompt: str) -> AsyncIterator[str]:
        yield "Terse reply."


def test_vision_router_decisions() -> None:
    d_ocr = VisionRouter.decide_route(
        query="Read the error text on screen",
        gpu_guard_mode="local_ready",
        prefer_local_vlm=True,
        has_ocr_text=True,
    )
    assert d_ocr.backend == "winrt_ocr"

    d_local = VisionRouter.decide_route(
        query="Where is the submit button in this dialog?",
        gpu_guard_mode="local_ready",
        prefer_local_vlm=True,
        has_ocr_text=False,
    )
    assert d_local.backend == "local_vlm"

    d_guard = VisionRouter.decide_route(
        query="Where is the submit button in this dialog?",
        gpu_guard_mode="zero_vram",
        prefer_local_vlm=True,
        has_ocr_text=False,
    )
    assert d_guard.backend == "gemini_webp"

    d_dense = VisionRouter.decide_route(
        query="Compare all windows on the entire screen",
        gpu_guard_mode="local_ready",
        prefer_local_vlm=True,
        has_ocr_text=False,
    )
    assert d_dense.backend == "gemini_webp"


def test_worker_emits_vision_request_and_handles_vision_result(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = _FakeTts()
        ollama = _StubOllama()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=ollama,
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        search_calls = 0
        orig_search = worker.searcher.search

        def _spy_search(query: str, limit: int = 5) -> Any:
            nonlocal search_calls
            search_calls += 1
            return orig_search(query, limit)

        worker.searcher.search = _spy_search  # type: ignore[method-assign]
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {"type": "text_query", "epoch_id": 2, "text": "what's on my screen"}
                    )
                    for _ in range(50):
                        if any(m.get("type") == "vision_request" for m in transport.sent_ctrl):
                            break
                        await asyncio.sleep(0.01)

                    vision_reqs = [
                        m for m in transport.sent_ctrl if m.get("type") == "vision_request"
                    ]
                    assert len(vision_reqs) == 1
                    assert vision_reqs[0].get("epoch_id") == 2

                    await transport.ctrl_inbox.put(
                        {
                            "type": "vision_result",
                            "epoch_id": 2,
                            "ok": True,
                            "ocr_text": "Build failed at main.cpp:42",
                            "image_path": "",
                        }
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "transcript"
                            and m.get("speaker") == "Jarvis"
                            and m.get("epoch_id") == 2
                            for m in transport.sent_ctrl
                        ):
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            jarvis_replies = [
                m
                for m in transport.sent_ctrl
                if m.get("type") == "transcript"
                and m.get("speaker") == "Jarvis"
                and m.get("epoch_id") == 2
            ]
            assert len(jarvis_replies) >= 1
            assert any("Build failed at main.cpp:42" in p for p in ollama.prompts)
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_worker_handles_find_files_and_tool_results(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        search_calls = 0
        orig_search = worker.searcher.search

        def _spy_search(query: str, limit: int = 5) -> Any:
            nonlocal search_calls
            search_calls += 1
            return orig_search(query, limit)

        worker.searcher.search = _spy_search  # type: ignore[method-assign]
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {
                            "type": "find_files_result",
                            "request_id": "epoch-2",
                            "epoch_id": 2,
                            "files": [{"path": "C:\\code\\app.py", "is_folder": False}],
                        }
                    )
                    await transport.ctrl_inbox.put(
                        {
                            "type": "tool_result",
                            "epoch_id": 2,
                            "status": "executed",
                            "executable": "wasapi_volume",
                            "detail": "Volume set to up",
                        }
                    )
                    for _ in range(50):
                        jarvis_msgs = [
                            m
                            for m in transport.sent_ctrl
                            if m.get("type") == "transcript" and m.get("speaker") == "Jarvis"
                        ]
                        if len(jarvis_msgs) >= 2:
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            texts = [
                str(m.get("text", ""))
                for m in transport.sent_ctrl
                if m.get("type") == "transcript" and m.get("speaker") == "Jarvis"
            ]
            assert any("C:\\code\\app.py" in t for t in texts)
            assert len(texts) >= 2
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_volume_command_emits_structured_volume_args(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        search_calls = 0
        orig_search = worker.searcher.search

        def _spy_search(query: str, limit: int = 5) -> Any:
            nonlocal search_calls
            search_calls += 1
            return orig_search(query, limit)

        worker.searcher.search = _spy_search  # type: ignore[method-assign]
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {"type": "text_query", "epoch_id": 3, "text": "volume up"}
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "tool_request" and m.get("epoch_id") == 3
                            for m in transport.sent_ctrl
                        ) and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)

                    await transport.ctrl_inbox.put(
                        {"type": "text_query", "epoch_id": 4, "text": "set volume to 50"}
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "tool_request" and m.get("epoch_id") == 4
                            for m in transport.sent_ctrl
                        ) and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)

                    await transport.ctrl_inbox.put(
                        {"type": "text_query", "epoch_id": 5, "text": "find app.py"}
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "find_files_request" and m.get("epoch_id") == 5
                            for m in transport.sent_ctrl
                        ) and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            tool_reqs = [m for m in transport.sent_ctrl if m.get("type") == "tool_request"]
            assert len(tool_reqs) == 2
            assert tool_reqs[0]["kind"] == "volume_media"
            assert tool_reqs[0]["executable"] == "wasapi_volume"
            assert tool_reqs[0]["argv"] == ["up"]
            assert tool_reqs[1]["kind"] == "volume_media"
            assert tool_reqs[1]["executable"] == "wasapi_volume"
            assert tool_reqs[1]["argv"] == ["set", "50"]

            find_reqs = [m for m in transport.sent_ctrl if m.get("type") == "find_files_request"]
            assert len(find_reqs) == 1
            assert find_reqs[0]["query"] == "app.py"

            # Stage-1 OS/file commands must not trigger memory search or duplicate Stage-1 TTS/transcripts.
            assert search_calls == 0
            assert not any(
                m.get("type") == "transcript" and m.get("speaker") == "Jarvis"
                for m in transport.sent_ctrl
            )
            assert transport.sent_audio == []
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_cancel_aborts_active_tool_result_reply_without_blocking_ctrl_loop(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    class _BlockingAudioTransport(_FakeTransport):
        def __init__(self) -> None:
            super().__init__()
            self.audio_started = asyncio.Event()
            self.never_set = asyncio.Event()

        async def send_audio(
            self,
            epoch_id: int,
            pcm_bytes: bytes,
            sample_rate: int = 16000,
            channels: int = 1,
        ) -> None:
            await super().send_audio(epoch_id, pcm_bytes, sample_rate, channels)
            self.audio_started.set()
            await self.never_set.wait()

    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _BlockingAudioTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        search_calls = 0
        orig_search = worker.searcher.search

        def _spy_search(query: str, limit: int = 5) -> Any:
            nonlocal search_calls
            search_calls += 1
            return orig_search(query, limit)

        worker.searcher.search = _spy_search  # type: ignore[method-assign]
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {
                            "type": "tool_result",
                            "epoch_id": 2,
                            "status": "executed",
                            "executable": "wasapi_volume",
                            "detail": "Volume set to 50%",
                        }
                    )
                    await asyncio.wait_for(transport.audio_started.wait(), timeout=1.0)

                    # ctrl_loop must remain responsive and cancel the in-flight tool_result task.
                    await transport.ctrl_inbox.put({"type": "cancel", "epoch_id": 3})
                    for _ in range(50):
                        if worker.active_epoch == 3 and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)

                    assert worker.active_epoch == 3
                    assert worker.is_idle is True

                    # Stale-epoch direct call must not emit transcript.
                    await worker._emit_spoken_reply(2, "stale message")
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            assert not any(
                m.get("type") == "transcript" and m.get("epoch_id") == 2
                for m in transport.sent_ctrl
            )
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_cancel_chained_same_epoch_turns_cancels_prev_task_before_idle(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    class _ChainBlockingTransport(_FakeTransport):
        def __init__(self) -> None:
            super().__init__()
            self.audio_started = asyncio.Event()
            self.never_set = asyncio.Event()
            self.worker_ref: JarvisBrainWorker | None = None
            self.task1_cancelled = False
            self.is_idle_during_task1_cleanup: bool | None = None

        async def send_audio(
            self,
            epoch_id: int,
            pcm_bytes: bytes,
            sample_rate: int = 16000,
            channels: int = 1,
        ) -> None:
            await super().send_audio(epoch_id, pcm_bytes, sample_rate, channels)
            self.audio_started.set()
            try:
                await self.never_set.wait()
            except asyncio.CancelledError:
                self.task1_cancelled = True
                assert self.worker_ref is not None
                # Yield once during cleanup to catch premature is_idle=True from task2.
                await asyncio.sleep(0)
                self.is_idle_during_task1_cleanup = self.worker_ref.is_idle
                raise

    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _ChainBlockingTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        transport.worker_ref = worker
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {
                            "type": "tool_confirmation",
                            "epoch_id": 2,
                            "action_id": "act-1",
                            "executable": "git.exe",
                            "argv": ["status"],
                        }
                    )
                    await asyncio.wait_for(transport.audio_started.wait(), timeout=1.0)
                    task1 = worker._active_turn_task
                    assert task1 is not None and not task1.done()

                    # Chain tool_result on the same epoch_id=2 while task1 is blocked.
                    await transport.ctrl_inbox.put(
                        {
                            "type": "tool_result",
                            "epoch_id": 2,
                            "status": "executed",
                            "executable": "wasapi_volume",
                            "detail": "Volume set to 50%",
                        }
                    )
                    for _ in range(50):
                        if worker._active_turn_task is not task1:
                            break
                        await asyncio.sleep(0.005)
                    task2 = worker._active_turn_task
                    assert task2 is not None and task2 is not task1
                    await asyncio.sleep(0)  # Allow task2 to enter await prev_task

                    await transport.ctrl_inbox.put({"type": "cancel", "epoch_id": 3})
                    for _ in range(50):
                        if worker.active_epoch == 3 and worker.is_idle:
                            break
                        await asyncio.sleep(0.01)

                    assert worker.active_epoch == 3
                    assert worker.is_idle is True
                    assert task1.done()
                    assert task2.done()
                    assert transport.task1_cancelled is True
                    assert transport.is_idle_during_task1_cleanup is False
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            assert not any(
                m.get("type") == "transcript" and m.get("epoch_id") == 2
                for m in transport.sent_ctrl
            )
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_cancel_unstarted_batched_turn_does_not_wedge_is_idle(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    # Batch tool_result + cancel in ctrl_inbox without yielding in between
                    # so cancel fires before the newly created task takes its first step.
                    transport.ctrl_inbox.put_nowait(
                        {
                            "type": "tool_result",
                            "epoch_id": 2,
                            "status": "executed",
                            "executable": "wasapi_volume",
                            "detail": "Volume set to 50%",
                        }
                    )
                    transport.ctrl_inbox.put_nowait({"type": "cancel", "epoch_id": 3})

                    for _ in range(50):
                        if (
                            worker.active_epoch == 3
                            and worker.is_idle
                            and worker._idle_event.is_set()
                            and worker._pending_turn_tasks == []
                        ):
                            break
                        await asyncio.sleep(0.01)

                    assert worker.active_epoch == 3
                    assert worker.is_idle is True
                    assert worker._idle_event.is_set()
                    assert worker._pending_turn_tasks == []
                    assert worker._active_turn_task is None
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            assert not any(
                m.get("type") == "transcript" and m.get("epoch_id") == 2
                for m in transport.sent_ctrl
            )
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_handle_vision_result_local_ready_selects_local_vlm(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    from PIL import Image  # type: ignore[import-not-found]

    async def _scenario() -> None:
        img_path = tmp_path / "screen.bmp"
        Image.new("RGBA", (4, 4), (10, 20, 30, 255)).save(img_path)

        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        router.gpu_guard_mode = "local_ready"
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        worker.active_epoch = 2

        vlm_calls: list[tuple[str, bytes]] = []
        gemini_calls: list[tuple[str, bytes]] = []

        async def _fake_infer_single_frame(query: str, webp_bytes: bytes) -> str:
            vlm_calls.append((query, webp_bytes))
            return "The submit button is at the bottom right."

        async def _fake_stream_gemini_webp(query: str, webp_bytes: bytes) -> AsyncIterator[str]:
            gemini_calls.append((query, webp_bytes))
            yield "Gemini fallback."

        worker.vlm_swapper.infer_single_frame = _fake_infer_single_frame  # type: ignore[method-assign]
        worker.vision_router.stream_gemini_webp = _fake_stream_gemini_webp  # type: ignore[method-assign]
        try:
            await worker._handle_vision_result(
                epoch_id=2,
                query="Where is the submit button?",
                msg={
                    "type": "vision_result",
                    "epoch_id": 2,
                    "ok": True,
                    "ocr_text": "",
                    "image_path": str(img_path),
                },
            )
            assert len(vlm_calls) == 1
            assert vlm_calls[0][0] == "Where is the submit button?"
            assert vlm_calls[0][1][:4] == b"RIFF"
            assert gemini_calls == []
            assert any(
                m.get("type") == "transcript"
                and m.get("speaker") == "Jarvis"
                and "submit button" in str(m.get("text", ""))
                for m in transport.sent_ctrl
            )
            assert len(transport.sent_audio) >= 1
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


def test_handle_ctrl_loop_ignores_legacy_vision_request(
    tmp_path: Path,
    run_sandboxed_async: Callable[[Coroutine[Any, Any, Any]], Any],
) -> None:
    async def _scenario() -> None:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = _FakeTts()
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,  # type: ignore[arg-type]
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            async with asyncio.TaskGroup() as tg:
                ctrl_task = tg.create_task(worker.handle_ctrl_loop())
                try:
                    await transport.ctrl_inbox.put(
                        {
                            "type": "vision_request",
                            "request_id": "legacy-1",
                            "query": "what is on screen",
                            "ocr_text": "hello",
                        }
                    )
                    await transport.ctrl_inbox.put(
                        {
                            "type": "tool_result",
                            "epoch_id": 2,
                            "status": "executed",
                            "executable": "wasapi_volume",
                            "detail": "Done",
                        }
                    )
                    for _ in range(50):
                        if any(
                            m.get("type") == "transcript" and m.get("speaker") == "Jarvis"
                            for m in transport.sent_ctrl
                        ):
                            break
                        await asyncio.sleep(0.01)
                finally:
                    ctrl_task.cancel()
                    if (
                        worker._active_turn_task is not None
                        and not worker._active_turn_task.done()
                    ):
                        worker._active_turn_task.cancel()
                        await asyncio.sleep(0)

            assert not any(m.get("type") == "vision_result" for m in transport.sent_ctrl)
        finally:
            db_conn.close()

    run_sandboxed_async(_scenario())


if __name__ == "__main__":
    test_vision_router_decisions()
    print("VisionRouter routing decisions: PASSED")
