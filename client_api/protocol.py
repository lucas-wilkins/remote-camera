"""Wire protocol version 1: constants, byte layouts, encoding and decoding.

Everything here follows docs/protocol.md. All values are little-endian and every
struct is packed, which is what a ``struct`` format starting with ``<`` gives.

Decoding is strict: both ends agreed on exactly version 1 in the handshake, so a magic
number, enum value or length that version 1 doesn't allow raises ``ProtocolError``.
"""

import math
import struct
from dataclasses import dataclass
from enum import IntEnum
from typing import TypeVar

from .errors import ProtocolError

# --- Magic numbers and version (protocol.md §2) ---------------------------------

HELLO_MAGIC = 0x4D414352  # b"RCAM"
IMAGE_MAGIC = 0x474D4952  # b"RIMG"
ACK_MAGIC = 0x4B434152    # b"RACK"
GOODBYE_MAGIC = 0x45594252  # b"RBYE"
PREVIEW_MAGIC = 0x57565052  # b"RPVW"

JPEG_FOURCC = 0x4745504A    # b"JPEG", PreviewHeader.pixel_format

PROTOCOL_VERSION = 1


class Role(IntEnum):
    CONTROL = 0
    MESSAGE = 1
    DATA = 2
    PREVIEW = 3


class ControlType(IntEnum):
    STATUS = 0
    CAPTURE = 1
    SET_EXPOSURE = 2
    SET_GAIN = 3
    PREVIEW_START = 4
    PREVIEW_STOP = 5


class MessageStatus(IntEnum):
    OK = 0
    ERROR = 1
    INFO = 2


class MessageEvent(IntEnum):
    NONE = 0
    FRAME_CAPTURED = 1
    FRAME_DELIVERED = 2
    FRAME_FAILED = 3
    CAMERA_AVAILABLE = 4
    CAMERA_UNAVAILABLE = 5
    PREVIEW_STARTED = 6
    PREVIEW_STOPPED = 7


class FrameStatus(IntEnum):
    OK = 0
    CANCELLED = 1
    CAMERA_ERROR = 2


class GoodbyeReason(IntEnum):
    REPLACED = 1    # a newer client, with a different client_id, completed its handshake


# --- Limits (protocol.md §2) ------------------------------------------------------

MAX_CONTROL_PAYLOAD = 4096
MAX_MESSAGE_TEXT = 4096
MAX_MESSAGE_CLIENTS = 8
MAX_QUEUED_MESSAGES = 1000
HANDSHAKE_TIMEOUT = 5.0
MAX_FRAME_BYTES = 256 * 1024 * 1024
MAX_PREVIEW_CLIENTS = 4
MAX_PREVIEW_BYTES = 4 * 1024 * 1024

MAX_UINT32 = 2**32 - 1
MAX_UINT64 = 2**64 - 1
MAX_EXPOSURE_US = 2**31 - 1

# --- Struct layouts -------------------------------------------------------------

HELLO = struct.Struct("<IHBQ")                    # 15 bytes
CONTROL_HEADER = struct.Struct("<BII")            # 9 bytes
MESSAGE_HEADER = struct.Struct("<QIQQBBI")        # 34 bytes
IMAGE_HEADER = struct.Struct("<IQQBHQIqqfIIIIQ")  # 79 bytes
DATA_ACK = struct.Struct("<I")                    # 4 bytes
GOODBYE = struct.Struct("<IBQ")                   # 13 bytes
PREVIEW_HEADER = struct.Struct("<IQQqfIIII")      # 48 bytes
MAGIC = struct.Struct("<I")                       # the first 4 bytes of every struct

ACK_BYTES: bytes = DATA_ACK.pack(ACK_MAGIC)

E = TypeVar("E", bound=IntEnum)


def decode_enum(enum_type: type[E], value: int, field: str) -> E:
    """Convert a wire value to ``enum_type``; a value version 1 doesn't define is a ProtocolError."""

    try:
        return enum_type(value)
    except ValueError:
        raise ProtocolError(f"invalid {field} value {value}") from None


# --- Hello (protocol.md §3) -------------------------------------------------------

@dataclass(frozen=True)
class Hello:
    version: int     # kept as a plain int: a mismatch is reported with the number the peer sent
    role: Role
    client_id: int

    def pack(self) -> bytes:
        return HELLO.pack(HELLO_MAGIC, self.version, self.role, self.client_id)

    @classmethod
    def unpack(cls, data: bytes) -> "Hello":
        magic, version, role, client_id = HELLO.unpack(data)

        if magic != HELLO_MAGIC:
            raise ProtocolError(f"bad Hello magic 0x{magic:08X}")

        return cls(version, decode_enum(Role, role, "Hello role"), client_id)


