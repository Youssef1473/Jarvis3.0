from __future__ import annotations

import json
import struct
from dataclasses import dataclass
from typing import Any, Final

CTRL_PIPE_NAME: Final[str] = r"\\.\pipe\jarvis_ctrl"
AUDIO_PIPE_NAME: Final[str] = r"\\.\pipe\jarvis_audio"

CTRL_LENGTH_STRUCT: Final[struct.Struct] = struct.Struct("<I")
AUDIO_HEADER_STRUCT: Final[struct.Struct] = struct.Struct("<QIHH")

MAX_CTRL_PAYLOAD_BYTES: Final[int] = 65536
MAX_AUDIO_PAYLOAD_BYTES: Final[int] = 32768

SYSTEM_SCOPED_TYPES: Final[frozenset[str]] = frozenset(
    {
        "gpu_guard",
        "worker_ready",
        "profile_updated",
        "audit_event",
        "find_files_request",
        "find_files_result",
        "vision_request",
        "vision_result",
    }
)

TURN_SCOPED_TYPES: Final[frozenset[str]] = frozenset(
    {
        "cancel",
        "speech_start",
        "speech_end",
        "text_query",
        "transcript",
        "tool_request",
        "tool_confirmation",
        "tool_result",
    }
)


def is_system_scoped(msg_type: str) -> bool:
    return msg_type in SYSTEM_SCOPED_TYPES


def is_turn_scoped(msg_type: str) -> bool:
    return msg_type in TURN_SCOPED_TYPES


@dataclass(frozen=True, slots=True)
class AudioFrameHeader:
    """Matches C++ jarvis::ipc::AudioFrameHeader (16 bytes packed LE)."""

    epoch_id: int
    sample_rate: int
    channels: int
    payload_bytes: int

    def pack(self) -> bytes:
        return AUDIO_HEADER_STRUCT.pack(
            self.epoch_id,
            self.sample_rate,
            self.channels,
            self.payload_bytes,
        )

    @classmethod
    def unpack(cls, data: bytes) -> AudioFrameHeader:
        if len(data) != AUDIO_HEADER_STRUCT.size:
            raise ValueError(
                f"Expected {AUDIO_HEADER_STRUCT.size} bytes for AudioFrameHeader, got {len(data)}"
            )
        epoch_id, sample_rate, channels, payload_bytes = AUDIO_HEADER_STRUCT.unpack(data)
        return cls(
            epoch_id=epoch_id,
            sample_rate=sample_rate,
            channels=channels,
            payload_bytes=payload_bytes,
        )


def encode_ctrl_message(payload: dict[str, Any]) -> bytes:
    """Encode a control dict as 4-byte LE uint32 length + UTF-8 JSON."""
    msg_type = str(payload.get("type", ""))
    if is_turn_scoped(msg_type) and "epoch_id" not in payload:
        raise ValueError(f"Turn-scoped control message '{msg_type}' must carry epoch_id")

    raw = json.dumps(payload, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    if len(raw) > MAX_CTRL_PAYLOAD_BYTES:
        raise ValueError(f"Control message exceeds {MAX_CTRL_PAYLOAD_BYTES} bytes")
    return CTRL_LENGTH_STRUCT.pack(len(raw)) + raw


def decode_ctrl_payload(raw: bytes) -> dict[str, Any]:
    """Decode UTF-8 JSON control payload."""
    obj = json.loads(raw.decode("utf-8"))
    if not isinstance(obj, dict):
        raise ValueError("Control payload must be a JSON object")
    return obj


def encode_audio_frame(
    epoch_id: int,
    pcm_bytes: bytes,
    sample_rate: int = 16000,
    channels: int = 1,
) -> bytes:
    """Pack 16-byte AudioFrameHeader + raw int16_t PCM bytes."""
    if len(pcm_bytes) > MAX_AUDIO_PAYLOAD_BYTES:
        raise ValueError(f"Audio frame exceeds {MAX_AUDIO_PAYLOAD_BYTES} bytes")
    header = AudioFrameHeader(
        epoch_id=epoch_id,
        sample_rate=sample_rate,
        channels=channels,
        payload_bytes=len(pcm_bytes),
    )
    return header.pack() + pcm_bytes
