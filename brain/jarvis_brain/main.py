from __future__ import annotations

import asyncio
import logging
import math
import sqlite3
import struct
import sys
from collections import deque
from collections.abc import AsyncIterator, Callable, Coroutine
from datetime import datetime
from pathlib import Path
from typing import Any, Final, Protocol

from jarvis_brain.ipc.pipe_client import DualPipeClient
from jarvis_brain.ipc.protocol import AudioFrameHeader, is_system_scoped
from jarvis_brain.memory.consolidator import MemoryConsolidator
from jarvis_brain.memory.hybrid_search import HybridSearcher
from jarvis_brain.memory.profile_sync import sync_markdown_to_sqlite
from jarvis_brain.memory.sqlite_store import get_connection_lock, open_jarvis_db
from jarvis_brain.router.antigravity_bridge import AntigravityBridge
from jarvis_brain.router.fast_trie import FastCommandTrie
from jarvis_brain.router.gemini_client import GeminiClient
from jarvis_brain.router.hybrid_router import HybridRouter
from jarvis_brain.router.ollama_client import OllamaClient
from jarvis_brain.stt.whisper_cpu import WhisperCpuStt
from jarvis_brain.tts.kokoro_engine import KokoroCpuTts
from jarvis_brain.tts.piper_engine import PiperCpuTts, stream_tts_chunks
from jarvis_brain.tts.sentence_chunker import iter_sentence_chunks
from jarvis_brain.vision.vision_router import VisionRouter, encode_webp_max_1280
from jarvis_brain.vision.vlm_swapper import VlmSwapper

logger = logging.getLogger(__name__)

MAX_UTTERANCE_BYTES: Final[int] = 16000 * 2 * 30  # 30 s @ 16 kHz mono int16_t

_VOLUME_INTENT_TO_ACTION: Final[dict[str, str]] = {
    "volume_mute": "mute",
    "volume_unmute": "unmute",
    "volume_up": "up",
    "volume_down": "down",
    "volume_set": "set",
}

_SCREEN_VISION_PHRASES: Final[tuple[str, ...]] = (
    "on my screen",
    "see my screen",
    "look at my screen",
    "read my screen",
    "screen error",
    "what is on screen",
    "what's on screen",
    "what's on my screen",
    "what is on my screen",
    "on the screen",
)


def _is_screen_vision_query(utterance: str) -> bool:
    q = utterance.lower()
    return any(phrase in q for phrase in _SCREEN_VISION_PHRASES)


def _bmp_file_to_webp(image_path: Path) -> bytes | None:
    try:
        from PIL import Image  # type: ignore[import-not-found]
    except ImportError:
        return None
    if not image_path.exists():
        return None
    with Image.open(image_path) as img:
        rgba = img.convert("RGBA")
        bgra_bytes = rgba.tobytes("raw", "BGRA")
        return encode_webp_max_1280(bgra_bytes, rgba.width, rgba.height)


class PipeTransport(Protocol):
    ctrl_inbox: asyncio.Queue[dict[str, Any]]
    audio_inbox: asyncio.Queue[tuple[AudioFrameHeader, bytes]]

    async def send_ctrl(self, payload: dict[str, Any]) -> None: ...

    async def send_audio(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        sample_rate: int = 16000,
        channels: int = 1,
    ) -> None: ...


def generate_test_tone_pcm(
    sample_rate: int = 24000,
    freq_hz: float = 440.0,
    num_samples: int = 480,
) -> bytes:
    """Generate a mono int16_t sine-wave chunk for IPC verification."""
    samples = [
        int(8000.0 * math.sin(2.0 * math.pi * freq_hz * i / sample_rate))
        for i in range(num_samples)
    ]
    return struct.pack(f"<{len(samples)}h", *samples)


