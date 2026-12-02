from __future__ import annotations

import asyncio
import ctypes
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

BRAIN_ROOT = Path(__file__).resolve().parents[1]
if str(BRAIN_ROOT) not in sys.path:
    sys.path.insert(0, str(BRAIN_ROOT))

from jarvis_brain.ipc import pipe_client
from jarvis_brain.ipc.pipe_client import (
    DualPipeClient,
    _OverlappedPipe,
    _open_overlapped_pipe,
    _overlapped_write_all,
)


class _FakeLoop:
    """Minimal synchronous loop stub to drive coroutines without ProactorEventLoop."""

    async def run_in_executor(self, executor: Any, func: Any, *args: Any) -> Any:
        return func(*args)


def _drive(coro: Any) -> Any:
    try:
        coro.send(None)
    except StopIteration as exc:
        return exc.value
    raise AssertionError("Coroutine suspended unexpectedly")


def test_connect_cleans_up_ctrl_pipe_when_audio_open_fails(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    calls = 0
    closed_handles: list[int] = []

    def fake_open(pipe_path: str, timeout_s: float = 5.0) -> _OverlappedPipe:
        nonlocal calls
        calls += 1
        if calls == 1:
            return _OverlappedPipe(handle=10, read_event=11, write_event=12)
        raise FileNotFoundError(pipe_path)

    fake_k32 = SimpleNamespace(
        CloseHandle=lambda handle: closed_handles.append(handle) or 1,
        CancelIoEx=lambda handle, ov: 1,
    )

    monkeypatch.setattr(pipe_client, "_open_overlapped_pipe", fake_open)
    monkeypatch.setattr(pipe_client, "_kernel32", fake_k32)
    monkeypatch.setattr(asyncio, "get_running_loop", lambda: _FakeLoop())

    client = DualPipeClient()
    try:
        with pytest.raises(FileNotFoundError):
            _drive(client.connect())
        assert client._ctrl_pipe is None
        assert set(closed_handles) == {10, 11, 12}
    finally:
        for pool in (
            client._ctrl_read_exec,
            client._ctrl_write_exec,
            client._audio_read_exec,
            client._audio_write_exec,
        ):
            pool.shutdown(wait=True, cancel_futures=True)


def test_overlapped_write_all_maps_broken_pipe_to_eof(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def fake_write_file(*_args: Any) -> int:
        ctypes.set_last_error(109)  # ERROR_BROKEN_PIPE
        return 0

    def fake_get_overlapped_result(*_args: Any) -> int:
        ctypes.set_last_error(109)
        return 0

    fake_k32 = SimpleNamespace(
        ResetEvent=lambda _ev: 1,
        WriteFile=fake_write_file,
        GetOverlappedResult=fake_get_overlapped_result,
    )
    monkeypatch.setattr(pipe_client, "_kernel32", fake_k32)

    pipe = _OverlappedPipe(handle=10, read_event=11, write_event=12)
    with pytest.raises(EOFError):
        _overlapped_write_all(pipe, b"hello")


def test_overlapped_write_all_pending_broken_pipe_maps_to_eof(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def fake_write_file(*_args: Any) -> int:
        ctypes.set_last_error(997)  # ERROR_IO_PENDING
        return 0

    def fake_get_overlapped_result(*_args: Any) -> int:
        ctypes.set_last_error(109)  # ERROR_BROKEN_PIPE
        return 0

    fake_k32 = SimpleNamespace(
        ResetEvent=lambda _ev: 1,
        WriteFile=fake_write_file,
        GetOverlappedResult=fake_get_overlapped_result,
    )
    monkeypatch.setattr(pipe_client, "_kernel32", fake_k32)

    pipe = _OverlappedPipe(handle=10, read_event=11, write_event=12)
    with pytest.raises(EOFError):
        _overlapped_write_all(pipe, b"hello")


@pytest.mark.parametrize("err_code", [232, 233])
def test_overlapped_write_all_maps_no_data_and_not_connected_to_eof(
    monkeypatch: pytest.MonkeyPatch,
    err_code: int,
) -> None:
    def fake_write_file(*_args: Any) -> int:
        ctypes.set_last_error(err_code)
        return 0

    fake_k32 = SimpleNamespace(
        ResetEvent=lambda _ev: 1,
        WriteFile=fake_write_file,
        GetOverlappedResult=lambda *_args: 0,
    )
    monkeypatch.setattr(pipe_client, "_kernel32", fake_k32)

    pipe = _OverlappedPipe(handle=10, read_event=11, write_event=12)
    with pytest.raises(EOFError):
        _overlapped_write_all(pipe, b"hello")


def test_open_overlapped_pipe_retries_busy_and_not_found(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    attempts = 0
    waited_pipe_ms: list[int] = []
    backoff_waits: list[float] = []
    event_handles = iter([101, 102])

    def fake_create_file(*_args: Any) -> int:
        nonlocal attempts
        attempts += 1
        if attempts == 1:
            ctypes.set_last_error(231)  # ERROR_PIPE_BUSY
            return pipe_client._INVALID_HANDLE_VALUE
        if attempts == 2:
            ctypes.set_last_error(2)  # ERROR_FILE_NOT_FOUND
            return pipe_client._INVALID_HANDLE_VALUE
        return 77

    def fake_wait_named_pipe(_path: str, timeout_ms: int) -> int:
        waited_pipe_ms.append(timeout_ms)
        return 1

    class _FakeEvent:
        def wait(self, timeout: float | None = None) -> bool:
            backoff_waits.append(timeout if timeout is not None else -1.0)
            return False

    fake_k32 = SimpleNamespace(
        CreateFileW=fake_create_file,
        WaitNamedPipeW=fake_wait_named_pipe,
        CreateEventW=lambda *_args: next(event_handles),
        CloseHandle=lambda _h: 1,
    )
    monkeypatch.setattr(pipe_client, "_kernel32", fake_k32)
    monkeypatch.setattr(pipe_client.threading, "Event", _FakeEvent)

    pipe = _open_overlapped_pipe(r"\\.\pipe\test", timeout_s=2.0)
    assert pipe == _OverlappedPipe(handle=77, read_event=101, write_event=102)
    assert len(waited_pipe_ms) == 1
    assert 1 <= waited_pipe_ms[0] <= 200
    assert len(backoff_waits) == 1
    assert 0.0 < backoff_waits[0] <= 0.05


def test_close_cancels_io_waits_for_pools_then_closes_handles(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    events: list[tuple[str, Any]] = []

    fake_k32 = SimpleNamespace(
        CancelIoEx=lambda handle, _ov: events.append(("cancel", handle)) or 1,
        CloseHandle=lambda handle: events.append(("close", handle)) or 1,
    )
    monkeypatch.setattr(pipe_client, "_kernel32", fake_k32)

    client = DualPipeClient()
    client._ctrl_pipe = _OverlappedPipe(handle=10, read_event=11, write_event=12)
    client._audio_pipe = _OverlappedPipe(handle=20, read_event=21, write_event=22)

    for name, pool in (
        ("ctrl_rd", client._ctrl_read_exec),
        ("ctrl_wr", client._ctrl_write_exec),
        ("aud_rd", client._audio_read_exec),
        ("aud_wr", client._audio_write_exec),
    ):
        orig_shutdown = pool.shutdown

        def wrapped_shutdown(
            wait: bool = True,
            *,
            cancel_futures: bool = False,
            _orig: Any = orig_shutdown,
            _name: str = name,
        ) -> None:
            events.append(("shutdown", (_name, wait, cancel_futures)))
            _orig(wait=wait, cancel_futures=cancel_futures)

        monkeypatch.setattr(pool, "shutdown", wrapped_shutdown)

    _drive(client.close())

    assert client._ctrl_pipe is None
    assert client._audio_pipe is None

    cancel_indices = [i for i, ev in enumerate(events) if ev[0] == "cancel"]
    shutdown_indices = [i for i, ev in enumerate(events) if ev[0] == "shutdown"]
    close_indices = [i for i, ev in enumerate(events) if ev[0] == "close"]

    assert len(cancel_indices) == 2
    assert len(shutdown_indices) == 4
    assert len(close_indices) == 6
    assert max(cancel_indices) < min(shutdown_indices)
    assert max(shutdown_indices) < min(close_indices)
    for idx in shutdown_indices:
        _, (_, wait, cancel_futures) = events[idx]
        assert wait is True
        assert cancel_futures is True