def encode_hello(role: Role, client_id: int, version: int = PROTOCOL_VERSION) -> bytes:
    return Hello(version, role, client_id).pack()


def check_server_hello(data: bytes, role: Role) -> Hello:
    """Decode the server's Hello and check it matches what this client expects."""

    hello = Hello.unpack(data)

    if hello.version != PROTOCOL_VERSION:
        raise ProtocolError(
            f"server speaks protocol version {hello.version}, this client speaks {PROTOCOL_VERSION}"
        )

    if hello.role != role:
        raise ProtocolError(f"server answered as the {hello.role.name} port, expected {role.name} (wrong port?)")

    return hello


# --- Control frames (protocol.md §4) -----------------------------------------------

@dataclass(frozen=True)
class Goodbye:
    """Sent by the server on the control or data socket just before it closes it (protocol.md §3.5)."""

    reason: GoodbyeReason
    by_client_id: int     # the client that replaced this one

    def pack(self) -> bytes:
        return GOODBYE.pack(GOODBYE_MAGIC, self.reason, self.by_client_id)

    @classmethod
    def unpack(cls, data: bytes) -> "Goodbye":
        magic, reason, by_client_id = GOODBYE.unpack(data)

        if magic != GOODBYE_MAGIC:
            raise ProtocolError(f"bad Goodbye magic 0x{magic:08X}")

        return cls(decode_enum(GoodbyeReason, reason, "Goodbye reason"), by_client_id)


@dataclass(frozen=True)
class ControlHeader:
    type: int          # a plain int: the server must cope with types it doesn't know (§4.3)
    request_id: int
    length: int

    def pack(self) -> bytes:
        return CONTROL_HEADER.pack(self.type, self.request_id, self.length)

    @classmethod
    def unpack(cls, data: bytes) -> "ControlHeader":
        return cls(*CONTROL_HEADER.unpack(data))


def encode_control(command: ControlType, request_id: int, payload: bytes = b"") -> bytes:

    if not 1 <= request_id <= MAX_UINT32:
        raise ValueError(f"request_id must be 1..{MAX_UINT32}, got {request_id}")

    if len(payload) > MAX_CONTROL_PAYLOAD:
        raise ValueError(f"control payload of {len(payload)} bytes is over {MAX_CONTROL_PAYLOAD}")

    return ControlHeader(command, request_id, len(payload)).pack() + payload


def _is_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def capture_payload(image_id: int) -> bytes:

    if not _is_int(image_id) or not 0 <= image_id <= MAX_UINT64:
        raise ValueError(f"image_id must be an int in 0..2**64-1, got {image_id!r}")

    return struct.pack("<Q", image_id)


def exposure_payload(exposure_us: int) -> bytes:

    if not _is_int(exposure_us) or not 1 <= exposure_us <= MAX_EXPOSURE_US:
        raise ValueError(f"exposure must be an int in 1..{MAX_EXPOSURE_US} microseconds, got {exposure_us!r}")

    return struct.pack("<q", exposure_us)


def gain_payload(gain: float) -> bytes:

    if isinstance(gain, bool) or not isinstance(gain, (int, float)):
        raise ValueError(f"gain must be a number, got {gain!r}")

    value = float(gain)
    if not math.isfinite(value) or value <= 0:
        raise ValueError(f"gain must be finite and > 0, got {gain!r}")

    return struct.pack("<f", value)


def encode_status(request_id: int) -> bytes:
    return encode_control(ControlType.STATUS, request_id)


def encode_capture(request_id: int, image_id: int) -> bytes:
    return encode_control(ControlType.CAPTURE, request_id, capture_payload(image_id))


def encode_set_exposure(request_id: int, exposure_us: int) -> bytes:
    return encode_control(ControlType.SET_EXPOSURE, request_id, exposure_payload(exposure_us))


def encode_set_gain(request_id: int, gain: float) -> bytes:
    return encode_control(ControlType.SET_GAIN, request_id, gain_payload(gain))


def encode_preview_start(request_id: int) -> bytes:
    return encode_control(ControlType.PREVIEW_START, request_id)


def encode_preview_stop(request_id: int) -> bytes:
    return encode_control(ControlType.PREVIEW_STOP, request_id)


# --- Message frames (protocol.md §5) ---------------------------------------------