class EpochSessionWorker:
    """Lightweight echo worker used by Phase 1B epoch-cancellation tests."""

    def __init__(self, transport: Any) -> None:
        self._transport = transport
        self.active_epoch: int = 1
        self.gpu_guard_mode: str = "local_ready"
        self._active_stream_task: asyncio.Task[None] | None = None
        self.aborted_epochs: list[int] = []

    def cancel_epoch(self, new_epoch: int) -> None:
        if new_epoch <= self.active_epoch:
            return
        self.aborted_epochs.append(self.active_epoch)
        self.active_epoch = new_epoch
        if self._active_stream_task is not None and not self._active_stream_task.done():
            self._active_stream_task.cancel()

    async def _echo_stream(
        self, epoch_id: int, pcm_bytes: bytes, sample_rate: int, channels: int
    ) -> None:
        try:
            if epoch_id != self.active_epoch:
                return
            await self._transport.send_audio(
                epoch_id=epoch_id,
                pcm_bytes=pcm_bytes,
                sample_rate=sample_rate,
                channels=channels,
            )
        except asyncio.CancelledError:
            return

    async def handle_ctrl_loop(self) -> None:
        while True:
            msg = await self._transport.ctrl_inbox.get()
            msg_type = str(msg.get("type", ""))
            if is_system_scoped(msg_type):
                if msg_type == "gpu_guard":
                    self.gpu_guard_mode = str(msg.get("mode", self.gpu_guard_mode))
                continue
            if "epoch_id" not in msg:
                continue
            epoch_id = int(msg["epoch_id"])
            if msg_type == "cancel":
                self.cancel_epoch(epoch_id)

    async def handle_audio_loop(self) -> None:
        while True:
            header, pcm_bytes = await self._transport.audio_inbox.get()
            if header.epoch_id < self.active_epoch:
                continue
            if header.epoch_id > self.active_epoch:
                self.cancel_epoch(header.epoch_id)
            if self._active_stream_task is not None and not self._active_stream_task.done():
                await self._active_stream_task
            self._active_stream_task = asyncio.create_task(
                self._echo_stream(
                    epoch_id=header.epoch_id,
                    pcm_bytes=pcm_bytes,
                    sample_rate=header.sample_rate,
                    channels=header.channels,
                )
            )


