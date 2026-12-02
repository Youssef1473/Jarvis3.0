from __future__ import annotations

import asyncio
import ctypes
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from ctypes import wintypes
from dataclasses import dataclass
from typing import Any

from jarvis_brain.ipc.protocol import (
    AUDIO_HEADER_STRUCT,
    AUDIO_PIPE_NAME,
    CTRL_LENGTH_STRUCT,
    CTRL_PIPE_NAME,
    MAX_AUDIO_PAYLOAD_BYTES,
    MAX_CTRL_PAYLOAD_BYTES,
    AudioFrameHeader,
    decode_ctrl_payload,
    encode_audio_frame,
    encode_ctrl_message,
)

_GENERIC_READ = 0x80000000
_GENERIC_WRITE = 0x40000000
_OPEN_EXISTING = 3
_FILE_FLAG_OVERLAPPED = 0x40000000
_INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
_ERROR_FILE_NOT_FOUND = 2
_ERROR_IO_PENDING = 997
_ERROR_BROKEN_PIPE = 109
_ERROR_PIPE_BUSY = 231
_ERROR_NO_DATA = 232
_ERROR_PIPE_NOT_CONNECTED = 233
_PIPE_EOF_ERRORS = (_ERROR_BROKEN_PIPE, _ERROR_PIPE_NOT_CONNECTED, _ERROR_NO_DATA)


class _OVERLAPPED(ctypes.Structure):
    _fields_ = [
        ("Internal", ctypes.c_size_t),
        ("InternalHigh", ctypes.c_size_t),
        ("Offset", wintypes.DWORD),
        ("OffsetHigh", wintypes.DWORD),
        ("hEvent", wintypes.HANDLE),
    ]


_kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
_kernel32.CreateFileW.argtypes = [
    wintypes.LPCWSTR,
    wintypes.DWORD,
    wintypes.DWORD,
    wintypes.LPVOID,
    wintypes.DWORD,
    wintypes.DWORD,
    wintypes.HANDLE,
]
_kernel32.CreateFileW.restype = wintypes.HANDLE
_kernel32.CreateEventW.argtypes = [
    wintypes.LPVOID,
    wintypes.BOOL,
    wintypes.BOOL,
    wintypes.LPCWSTR,
]
_kernel32.CreateEventW.restype = wintypes.HANDLE
_kernel32.ResetEvent.argtypes = [wintypes.HANDLE]
_kernel32.ResetEvent.restype = wintypes.BOOL
_kernel32.ReadFile.argtypes = [
    wintypes.HANDLE,
    wintypes.LPVOID,
    wintypes.DWORD,
    ctypes.POINTER(wintypes.DWORD),
    ctypes.POINTER(_OVERLAPPED),
]
_kernel32.ReadFile.restype = wintypes.BOOL
_kernel32.WriteFile.argtypes = [
    wintypes.HANDLE,
    wintypes.LPCVOID,
    wintypes.DWORD,
    ctypes.POINTER(wintypes.DWORD),
    ctypes.POINTER(_OVERLAPPED),
]
_kernel32.WriteFile.restype = wintypes.BOOL
_kernel32.GetOverlappedResult.argtypes = [
    wintypes.HANDLE,
    ctypes.POINTER(_OVERLAPPED),
    ctypes.POINTER(wintypes.DWORD),
    wintypes.BOOL,
]
_kernel32.GetOverlappedResult.restype = wintypes.BOOL
_kernel32.CancelIoEx.argtypes = [wintypes.HANDLE, ctypes.POINTER(_OVERLAPPED)]
_kernel32.CancelIoEx.restype = wintypes.BOOL
_kernel32.WaitNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD]
_kernel32.WaitNamedPipeW.restype = wintypes.BOOL
_kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
_kernel32.CloseHandle.restype = wintypes.BOOL


@dataclass(slots=True)
class _OverlappedPipe:
    handle: int
    read_event: int
    write_event: int


def _close_overlapped_pipe_handles(pipe: _OverlappedPipe) -> None:
    """Close Win32 event and pipe handles owned by an _OverlappedPipe."""
    _kernel32.CloseHandle(pipe.read_event)
    _kernel32.CloseHandle(pipe.write_event)
    _kernel32.CloseHandle(pipe.handle)