@dataclass(frozen=True)
class MessageHeader:
    client_id: int
    request_id: int
    image_id: int
    frame_seq: int
    status: MessageStatus
    event: MessageEvent
    length: int

    def pack(self) -> bytes:
        return MESSAGE_HEADER.pack(self.client_id, self.request_id, self.image_id, self.frame_seq,
                                   self.status, self.event, self.length)

    @classmethod
    def unpack(cls, data: bytes) -> "MessageHeader":
        client_id, request_id, image_id, frame_seq, status, event, length = MESSAGE_HEADER.unpack(data)

        if length > MAX_MESSAGE_TEXT:
            raise ProtocolError(f"message text of {length} bytes is over {MAX_MESSAGE_TEXT}")

        return cls(client_id, request_id, image_id, frame_seq,
                   decode_enum(MessageStatus, status, "message status"),
                   decode_enum(MessageEvent, event, "message event"), length)


def truncate_utf8(text: str, limit: int = MAX_MESSAGE_TEXT) -> bytes:
    """Encode as UTF-8, cut to ``limit`` bytes without splitting a character."""

    data = text.encode("utf-8")
    if len(data) <= limit:
        return data

    return data[:limit].decode("utf-8", errors="ignore").encode("utf-8")


def encode_message(text: str, status: MessageStatus, event: MessageEvent = MessageEvent.NONE, *,
                   client_id: int = 0, request_id: int = 0, image_id: int = 0, frame_seq: int = 0) -> bytes:
    body = truncate_utf8(text)
    header = MessageHeader(client_id, request_id, image_id, frame_seq, status, event, len(body))

    return header.pack() + body


# --- Data frames (protocol.md §6) --------------------------------------------------

@dataclass(frozen=True)
class ImageHeader:
    image_id: int
    frame_seq: int
    status: FrameStatus
    attempt: int
    timestamp: int         # ns since the Unix epoch, 0 if unknown
    bytesused: int
    frame_duration: int    # µs
    exposure: int          # µs
    analogue_gain: float
    width: int
    height: int
    stride: int
    pixel_format: int      # DRM fourcc
    format_modifier: int   # DRM modifier

    def pack(self) -> bytes:
        return IMAGE_HEADER.pack(
            IMAGE_MAGIC, self.image_id, self.frame_seq, self.status, self.attempt, self.timestamp,
            self.bytesused, self.frame_duration, self.exposure, self.analogue_gain, self.width,
            self.height, self.stride, self.pixel_format, self.format_modifier,
        )

    @classmethod
    def unpack(cls, data: bytes) -> "ImageHeader":
        (magic, image_id, frame_seq, status, attempt, timestamp, bytesused, frame_duration, exposure,
         analogue_gain, width, height, stride, pixel_format, format_modifier) = IMAGE_HEADER.unpack(data)

        if magic != IMAGE_MAGIC:
            raise ProtocolError(f"bad image header magic 0x{magic:08X}: data stream out of sync")

        if bytesused > MAX_FRAME_BYTES:
            raise ProtocolError(f"frame of {bytesused} bytes is over {MAX_FRAME_BYTES}")

        return cls(image_id, frame_seq, decode_enum(FrameStatus, status, "frame status"), attempt, timestamp,
                   bytesused, frame_duration, exposure, analogue_gain, width, height, stride, pixel_format,
                   format_modifier)


# --- Preview frames (protocol.md §7) ------------------------------------------------

@dataclass(frozen=True)
class PreviewHeader:
    preview_seq: int
    timestamp: int         # ns since the Unix epoch, 0 if unknown
    exposure: int          # µs, 0 if unknown
    analogue_gain: float   # 0 if unknown
    width: int
    height: int
    pixel_format: int      # fourcc, JPEG_FOURCC
    length: int            # JPEG bytes that follow

    def pack(self) -> bytes:
        return PREVIEW_HEADER.pack(PREVIEW_MAGIC, self.preview_seq, self.timestamp, self.exposure,
                                   self.analogue_gain, self.width, self.height, self.pixel_format, self.length)

    @classmethod
    def unpack(cls, data: bytes) -> "PreviewHeader":
        (magic, preview_seq, timestamp, exposure, analogue_gain, width, height, pixel_format,
         length) = PREVIEW_HEADER.unpack(data)

        if magic != PREVIEW_MAGIC:
            raise ProtocolError(f"bad preview header magic 0x{magic:08X}: preview stream out of sync")

        if length > MAX_PREVIEW_BYTES:
            raise ProtocolError(f"preview frame of {length} bytes is over {MAX_PREVIEW_BYTES}")

        return cls(preview_seq, timestamp, exposure, analogue_gain, width, height, pixel_format, length)


# --- STATUS reply text (protocol.md §4.5) ------------------------------------------

def parse_status_text(text: str) -> dict[str, str]:
    """Turn a STATUS reply into a dict of strings. Lines that aren't ``key: value`` are skipped."""

    result: dict[str, str] = {}

    for line in text.splitlines():
        key, sep, value = line.partition(":")
        if sep:
            result[key.strip()] = value.strip()

    return result
