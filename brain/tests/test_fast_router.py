from __future__ import annotations

import logging
import sys
import time
from collections.abc import AsyncIterator
from pathlib import Path

try:
    import pytest
except ImportError:
    pytest = None  # type: ignore[assignment]

BRAIN_ROOT = Path(__file__).resolve().parents[1]
REPO_ROOT = BRAIN_ROOT.parent
if str(BRAIN_ROOT) not in sys.path:
    sys.path.insert(0, str(BRAIN_ROOT))

from jarvis_brain.memory.folder_indexer import CpuEmbedder
from jarvis_brain.router.fast_trie import FastCommandTrie
from jarvis_brain.router.hybrid_router import HybridRouter
from jarvis_brain.tts.piper_engine import PiperCpuTts
from jarvis_brain.tts.sentence_chunker import SentenceChunker

_PIPER_MODEL_PATH = REPO_ROOT / "models" / "en_US-lessac-medium.onnx"


class _StubOllama:
    def __init__(self) -> None:
        self.unload_calls = 0

    async def unload(self) -> bool:
        self.unload_calls += 1
        return True

    async def stream_chat(self, prompt: str, system_prompt: str) -> AsyncIterator[str]:
        yield f"Local: {prompt}"


class _StubGemini:
    async def stream_generate(self, prompt: str, system_prompt: str) -> AsyncIterator[str]:
        yield f"Terse: {prompt}"