def _open_overlapped_pipe(pipe_path: str, timeout_s: float = 5.0) -> _OverlappedPipe:
    """Open an overlapped Win32 named pipe client handle with bounded startup retry."""
    deadline = time.monotonic() + max(0.0, timeout_s)
    backoff_event = threading.Event()

    while True:
        handle = _kernel32.CreateFileW(
            pipe_path,
            _GENERIC_READ | _GENERIC_WRITE,
            0,
            None,
            _OPEN_EXISTING,
            _FILE_FLAG_OVERLAPPED,
            None,
        )
        if handle != _INVALID_HANDLE_VALUE:
            break

        err = ctypes.get_last_error()
        remaining_s = deadline - time.monotonic()
        if remaining_s <= 0.0:
            raise ctypes.WinError(err)

        if err == _ERROR_PIPE_BUSY:
            wait_ms = min(200, max(1, int(remaining_s * 1000)))
            _kernel32.WaitNamedPipeW(pipe_path, wait_ms)
            continue
        if err == _ERROR_FILE_NOT_FOUND:
            backoff_event.wait(min(0.05, remaining_s))
            continue
        raise ctypes.WinError(err)

    read_event = _kernel32.CreateEventW(None, True, False, None)
    write_event = _kernel32.CreateEventW(None, True, False, None)
    if not read_event or not write_event:
        err = ctypes.get_last_error()
        if read_event:
            _kernel32.CloseHandle(read_event)
        if write_event:
            _kernel32.CloseHandle(write_event)
        _kernel32.CloseHandle(handle)
        raise ctypes.WinError(err)

    return _OverlappedPipe(handle=handle, read_event=read_event, write_event=write_event)


def _overlapped_read_exact(pipe: _OverlappedPipe, size: int) -> bytes:
    out = bytearray(size)
    offset = 0
    while offset < size:
        _kernel32.ResetEvent(pipe.read_event)
        ov = _OVERLAPPED()
        ov.hEvent = pipe.read_event

        chunk_len = size - offset
        buf = (ctypes.c_char * chunk_len).from_buffer(out, offset)
        bytes_read = wintypes.DWORD(0)

        ok = _kernel32.ReadFile(
            pipe.handle,
            buf,
            chunk_len,
            ctypes.byref(bytes_read),
            ctypes.byref(ov),
        )
        if not ok:
            err = ctypes.get_last_error()
            if err == _ERROR_IO_PENDING:
                if not _kernel32.GetOverlappedResult(
                    pipe.handle, ctypes.byref(ov), ctypes.byref(bytes_read), True
                ):
                    res_err = ctypes.get_last_error()
                    if res_err in _PIPE_EOF_ERRORS:
                        raise EOFError("Named pipe closed")
                    raise ctypes.WinError(res_err)
            elif err in _PIPE_EOF_ERRORS:
                raise EOFError("Named pipe closed")
            else:
                raise ctypes.WinError(err)

        if bytes_read.value == 0:
            raise EOFError("Named pipe EOF")
        offset += bytes_read.value
    return bytes(out)


def _overlapped_write_all(pipe: _OverlappedPipe, data: bytes) -> None:
    total = len(data)
    offset = 0
    while offset < total:
        _kernel32.ResetEvent(pipe.write_event)
        ov = _OVERLAPPED()
        ov.hEvent = pipe.write_event

        chunk = data[offset:]
        c_buf = ctypes.create_string_buffer(chunk, len(chunk))
        bytes_written = wintypes.DWORD(0)

        ok = _kernel32.WriteFile(
            pipe.handle,
            c_buf,
            len(chunk),
            ctypes.byref(bytes_written),
            ctypes.byref(ov),
        )
        if not ok:
            err = ctypes.get_last_error()
            if err == _ERROR_IO_PENDING:
                if not _kernel32.GetOverlappedResult(
                    pipe.handle, ctypes.byref(ov), ctypes.byref(bytes_written), True
                ):
                    res_err = ctypes.get_last_error()
                    if res_err in _PIPE_EOF_ERRORS:
                        raise EOFError("Named pipe closed")
                    raise ctypes.WinError(res_err)
            elif err in _PIPE_EOF_ERRORS:
                raise EOFError("Named pipe closed")
            else:
                raise ctypes.WinError(err)

        if bytes_written.value == 0:
            raise EOFError("Named pipe write returned 0 bytes")
        offset += bytes_written.value