class JarvisBrainWorker:
    """Full Process B async worker: STT -> HybridRouter -> SentenceChunker -> TTS + Memory/Vision."""

    def __init__(
        self,
        transport: PipeTransport,
        db_conn: sqlite3.Connection | None = None,
        stt: WhisperCpuStt | None = None,
        router: HybridRouter | None = None,
        tts: PiperCpuTts | None = None,
        kokoro: KokoroCpuTts | None = None,
        vision_router: VisionRouter | None = None,
        profile_path: Path = Path("data/user_profile.md"),
        db_path: Path = Path("data/jarvis.db"),
    ) -> None:
        self._transport = transport
        self._owns_db_conn = db_conn is None
        self._conn = db_conn if db_conn is not None else open_jarvis_db(db_path)
        self._profile_path = profile_path

        self.ollama = OllamaClient()
        self.gemini = GeminiClient()
        self.vlm_swapper = VlmSwapper(text_llm=self.ollama)
        self.antigravity = AntigravityBridge()
        self.stt = stt or WhisperCpuStt()
        self.router = router or HybridRouter(
            trie=FastCommandTrie(),
            ollama=self.ollama,
            gemini=self.gemini,
            vlm_swapper=self.vlm_swapper,
        )
        self.tts = tts or PiperCpuTts()
        self.kokoro = kokoro or KokoroCpuTts()
        self.vision_router = vision_router or VisionRouter(vlm_swapper=self.vlm_swapper)
        self.searcher = HybridSearcher(self._conn)
        self.consolidator = MemoryConsolidator(self._conn, profile_path=self._profile_path)

        self.active_epoch: int = 1
        self.is_idle: bool = True
        self.recent_utterances: list[str] = []
        self._chat_history: deque[dict[str, str]] = deque(maxlen=12)
        self._utterance_buffers: dict[int, bytearray] = {}
        self._audio_arrived_events: dict[int, asyncio.Event] = {}
        self._pending_vision_queries: dict[int, str] = {}
        self._active_turn_task: asyncio.Task[None] | None = None
        self._active_turn_epoch: int = 0
        self._pending_turn_tasks: list[asyncio.Task[None]] = []
        self._idle_event = asyncio.Event()
        self._idle_event.set()

    def get_active_epoch(self) -> int:
        return self.active_epoch

    def cancel_epoch(self, new_epoch: int) -> None:
        if new_epoch <= self.active_epoch:
            return
        self.active_epoch = new_epoch
        for stale_epoch in [e for e in self._utterance_buffers if e < new_epoch]:
            del self._utterance_buffers[stale_epoch]
        for stale_epoch in [e for e in self._audio_arrived_events if e < new_epoch]:
            ev = self._audio_arrived_events.pop(stale_epoch)
            ev.set()
        for stale_epoch in [e for e in self._pending_vision_queries if e < new_epoch]:
            del self._pending_vision_queries[stale_epoch]
        self._pending_turn_tasks = [t for t in self._pending_turn_tasks if not t.done()]
        for task in self._pending_turn_tasks:
            task.cancel()
        if self._active_turn_task is not None and not self._active_turn_task.done():
            self._active_turn_task.cancel()

    async def _retire_tasks(self, tasks: list[asyncio.Task[None]]) -> None:
        for task in tasks:
            if not task.done():
                task.cancel()
        for task in tasks:
            try:
                await task
            except asyncio.CancelledError:
                pass
        current = asyncio.current_task()
        if current is not None and current.cancelling() > 0:
            raise asyncio.CancelledError

    async def _retire_active_turn(self) -> None:
        tasks = [t for t in self._pending_turn_tasks if not t.done()]
        if (
            self._active_turn_task is not None
            and not self._active_turn_task.done()
            and self._active_turn_task not in tasks
        ):
            tasks.append(self._active_turn_task)
        self._pending_turn_tasks.clear()
        await self._retire_tasks(tasks)

    def _on_turn_task_done(self, done_task: asyncio.Task[None]) -> None:
        self._pending_turn_tasks = [
            t for t in self._pending_turn_tasks if not t.done() and t is not done_task
        ]
        if self._active_turn_task is done_task:
            self._active_turn_task = None
        if not self._pending_turn_tasks:
            self.is_idle = True
            self._idle_event.set()

    async def _run_turn_safe(
        self,
        epoch_id: int,
        coro_factory: Callable[[], Coroutine[Any, Any, None]],
    ) -> None:
        """Execute a turn coroutine while isolating exceptions from TaskGroup."""
        try:
            await coro_factory()
        except asyncio.CancelledError:
            return
        except Exception as exc:
            logger.warning("Turn failed for epoch %d: %s", epoch_id, exc, exc_info=True)
            if epoch_id == self.active_epoch:
                try:
                    await self._transport.send_ctrl(
                        {
                            "type": "transcript",
                            "epoch_id": epoch_id,
                            "speaker": "Jarvis",
                            "text": f"[Error] {exc}",
                        }
                    )
                except Exception:
                    logger.warning(
                        "Failed to emit error transcript for epoch %d",
                        epoch_id,
                        exc_info=True,
                    )

    async def _emit_token_stream(
        self,
        epoch_id: int,
        token_iter: AsyncIterator[str],
    ) -> None:
        """Stream LLM/VLM tokens through sentence chunker -> TTS and emit Jarvis transcript."""
        collected_reply: list[str] = []

        async def _collect_tokens() -> AsyncIterator[str]:
            async for tok in token_iter:
                if epoch_id != self.active_epoch:
                    break
                collected_reply.append(tok)
                yield tok

        chunks = iter_sentence_chunks(_collect_tokens())
        await stream_tts_chunks(
            self.tts,
            chunks,
            epoch_id=epoch_id,
            active_epoch_fn=self.get_active_epoch,
            send_audio_fn=self._transport.send_audio,
        )

        reply_text = "".join(collected_reply).strip()
        if epoch_id == self.active_epoch and reply_text:
            await self._transport.send_ctrl(
                {
                    "type": "transcript",
                    "epoch_id": epoch_id,
                    "speaker": "Jarvis",
                    "text": reply_text,
                }
            )

    async def _emit_streamed_llm_reply(
        self,
        epoch_id: int,
        prompt: str,
        user_utterance: str | None = None,
    ) -> None:
        history = list(self._chat_history)
        collected: list[str] = []

        async def _track_reply() -> AsyncIterator[str]:
            async for tok in self.router.stream_reply(prompt, history=history):
                collected.append(tok)
                yield tok

        await self._emit_token_stream(epoch_id, _track_reply())
        reply_text = "".join(collected).strip()
        if epoch_id == self.active_epoch and reply_text and user_utterance:
            self._chat_history.append({"role": "user", "content": user_utterance})
            self._chat_history.append({"role": "assistant", "content": reply_text})

    async def _emit_spoken_reply(self, epoch_id: int, text: str) -> None:
        clean = text.strip()
        if not clean or epoch_id != self.active_epoch:
            return

        async def _single_chunk() -> AsyncIterator[str]:
            yield clean

        await stream_tts_chunks(
            self.tts,
            _single_chunk(),
            epoch_id=epoch_id,
            active_epoch_fn=self.get_active_epoch,
            send_audio_fn=self._transport.send_audio,
        )
        if epoch_id == self.active_epoch:
            await self._transport.send_ctrl(
                {
                    "type": "transcript",
                    "epoch_id": epoch_id,
                    "speaker": "Jarvis",
                    "text": clean,
                }
            )

    def _extract_epoch_id(self, msg: dict[str, Any]) -> int:
        raw_epoch = msg.get("epoch_id")
        if raw_epoch is not None:
            return int(raw_epoch)
        req_id = str(msg.get("request_id", ""))
        if req_id.startswith("epoch-"):
            try:
                return int(req_id[len("epoch-") :])
            except ValueError:
                pass
        return self.active_epoch

    async def _spawn_turn(
        self,
        epoch_id: int,
        coro_factory: Callable[[], Coroutine[Any, Any, None]],
        *,
        chain_same_epoch: bool = False,
    ) -> None:
        if epoch_id > self.active_epoch:
            self.cancel_epoch(epoch_id)
        prev_task: asyncio.Task[None] | None = None
        prev_tasks: list[asyncio.Task[None]] = []
        if (
            chain_same_epoch
            and self._active_turn_epoch == epoch_id
            and self._active_turn_task is not None
            and not self._active_turn_task.done()
        ):
            prev_task = self._active_turn_task
        else:
            prev_tasks = [t for t in self._pending_turn_tasks if not t.done()]
            if (
                self._active_turn_task is not None
                and not self._active_turn_task.done()
                and self._active_turn_task not in prev_tasks
            ):
                prev_tasks.append(self._active_turn_task)
            self._pending_turn_tasks.clear()
            for task in prev_tasks:
                task.cancel()

        async def _run() -> None:
            if prev_tasks:
                await self._retire_tasks(prev_tasks)
            if prev_task is not None and not prev_task.done():
                try:
                    await prev_task
                except asyncio.CancelledError:
                    if not prev_task.done():
                        prev_task.cancel()
                        while not prev_task.done():
                            try:
                                await prev_task
                            except asyncio.CancelledError:
                                if not prev_task.done():
                                    prev_task.cancel()
                            except Exception:
                                break
                    raise
            if epoch_id != self.active_epoch:
                return
            await coro_factory()

        self.is_idle = False
        self._idle_event.clear()
        self._active_turn_epoch = epoch_id
        task = asyncio.create_task(self._run_turn_safe(epoch_id, _run))
        self._active_turn_task = task
        self._pending_turn_tasks = [t for t in self._pending_turn_tasks if not t.done()]
        self._pending_turn_tasks.append(task)
        task.add_done_callback(self._on_turn_task_done)

    async def _handle_vision_result(
        self,
        epoch_id: int,
        query: str,
        msg: dict[str, Any],
    ) -> None:
        """Route C++ DXGI+OCR vision_result through WinRT OCR / VlmSwapper / Gemini WebP."""
        image_path_str = str(msg.get("image_path", "")).strip()
        image_path = Path(image_path_str) if image_path_str else None
        try:
            if epoch_id < self.active_epoch:
                return
            if msg.get("blocked_by_privacy"):
                reason = str(msg.get("error", "")).strip() or (
                    "Screen capture was blocked by the privacy filter."
                )
                await self._emit_spoken_reply(epoch_id, reason)
                return

            ocr_text = str(msg.get("ocr_text", "")).strip()
            ok = bool(msg.get("ok", True))
            if (
                not ok
                and not ocr_text
                and (image_path is None or not await asyncio.to_thread(image_path.exists))
            ):
                err = str(msg.get("error", "")).strip() or "Screen capture failed."
                await self._emit_spoken_reply(epoch_id, f"Screen capture failed: {err}")
                return

            route = VisionRouter.decide_route(
                query=query,
                gpu_guard_mode=self.router.gpu_guard_mode,
                prefer_local_vlm=(self.router.gpu_guard_mode == "local_ready"),
                has_ocr_text=bool(ocr_text),
            )

            if route.backend == "winrt_ocr" and ocr_text:
                await self._emit_streamed_llm_reply(
                    epoch_id, f"Screen OCR:\n{ocr_text}\n\nQuestion: {query}"
                )
                return

            webp_bytes: bytes | None = None
            if image_path is not None:
                webp_bytes = await asyncio.to_thread(_bmp_file_to_webp, image_path)

            if webp_bytes is not None:
                if route.backend == "local_vlm":
                    reply = await self.vlm_swapper.infer_single_frame(query, webp_bytes)
                    await self._emit_spoken_reply(epoch_id, reply)
                    return
                if route.backend == "gemini_webp":
                    try:
                        await self._emit_token_stream(
                            epoch_id,
                            self.vision_router.stream_gemini_webp(query, webp_bytes),
                        )
                        return
                    except Exception:
                        if not ocr_text:
                            raise

            if ocr_text:
                await self._emit_streamed_llm_reply(
                    epoch_id, f"Screen OCR:\n{ocr_text}\n\nQuestion: {query}"
                )
                return

            await self._emit_spoken_reply(
                epoch_id, "No screen text or visual frame was available."
            )
        finally:
            if image_path is not None:
                await asyncio.to_thread(image_path.unlink, missing_ok=True)

    async def _handle_find_files_result(self, epoch_id: int, msg: dict[str, Any]) -> None:
        paths: list[str] = []
        for entry in msg.get("files", []):
            if isinstance(entry, dict):
                p = str(entry.get("path", "")).strip()
            else:
                p = str(entry).strip()
            if p:
                paths.append(p)
            if len(paths) >= 5:
                break

        reply = (
            "Found files:\n" + "\n".join(paths)
            if paths
            else "No matching files found."
        )
        await self._emit_spoken_reply(epoch_id, reply)

    async def _handle_tool_result(self, epoch_id: int, msg: dict[str, Any]) -> None:
        status = str(msg.get("status", "")).strip().lower()
        executable = str(msg.get("executable", "")).strip()
        kind = str(msg.get("kind", "")).strip()
        detail = str(msg.get("detail", "")).strip()
        reason = str(msg.get("reason", "")).strip()

        if status in ("denied", "rejected", "error", "failed"):
            notice = detail or reason or (
                f"Action {status}" + (f" for {executable}." if executable else ".")
            )
            await self._emit_spoken_reply(epoch_id, notice)
            return

        if kind == "volume_media" or executable == "wasapi_volume":
            notice = detail or f"Volume {status or 'updated'}."
            await self._emit_spoken_reply(epoch_id, notice)
            return

        if detail:
            await self._emit_spoken_reply(epoch_id, detail)

    async def _handle_tool_confirmation(self, epoch_id: int, msg: dict[str, Any]) -> None:
        executable = str(msg.get("executable", "")).strip() or "command"
        argv = [str(a) for a in msg.get("argv", []) if str(a).strip()]
        cmd_text = " ".join([executable, *argv])
        await self._emit_spoken_reply(
            epoch_id, f"Awaiting your confirmation to run {cmd_text}."
        )

    async def _handle_utterance(
        self,
        epoch_id: int,
        utterance: str,
        *,
        emit_user_transcript: bool,
    ) -> None:
        """Route a resolved user utterance through Trie/memory/LLM and stream TTS."""
        self.recent_utterances.append(utterance)
        if len(self.recent_utterances) > 32:
            self.recent_utterances.pop(0)

        if emit_user_transcript:
            await self._transport.send_ctrl(
                {
                    "type": "transcript",
                    "epoch_id": epoch_id,
                    "speaker": "User",
                    "text": utterance,
                }
            )

        decision = self.router.decide(utterance)
        if decision.fast_command is not None:
            cmd = decision.fast_command
            if cmd.intent in ("open_app", "close_app"):
                kind = "launch_app" if cmd.intent == "open_app" else "close_app"
                exe = cmd.args.get("app", "")
                if exe and not exe.lower().endswith(".exe"):
                    exe = f"{exe}.exe"
                await self._transport.send_ctrl(
                    {
                        "type": "tool_request",
                        "epoch_id": epoch_id,
                        "kind": kind,
                        "executable": exe,
                        "argv": [],
                    }
                )
                return
            if cmd.intent in _VOLUME_INTENT_TO_ACTION:
                action = _VOLUME_INTENT_TO_ACTION[cmd.intent]
                argv = [action]
                if action == "set":
                    level = str(cmd.args.get("level", "")).strip()
                    if level:
                        argv.append(level)
                await self._transport.send_ctrl(
                    {
                        "type": "tool_request",
                        "epoch_id": epoch_id,
                        "kind": "volume_media",
                        "executable": "wasapi_volume",
                        "argv": argv,
                    }
                )
                return
            if cmd.intent == "file_lookup":
                await self._transport.send_ctrl(
                    {
                        "type": "find_files_request",
                        "epoch_id": epoch_id,
                        "request_id": f"epoch-{epoch_id}",
                        "query": cmd.args.get("query", ""),
                    }
                )
                return
            if cmd.intent == "get_time":
                now_str = datetime.now().strftime("%I:%M %p").lstrip("0")
                await self._emit_spoken_reply(epoch_id, f"It is currently {now_str}.")
                return
        elif _is_screen_vision_query(utterance):
            self._pending_vision_queries[epoch_id] = utterance
            await self._transport.send_ctrl(
                {
                    "type": "vision_request",
                    "epoch_id": epoch_id,
                    "request_id": f"vision-{epoch_id}",
                    "query": utterance,
                    "capture_image": True,
                }
            )
            return

        augmented_prompt = utterance
        if decision.fast_command is None:
            memory_hits = await asyncio.to_thread(self.searcher.search, utterance, 3)
            if memory_hits:
                ctx = "\n".join(hit.content for hit in memory_hits)
                augmented_prompt = f"Relevant context:\n{ctx}\n\nUser: {utterance}"

        await self._emit_streamed_llm_reply(
            epoch_id, augmented_prompt, user_utterance=utterance
        )

    async def process_speech_turn(self, epoch_id: int, pcm_bytes: bytes) -> None:
        """Transcribe buffered speech PCM for epoch_id and run the utterance turn."""
        stt_res = await asyncio.to_thread(
            self.stt.transcribe, epoch_id, pcm_bytes, self.get_active_epoch
        )
        if stt_res.aborted or not stt_res.text or epoch_id != self.active_epoch:
            return
        await self._handle_utterance(
            epoch_id, stt_res.text, emit_user_transcript=True
        )

    async def _process_speech_end(self, epoch_id: int, expected_bytes: int) -> None:
        """Drain trailing audio frames up to expected_bytes before running STT."""
        try:
            if expected_bytes > 0:
                target_bytes = min(expected_bytes, MAX_UTTERANCE_BYTES)
                buf = self._utterance_buffers.get(epoch_id)
                if buf is None or len(buf) < target_bytes:
                    ev = self._audio_arrived_events.setdefault(epoch_id, asyncio.Event())
                    loop = asyncio.get_running_loop()
                    deadline = loop.time() + 0.150
                    while epoch_id >= self.active_epoch:
                        buf = self._utterance_buffers.get(epoch_id)
                        if buf is not None and len(buf) >= target_bytes:
                            break
                        remaining = deadline - loop.time()
                        if remaining <= 0:
                            break
                        ev.clear()
                        try:
                            await asyncio.wait_for(ev.wait(), timeout=remaining)
                        except TimeoutError:
                            break
        finally:
            self._audio_arrived_events.pop(epoch_id, None)

        pcm_buf = self._utterance_buffers.pop(epoch_id, None)
        if pcm_buf and epoch_id >= self.active_epoch:
            await self.process_speech_turn(epoch_id, bytes(pcm_buf))

    async def process_text_turn(self, epoch_id: int, text: str) -> None:
        """Process a direct text_query turn without invoking STT."""
        utterance = text.strip()
        if not utterance or epoch_id != self.active_epoch:
            return
        await self._handle_utterance(
            epoch_id, utterance, emit_user_transcript=False
        )

    async def handle_ctrl_loop(self) -> None:
        while True:
            msg = await self._transport.ctrl_inbox.get()
            msg_type = str(msg.get("type", ""))

            if is_system_scoped(msg_type):
                if msg_type == "gpu_guard":
                    mode = str(msg.get("mode", "local_ready"))
                    await self.router.set_gpu_guard_mode(mode)
                elif msg_type == "profile_updated":
                    md_path = Path(str(msg.get("path", self._profile_path)))
                    await asyncio.to_thread(sync_markdown_to_sqlite, self._conn, md_path)
                elif msg_type == "vision_result":
                    epoch_id = self._extract_epoch_id(msg)
                    query = self._pending_vision_queries.pop(
                        epoch_id, str(msg.get("query", ""))
                    )
                    if epoch_id < self.active_epoch:
                        img_path = str(msg.get("image_path", "")).strip()
                        if img_path:
                            await asyncio.to_thread(Path(img_path).unlink, missing_ok=True)
                        continue
                    await self._spawn_turn(
                        epoch_id,
                        lambda eid=epoch_id, q=query, payload=dict(msg): (
                            self._handle_vision_result(eid, q, payload)
                        ),
                    )
                elif msg_type == "find_files_result":
                    epoch_id = self._extract_epoch_id(msg)
                    if epoch_id < self.active_epoch:
                        continue
                    await self._spawn_turn(
                        epoch_id,
                        lambda eid=epoch_id, payload=dict(msg): (
                            self._handle_find_files_result(eid, payload)
                        ),
                        chain_same_epoch=True,
                    )
                continue

            if "epoch_id" not in msg:
                continue
            epoch_id = int(msg["epoch_id"])
            if msg_type == "cancel":
                self.cancel_epoch(epoch_id)
            elif msg_type == "speech_start":
                if epoch_id < self.active_epoch:
                    continue
                if epoch_id > self.active_epoch:
                    self.cancel_epoch(epoch_id)
                self._utterance_buffers.setdefault(epoch_id, bytearray())
            elif msg_type == "speech_end":
                if epoch_id >= self.active_epoch:
                    expected_bytes = int(msg.get("expected_bytes", 0) or 0)
                    await self._spawn_turn(
                        epoch_id,
                        lambda eid=epoch_id, exp=expected_bytes: self._process_speech_end(
                            eid, exp
                        ),
                    )
                else:
                    self._utterance_buffers.pop(epoch_id, None)
                    self._audio_arrived_events.pop(epoch_id, None)
            elif msg_type == "text_query":
                text = str(msg.get("text", "")).strip()
                if text and epoch_id >= self.active_epoch:
                    await self._spawn_turn(
                        epoch_id,
                        lambda eid=epoch_id, query=text: self.process_text_turn(
                            eid, query
                        ),
                    )
            elif msg_type == "tool_result":
                if epoch_id < self.active_epoch:
                    continue
                await self._spawn_turn(
                    epoch_id,
                    lambda eid=epoch_id, payload=dict(msg): (
                        self._handle_tool_result(eid, payload)
                    ),
                    chain_same_epoch=True,
                )
            elif msg_type == "tool_confirmation":
                if epoch_id < self.active_epoch:
                    continue
                await self._spawn_turn(
                    epoch_id,
                    lambda eid=epoch_id, payload=dict(msg): (
                        self._handle_tool_confirmation(eid, payload)
                    ),
                    chain_same_epoch=True,
                )

    async def handle_audio_loop(self) -> None:
        while True:
            header, pcm_bytes = await self._transport.audio_inbox.get()
            if header.epoch_id < self.active_epoch:
                continue
            if header.epoch_id > self.active_epoch:
                self.cancel_epoch(header.epoch_id)
            buf = self._utterance_buffers.setdefault(header.epoch_id, bytearray())
            remaining = MAX_UTTERANCE_BYTES - len(buf)
            if remaining > 0 and pcm_bytes:
                buf.extend(pcm_bytes[:remaining])
            ev = self._audio_arrived_events.get(header.epoch_id)
            if ev is not None:
                ev.set()

    async def handle_idle_consolidation_loop(self, stop_event: asyncio.Event | None = None) -> None:
        while stop_event is None or not stop_event.is_set():
            await self._idle_event.wait()
            if self.recent_utterances and self.router.gpu_guard_mode == "local_ready":
                batch = list(self.recent_utterances)
                self.recent_utterances.clear()
                await asyncio.to_thread(
                    self.consolidator.consolidate_if_idle,
                    batch,
                    self.is_idle,
                    self.router.gpu_guard_mode,
                )
            if stop_event is not None:
                break
            # Wait for next turn transition instead of polling with sleep.
            self._idle_event.clear()

    async def warmup_ollama_on_startup(self) -> None:
        """Best-effort non-blocking model warm-up when Ollama becomes reachable."""
        try:
            ok = await self.ollama.warmup()
            if not ok:
                logger.info(
                    "Ollama startup warmup skipped or unavailable (gpu_guard_mode=%s)",
                    self.router.gpu_guard_mode,
                )
        except asyncio.CancelledError:
            raise
        except Exception:
            logger.warning("Ollama startup warmup failed", exc_info=True)

    async def aclose(self) -> None:
        """Close owned HTTP clients and SQLite connection without raising."""
        try:
            tasks = [t for t in self._pending_turn_tasks if not t.done()]
            if (
                self._active_turn_task is not None
                and not self._active_turn_task.done()
                and self._active_turn_task not in tasks
            ):
                tasks.append(self._active_turn_task)
            self._pending_turn_tasks.clear()
            self._active_turn_task = None
            for task in tasks:
                task.cancel()
            for task in tasks:
                try:
                    await task
                except (asyncio.CancelledError, Exception):
                    pass
        except (asyncio.CancelledError, Exception):
            pass
        finally:
            for closer in (self.ollama.close, self.gemini.close, self.vlm_swapper.close):
                try:
                    await closer()
                except (asyncio.CancelledError, Exception):
                    logger.warning("Failed closing client resource", exc_info=True)
            if self._owns_db_conn:
                try:
                    def _close_db() -> None:
                        with get_connection_lock(self._conn):
                            self._conn.close()

                    await asyncio.to_thread(_close_db)
                except Exception:
                    logger.warning("Failed closing owned SQLite connection", exc_info=True)