def _stage1_trie_latency_impl() -> dict[str, float]:
    trie = FastCommandTrie()
    queries = [
        "Hey Jarvis open notepad",
        "close calculator",
        "set volume to 45%",
        "mute",
        "what time is it",
        "find quarterly report",
        "explain quantum chromodynamics in detail",
    ]

    latencies_ms: list[float] = []
    for _ in range(200):
        for q in queries:
            t0 = time.perf_counter()
            _ = trie.match(q)
            t1 = time.perf_counter()
            latencies_ms.append((t1 - t0) * 1000.0)

    latencies_ms.sort()
    p50_ms = latencies_ms[(len(latencies_ms) - 1) * 50 // 100]
    p99_ms = latencies_ms[(len(latencies_ms) - 1) * 99 // 100]
    max_ms = latencies_ms[-1]

    assert trie.match("Hey Jarvis open notepad") is not None
    assert trie.match("set volume to 45%") is not None
    assert trie.match("explain quantum chromodynamics") is None
    assert p99_ms < 5.0, f"Stage-1 Trie p99={p99_ms:.4f} ms >= 5.0 ms"
    return {"p50_ms": p50_ms, "p99_ms": p99_ms, "max_ms": max_ms}


def test_stage1_trie_latency_under_5ms() -> None:
    _stage1_trie_latency_impl()


def _piper_fallback_microbench_impl() -> float:
    """Synthetic fallback-only chunker + sine PCM micro-benchmark (NOT a real TTS gate)."""
    chunker = SentenceChunker(clause_word_threshold=12)
    tts = PiperCpuTts(model_path=None)
    tokens = ["Hello", " Youssef", ".", " Here", " is", " your", " summary", "."]

    t0 = time.perf_counter()
    first_audio_ms: float | None = None
    for tok in tokens:
        for sentence in chunker.push(tok):
            pcm = tts.synthesize_pcm(sentence)
            if pcm and first_audio_ms is None:
                first_audio_ms = (time.perf_counter() - t0) * 1000.0

    assert first_audio_ms is not None
    return first_audio_ms


def test_piper_fallback_microbench() -> None:
    _piper_fallback_microbench_impl()


def _real_piper_ttfa_impl() -> float:
    assert _PIPER_MODEL_PATH.exists(), f"Missing Piper ONNX model at {_PIPER_MODEL_PATH}"
    chunker = SentenceChunker(clause_word_threshold=12)
    tts = PiperCpuTts(model_path=_PIPER_MODEL_PATH)
    assert tts._try_load_voice() is not None, "piper-tts PiperVoice failed to load model"

    tokens = ["Hello", " Youssef", ".", " Here", " is", " your", " summary", "."]
    t0 = time.perf_counter()
    first_audio_ms: float | None = None
    for tok in tokens:
        for sentence in chunker.push(tok):
            pcm = tts.synthesize_pcm(sentence)
            if pcm and first_audio_ms is None:
                first_audio_ms = (time.perf_counter() - t0) * 1000.0

    assert first_audio_ms is not None
    assert first_audio_ms < 1500.0, f"Real Piper TTFA={first_audio_ms:.3f} ms >= 1500 ms"
    return first_audio_ms


if pytest is not None:

    @pytest.mark.skipif(
        not _PIPER_MODEL_PATH.exists(),
        reason=f"Missing Piper ONNX model at {_PIPER_MODEL_PATH}",
    )
    def test_real_piper_onnx_ttfa_under_1500ms() -> None:
        _real_piper_ttfa_impl()

else:

    def test_real_piper_onnx_ttfa_under_1500ms() -> None:
        _real_piper_ttfa_impl()


def test_hybrid_router_gpu_guard_decisions() -> None:
    trie = FastCommandTrie()
    ollama = _StubOllama()
    gemini = _StubGemini()
    router = HybridRouter(trie=trie, ollama=ollama, gemini=gemini)

    d1 = router.decide("open notepad")
    assert d1.stage == "stage1_trie"

    d2 = router.decide("summarize my notes")
    assert d2.stage == "stage2_ollama"
    assert d2.persona == "normal"

    router.gpu_guard_mode = "zero_vram"
    d3 = router.decide("summarize my notes")
    assert d3.stage == "stage2_gemini"
    assert d3.persona == "terse"


def test_embedder_fallback_warning_logged() -> None:
    emb = CpuEmbedder(model_path=Path("models/nonexistent_embed.onnx"))
    records: list[logging.LogRecord] = []

    class _Capture(logging.Handler):
        def emit(self, record: logging.LogRecord) -> None:
            records.append(record)

    handler = _Capture()
    logger = logging.getLogger("jarvis_brain.memory.folder_indexer")
    logger.addHandler(handler)
    try:
        vec_bytes = emb.embed_text("hello jarvis")
        assert len(vec_bytes) == emb.dim * 4
        assert any(r.levelno == logging.WARNING for r in records)
    finally:
        logger.removeHandler(handler)


def test_ollama_warmup_respects_gpu_guard_and_retries() -> None:
    import asyncio
    from jarvis_brain.router.ollama_client import OllamaClient

    class _FakeResp:
        def __init__(self, status_code: int) -> None:
            self.status_code = status_code

    class _FakeHttpClient:
        def __init__(self, fail_first: int = 0) -> None:
            self.calls: list[tuple[str, dict[str, object]]] = []
            self._fail_first = fail_first

        async def post(self, path: str, json: dict[str, object], timeout: float = 60.0) -> _FakeResp:
            self.calls.append((path, json))
            if len(self.calls) <= self._fail_first:
                raise ConnectionRefusedError("starting")
            return _FakeResp(200)

    async def _run() -> None:
        client = OllamaClient()
        fake = _FakeHttpClient(fail_first=1)
        client._client = fake

        # Blocked when GPU Guard is not local_ready
        client.set_gpu_guard_mode("zero_vram")
        assert await client.warmup(max_attempts=3, retry_delay_s=0.0) is False
        assert fake.calls == []
        assert client.vram_loaded is False

        # Retries transient connection error then warms up model
        client.set_gpu_guard_mode("local_ready")
        assert await client.warmup(max_attempts=3, retry_delay_s=0.0) is True
        assert len(fake.calls) == 2
        assert fake.calls[1][0] == "/api/generate"
        assert fake.calls[1][1] == {"model": "llama3.2:3b", "options": {"num_ctx": 4096}}
        assert client.vram_loaded is True

    asyncio.run(_run())


def test_ollama_warmup_auto_pulls_missing_model() -> None:
    import asyncio
    from jarvis_brain.router.ollama_client import OllamaClient

    class _FakeResp:
        def __init__(self, status_code: int) -> None:
            self.status_code = status_code

    class _PullingHttpClient:
        def __init__(self) -> None:
            self.calls: list[tuple[str, dict[str, object]]] = []
            self._pulled = False

        async def post(self, path: str, json: dict[str, object], timeout: float = 60.0) -> _FakeResp:
            self.calls.append((path, json))
            if path == "/api/generate":
                return _FakeResp(200 if self._pulled else 404)
            if path == "/api/pull":
                self._pulled = True
                return _FakeResp(200)
            return _FakeResp(500)

    async def _run() -> None:
        client = OllamaClient()
        fake = _PullingHttpClient()
        client._client = fake

        assert await client.warmup(max_attempts=3, retry_delay_s=0.0) is True
        assert [path for path, _ in fake.calls] == [
            "/api/generate",
            "/api/pull",
            "/api/generate",
        ]
        assert fake.calls[1][1] == {"model": "llama3.2:3b", "stream": False}
        assert client.vram_loaded is True

    asyncio.run(_run())


def test_stream_tts_chunks_splits_large_pcm_to_protocol_limit() -> None:
    import asyncio
    from jarvis_brain.ipc.protocol import MAX_AUDIO_PAYLOAD_BYTES, encode_audio_frame
    from jarvis_brain.tts.piper_engine import PiperCpuTts, stream_tts_chunks

    class _LargeTts(PiperCpuTts):
        def synthesize_pcm(self, text: str) -> bytes:
            # 80,000 bytes (> 32,768 MAX_AUDIO_PAYLOAD_BYTES), sample-aligned
            return b"\x01\x00" * 40000

    async def _chunks() -> Any:
        yield "Hello, Jarvis is online."

    sent: list[tuple[int, bytes, int, int]] = []

    async def _send_audio(epoch_id: int, pcm: bytes, sample_rate: int, channels: int) -> None:
        encode_audio_frame(epoch_id, pcm, sample_rate=sample_rate, channels=channels)
        sent.append((epoch_id, pcm, sample_rate, channels))

    async def _run() -> None:
        tts = _LargeTts(sample_rate=22050)
        count = await stream_tts_chunks(
            tts,
            _chunks(),
            epoch_id=7,
            active_epoch_fn=lambda: 7,
            send_audio_fn=_send_audio,
        )
        assert count == 3
        assert [len(frame[1]) for frame in sent] == [
            MAX_AUDIO_PAYLOAD_BYTES,
            MAX_AUDIO_PAYLOAD_BYTES,
            80000 - 2 * MAX_AUDIO_PAYLOAD_BYTES,
        ]
        assert all(frame[2] == 22050 and frame[3] == 1 for frame in sent)

    asyncio.run(_run())


def test_sanitize_text_for_speech_strips_markdown() -> None:
    from jarvis_brain.tts.piper_engine import sanitize_text_for_speech

    raw = "### Debug\n* **Network connectivity**: Check `ping` and *firewall*."
    assert sanitize_text_for_speech(raw) == "Debug Network connectivity: Check ping and firewall."


def test_ollama_stream_chat_sends_repeat_penalty_and_history() -> None:
    import asyncio
    import json as json_mod
    from jarvis_brain.router.ollama_client import OllamaClient

    captured: list[dict[str, Any]] = []

    class _FakeStreamCtx:
        async def __aenter__(self) -> Any:
            return self

        async def __aexit__(self, *_args: Any) -> None:
            return None

        def raise_for_status(self) -> None:
            return None

        async def aiter_lines(self) -> AsyncIterator[str]:
            yield json_mod.dumps({"message": {"content": "Hi"}, "done": True})

    class _FakeClient:
        def stream(self, method: str, path: str, json: dict[str, Any]) -> _FakeStreamCtx:
            captured.append(json)
            return _FakeStreamCtx()

    async def _run() -> None:
        client = OllamaClient()
        client._client = _FakeClient()
        tokens = [
            tok
            async for tok in client.stream_chat(
                "What next?",
                "System",
                history=[{"role": "user", "content": "Hello"}],
            )
        ]
        assert tokens == ["Hi"]
        assert len(captured) == 1
        opts = captured[0]["options"]
        assert opts["repeat_penalty"] == 1.15
        assert opts["repeat_last_n"] == 128
        assert opts["num_predict"] == 320
        assert captured[0]["messages"] == [
            {"role": "system", "content": "System"},
            {"role": "user", "content": "Hello"},
            {"role": "user", "content": "What next?"},
        ]

    asyncio.run(_run())


def test_stream_tts_chunks_does_not_block_event_loop(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import asyncio
    import concurrent.futures
    import threading
    import types
    from jarvis_brain.tts.piper_engine import PiperCpuTts, stream_tts_chunks

    class _SlowTts(PiperCpuTts):
        def synthesize_pcm(self, text: str) -> bytes:
            time.sleep(0.15)
            return b"\x01\x00" * 64

    async def _chunks() -> AsyncIterator[str]:
        yield "Hello Jarvis."

    sent: list[tuple[int, bytes, int, int]] = []

    async def _send_audio(epoch_id: int, pcm: bytes, sample_rate: int, channels: int) -> None:
        sent.append((epoch_id, pcm, sample_rate, channels))

    async def _run() -> int:
        ticks = 0
        stop = asyncio.Event()

        async def _heartbeat() -> None:
            nonlocal ticks
            while not stop.is_set():
                await asyncio.sleep(0.01)
                ticks += 1

        hb_task = asyncio.create_task(_heartbeat())
        try:
            count = await stream_tts_chunks(
                _SlowTts(sample_rate=22050),
                _chunks(),
                epoch_id=1,
                active_epoch_fn=lambda: 1,
                send_audio_fn=_send_audio,
            )
            assert count == 1
        finally:
            stop.set()
            await hb_task
        return ticks

    heartbeat_ticks = asyncio.run(_run())
    assert heartbeat_ticks >= 8, (
        f"Event loop was blocked during TTS synthesis: heartbeat_ticks={heartbeat_ticks} < 8"
    )

    # Verify concurrent _try_load_voice calls construct the voice only once.
    model_file = tmp_path / "dummy.onnx"
    model_file.write_bytes(b"onnx")
    load_calls = 0
    load_count_lock = threading.Lock()
    barrier = threading.Barrier(4)

    class _FakeConfig:
        sample_rate = 22050

    class _FakeVoice:
        config = _FakeConfig()

    class _FakePiperVoice:
        @staticmethod
        def load(path: str) -> _FakeVoice:
            nonlocal load_calls
            with load_count_lock:
                load_calls += 1
            time.sleep(0.05)
            return _FakeVoice()

    fake_piper_pkg = types.ModuleType("piper")
    fake_piper_voice_mod = types.ModuleType("piper.voice")
    fake_piper_voice_mod.PiperVoice = _FakePiperVoice  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "piper", fake_piper_pkg)
    monkeypatch.setitem(sys.modules, "piper.voice", fake_piper_voice_mod)

    tts = PiperCpuTts(model_path=model_file)

    def _worker() -> object:
        barrier.wait(timeout=2.0)
        return tts._try_load_voice()

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        voices = list(pool.map(lambda _: _worker(), range(4)))

    assert load_calls == 1, f"Expected single PiperVoice.load call, got {load_calls}"
    assert all(v is voices[0] and v is not None for v in voices)


def test_stream_tts_chunks_drops_pcm_if_epoch_changes_during_synthesis() -> None:
    import asyncio
    from jarvis_brain.tts.piper_engine import PiperCpuTts, stream_tts_chunks

    current_epoch = 1

    class _EpochBumpingTts(PiperCpuTts):
        def synthesize_pcm(self, text: str) -> bytes:
            nonlocal current_epoch
            current_epoch = 2
            return b"\x01\x00" * 64

    async def _chunks() -> AsyncIterator[str]:
        yield "Should be dropped after synthesis."

    sent: list[tuple[int, bytes, int, int]] = []

    async def _send_audio(epoch_id: int, pcm: bytes, sample_rate: int, channels: int) -> None:
        sent.append((epoch_id, pcm, sample_rate, channels))

    async def _run() -> int:
        return await stream_tts_chunks(
            _EpochBumpingTts(sample_rate=22050),
            _chunks(),
            epoch_id=1,
            active_epoch_fn=lambda: current_epoch,
            send_audio_fn=_send_audio,
        )

    sent_frames = asyncio.run(_run())
    assert sent_frames == 0
    assert sent == []


def test_hybrid_router_stream_reply_forwards_history_to_gemini() -> None:
    import asyncio

    captured: list[tuple[str, str, list[dict[str, str]] | None]] = []

    class _HistoryGemini:
        async def stream_generate(
            self,
            prompt: str,
            system_prompt: str,
            history: list[dict[str, str]] | None = None,
        ) -> AsyncIterator[str]:
            captured.append((prompt, system_prompt, history))
            yield "Gemini reply"

    async def _run() -> list[str]:
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_HistoryGemini(),
        )
        history = [
            {"role": "user", "content": "Hello Jarvis"},
            {"role": "assistant", "content": "Hello! How can I help?"},
        ]
        return [
            tok
            async for tok in router.stream_reply(
                "What did I just say?",
                prefer_local=False,
                history=history,
            )
        ]

    tokens = asyncio.run(_run())
    assert tokens == ["Gemini reply"]
    assert len(captured) == 1
    assert captured[0][2] == [
        {"role": "user", "content": "Hello Jarvis"},
        {"role": "assistant", "content": "Hello! How can I help?"},
    ]


def test_gemini_client_stream_generate_includes_history_in_contents() -> None:
    import asyncio
    import json as json_mod
    from typing import Any
    from jarvis_brain.router.gemini_client import GeminiClient

    captured: list[dict[str, Any]] = []

    class _FakeStreamCtx:
        async def __aenter__(self) -> Any:
            return self

        async def __aexit__(self, *_args: Any) -> None:
            return None

        def raise_for_status(self) -> None:
            return None

        async def aiter_lines(self) -> AsyncIterator[str]:
            payload = {"candidates": [{"content": {"parts": [{"text": "Hi!"}]}}]}
            yield f"data: {json_mod.dumps(payload)}"

    class _FakeClient:
        def stream(self, method: str, url: str, json: dict[str, Any]) -> _FakeStreamCtx:
            captured.append(json)
            return _FakeStreamCtx()

    async def _run() -> list[str]:
        client = GeminiClient(api_key="test-key")
        client._client = _FakeClient()
        return [
            tok
            async for tok in client.stream_generate(
                "Follow up?",
                "System",
                history=[
                    {"role": "user", "content": "Hi"},
                    {"role": "assistant", "content": "Hello!"},
                ],
            )
        ]

    tokens = asyncio.run(_run())
    assert tokens == ["Hi!"]
    assert len(captured) == 1
    assert captured[0]["contents"] == [
        {"role": "user", "parts": [{"text": "Hi"}]},
        {"role": "model", "parts": [{"text": "Hello!"}]},
        {"role": "user", "parts": [{"text": "Follow up?"}]},
    ]


def test_worker_get_time_speaks_formatted_local_time(tmp_path: Path) -> None:
    import asyncio
    from datetime import datetime, timedelta
    from typing import Any
    from jarvis_brain.ipc.protocol import AudioFrameHeader
    from jarvis_brain.main import JarvisBrainWorker
    from jarvis_brain.memory.sqlite_store import open_jarvis_db

    class _FakeTransport:
        def __init__(self) -> None:
            self.ctrl_inbox: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=16)
            self.audio_inbox: asyncio.Queue[tuple[AudioFrameHeader, bytes]] = asyncio.Queue(
                maxsize=16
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

    async def _run() -> tuple[list[dict[str, Any]], list[tuple[int, bytes, int, int]], list[str]]:
        db_conn = open_jarvis_db(tmp_path / "jarvis.db")
        transport = _FakeTransport()
        tts = PiperCpuTts(model_path=None)
        router = HybridRouter(
            trie=FastCommandTrie(),
            ollama=_StubOllama(),
            gemini=_StubGemini(),
        )
        worker = JarvisBrainWorker(
            transport=transport,
            db_conn=db_conn,
            router=router,
            tts=tts,
            profile_path=tmp_path / "user_profile.md",
        )
        try:
            t_before = datetime.now()
            await worker._handle_utterance(1, "what time is it", emit_user_transcript=False)
            t_after = datetime.now()
            candidates: list[str] = []
            for dt in (t_before, t_after, t_before - timedelta(seconds=1)):
                raw = dt.strftime("%I:%M %p")
                candidates.append(raw)
                candidates.append(raw.lstrip("0"))
            return transport.sent_ctrl, transport.sent_audio, candidates
        finally:
            db_conn.close()

    sent_ctrl, sent_audio, candidates = asyncio.run(_run())
    jarvis_msgs = [
        m for m in sent_ctrl if m.get("type") == "transcript" and m.get("speaker") == "Jarvis"
    ]
    assert len(jarvis_msgs) == 1
    reply = str(jarvis_msgs[0]["text"])
    assert reply != "Checking the current time."
    assert any(t in reply for t in candidates), f"Expected local time in reply, got: {reply!r}"
    assert len(sent_audio) >= 1


if __name__ == "__main__":
    trie_stats = _stage1_trie_latency_impl()
    fallback_ms = _piper_fallback_microbench_impl()
    test_hybrid_router_gpu_guard_decisions()
    test_embedder_fallback_warning_logged()
    print(
        f"Stage-1 Trie: p50={trie_stats['p50_ms']:.4f} ms, "
        f"p99={trie_stats['p99_ms']:.4f} ms, max={trie_stats['max_ms']:.4f} ms"
    )
    print(f"Synthetic Piper fallback micro-bench (NOT real TTS gate): {fallback_ms:.4f} ms")
    if _PIPER_MODEL_PATH.exists():
        real_ttfa = _real_piper_ttfa_impl()
        print(f"Real Piper ONNX TTFA: {real_ttfa:.4f} ms (gate < 1500 ms)")
    else:
        print(f"Real Piper ONNX TTFA: SKIPPED (missing model at {_PIPER_MODEL_PATH})")
    print("HybridRouter GPU Guard decisions: PASSED")
    print("CpuEmbedder fallback warning: PASSED")