class DualPipeClient:
    """Asyncio dual Named Pipe client using FILE_FLAG_OVERLAPPED Win32 handles."""

    def __init__(
        self,
        ctrl_pipe_path: str = CTRL_PIPE_NAME,
        audio_pipe_path: str = AUDIO_PIPE_NAME,
        queue_maxsize: int = 64,
    ) -> None:
        self._ctrl_pipe_path = ctrl_pipe_path
        self._audio_pipe_path = audio_pipe_path
        self._ctrl_pipe: _OverlappedPipe | None = None
        self._audio_pipe: _OverlappedPipe | None = None

        self._ctrl_read_exec = ThreadPoolExecutor(max_workers=1, thread_name_prefix="ctrl_rd")
        self._ctrl_write_exec = ThreadPoolExecutor(max_workers=1, thread_name_prefix="ctrl_wr")
        self._audio_read_exec = ThreadPoolExecutor(max_workers=1, thread_name_prefix="aud_rd")
        self._audio_write_exec = ThreadPoolExecutor(max_workers=1, thread_name_prefix="aud_wr")

        self._ctrl_write_lock = asyncio.Lock()
        self._audio_write_lock = asyncio.Lock()
        self.ctrl_inbox: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=queue_maxsize)
        self.audio_inbox: asyncio.Queue[tuple[AudioFrameHeader, bytes]] = asyncio.Queue(
            maxsize=queue_maxsize
        )

    async def connect(self, timeout_s: float = 5.0) -> None:
        """Connect control and audio pipes, cleaning up control handles on failure."""
        loop = asyncio.get_running_loop()
        ctrl_pipe = await loop.run_in_executor(
            self._ctrl_read_exec, _open_overlapped_pipe, self._ctrl_pipe_path, timeout_s
        )
        self._ctrl_pipe = ctrl_pipe
        try:
            self._audio_pipe = await loop.run_in_executor(
                self._audio_read_exec, _open_overlapped_pipe, self._audio_pipe_path, timeout_s
            )
        except BaseException:
            self._ctrl_pipe = None
            _close_overlapped_pipe_handles(ctrl_pipe)
            raise

    async def close(self) -> None:
        """Cancel pending I/O, drain worker pools, then close pipe and event handles."""
        pipes = [pipe for pipe in (self._ctrl_pipe, self._audio_pipe) if pipe is not None]
        self._ctrl_pipe = None
        self._audio_pipe = None

        for pipe in pipes:
            _kernel32.CancelIoEx(pipe.handle, None)

        for pool in (
            self._ctrl_read_exec,
            self._ctrl_write_exec,
            self._audio_read_exec,
            self._audio_write_exec,
        ):
            pool.shutdown(wait=True, cancel_futures=True)

        for pipe in pipes:
            _close_overlapped_pipe_handles(pipe)

    async def send_ctrl(self, payload: dict[str, Any]) -> None:
        if self._ctrl_pipe is None:
            raise RuntimeError("Control pipe not connected")
        packet = encode_ctrl_message(payload)
        loop = asyncio.get_running_loop()
        async with self._ctrl_write_lock:
            await loop.run_in_executor(
                self._ctrl_write_exec, _overlapped_write_all, self._ctrl_pipe, packet
            )

    async def send_audio(
        self,
        epoch_id: int,
        pcm_bytes: bytes,
        sample_rate: int = 16000,
        channels: int = 1,
    ) -> None:
        if self._audio_pipe is None:
            raise RuntimeError("Audio pipe not connected")
        if not pcm_bytes:
            return
        frame_align = max(2, 2 * max(1, channels))
        max_chunk = MAX_AUDIO_PAYLOAD_BYTES - (MAX_AUDIO_PAYLOAD_BYTES % frame_align)
        loop = asyncio.get_running_loop()
        async with self._audio_write_lock:
            for offset in range(0, len(pcm_bytes), max_chunk):
                packet = encode_audio_frame(
                    epoch_id=epoch_id,
                    pcm_bytes=pcm_bytes[offset : offset + max_chunk],
                    sample_rate=sample_rate,
                    channels=channels,
                )
                await loop.run_in_executor(
                    self._audio_write_exec, _overlapped_write_all, self._audio_pipe, packet
                )

    async def run_ctrl_reader(self) -> None:
        if self._ctrl_pipe is None:
            raise RuntimeError("Control pipe not connected")
        loop = asyncio.get_running_loop()
        while True:
            hdr_bytes = await loop.run_in_executor(
                self._ctrl_read_exec,
                _overlapped_read_exact,
                self._ctrl_pipe,
                CTRL_LENGTH_STRUCT.size,
            )
            (length,) = CTRL_LENGTH_STRUCT.unpack(hdr_bytes)
            if length == 0 or length > MAX_CTRL_PAYLOAD_BYTES:
                raise ValueError(f"Invalid control payload length: {length}")
            payload_bytes = await loop.run_in_executor(
                self._ctrl_read_exec, _overlapped_read_exact, self._ctrl_pipe, length
            )
            await self.ctrl_inbox.put(decode_ctrl_payload(payload_bytes))

    async def run_audio_reader(self) -> None:
        if self._audio_pipe is None:
            raise RuntimeError("Audio pipe not connected")
        loop = asyncio.get_running_loop()
        while True:
            hdr_bytes = await loop.run_in_executor(
                self._audio_read_exec,
                _overlapped_read_exact,
                self._audio_pipe,
                AUDIO_HEADER_STRUCT.size,
            )
            header = AudioFrameHeader.unpack(hdr_bytes)
            if header.payload_bytes == 0 or header.payload_bytes > MAX_AUDIO_PAYLOAD_BYTES:
                raise ValueError(f"Invalid audio payload_bytes: {header.payload_bytes}")
            pcm_bytes = await loop.run_in_executor(
                self._audio_read_exec,
                _overlapped_read_exact,
                self._audio_pipe,
                header.payload_bytes,
            )
            await self.audio_inbox.put((header, pcm_bytes))