def _resolve_piper_model_path(models_dir: Path) -> Path:
    return next(
        (
            p
            for p in (
                models_dir / "en_GB-alan-medium.onnx",
                models_dir / "en_US-ryan-medium.onnx",
                models_dir / "en_US-lessac-medium.onnx",
            )
            if p.exists()
        ),
        models_dir / "en_US-lessac-medium.onnx",
    )


async def run_worker(echo_test: bool = False) -> None:
    client = DualPipeClient()
    await client.connect()

    if echo_test:
        echo_worker = EpochSessionWorker(client)
        try:
            await client.send_ctrl({"type": "worker_ready"})
            async with asyncio.TaskGroup() as tg:
                tg.create_task(client.run_ctrl_reader())
                tg.create_task(client.run_audio_reader())
                tg.create_task(echo_worker.handle_ctrl_loop())
                tg.create_task(echo_worker.handle_audio_loop())
        finally:
            await client.close()
        return

    project_root = Path(__file__).resolve().parents[2]
    data_dir = project_root / "data"
    models_dir = project_root / "models"
    piper_model_path = await asyncio.to_thread(_resolve_piper_model_path, models_dir)
    db_conn = await asyncio.to_thread(open_jarvis_db, data_dir / "jarvis.db")
    tts_engine = PiperCpuTts(model_path=piper_model_path)
    await asyncio.to_thread(tts_engine._try_load_voice)
    worker = JarvisBrainWorker(
        client,
        db_conn=db_conn,
        tts=tts_engine,
        profile_path=data_dir / "user_profile.md",
        db_path=data_dir / "jarvis.db",
    )
    try:
        async with asyncio.TaskGroup() as tg:
            tg.create_task(client.run_ctrl_reader())
            tg.create_task(client.run_audio_reader())
            tg.create_task(worker.handle_ctrl_loop())
            tg.create_task(worker.handle_audio_loop())
            tg.create_task(worker.handle_idle_consolidation_loop())
            tg.create_task(worker.warmup_ollama_on_startup())
            await client.send_ctrl({"type": "worker_ready"})
    finally:
        await worker.aclose()
        def _close_owned_db() -> None:
            with get_connection_lock(db_conn):
                db_conn.close()

        await asyncio.to_thread(_close_owned_db)
        await client.close()


def main() -> None:
    echo_test = "--echo-test" in sys.argv[1:]
    asyncio.run(run_worker(echo_test=echo_test))


if __name__ == "__main__":
    main()
