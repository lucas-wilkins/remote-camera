"""Encoding and decoding against the test vectors in docs/protocol.md §9."""

import dataclasses
from collections.abc import Callable

import pytest

from client_api.errors import ProtocolError
from client_api.protocol import (ACK_BYTES, CONTROL_HEADER, GOODBYE, HELLO, IMAGE_HEADER, JPEG_FOURCC,
                                 MAX_PREVIEW_BYTES, MESSAGE_HEADER, PREVIEW_HEADER, FrameStatus, Goodbye,
                                 GoodbyeReason, Hello, ImageHeader, MessageEvent, MessageHeader, MessageStatus,
                                 PreviewHeader, Role, check_server_hello, encode_capture, encode_hello,
                                 encode_message, encode_preview_start, encode_preview_stop, encode_set_exposure,
                                 encode_set_gain, encode_status, parse_status_text, truncate_utf8)

CLIENT_ID = 0x0123456789ABCDEF
IMAGE_ID = 0x1122334455667788
FRAME_SEQ = 0xA1A2A3A4A5A6A7A8


def h(text: str) -> bytes:
    return bytes.fromhex(" ".join(text.split()))


HELLO_DATA = h("52 43 41 4d 01 00 02 ef cd ab 89 67 45 23 01")
HELLO_CONTROL = h("52 43 41 4d 01 00 00 ef cd ab 89 67 45 23 01")
STATUS = h("00 0a 00 00 00 00 00 00 00")
CAPTURE = h("01 07 00 00 00 08 00 00 00 88 77 66 55 44 33 22 11")
SET_EXPOSURE = h("02 08 00 00 00 08 00 00 00 10 27 00 00 00 00 00 00")
SET_GAIN = h("03 09 00 00 00 04 00 00 00 00 00 00 40")
REPLY = h("""
ef cd ab 89 67 45 23 01 07 00 00 00 88 77 66 55
44 33 22 11 a8 a7 a6 a5 a4 a3 a2 a1 00 00 11 00
00 00 43 61 70 74 75 72 65 20 72 65 71 75 65 73
74 65 64""")
EVENT = h("""
00 00 00 00 00 00 00 00 00 00 00 00 88 77 66 55
44 33 22 11 a8 a7 a6 a5 a4 a3 a2 a1 02 02 00 00
00 00""")
IMAGE = h("""
52 49 4d 47 88 77 66 55 44 33 22 11 a8 a7 a6 a5
a4 a3 a2 a1 00 01 00 15 8d 3a 93 75 e4 12 18 00
84 1b 01 35 82 00 00 00 00 00 00 10 27 00 00 00
00 00 00 00 00 00 40 d8 0f 00 00 e0 0b 00 00 e0
17 00 00 52 47 31 32 01 00 00 00 00 00 00 0b""")
ACK = h("52 41 43 4b")
HELLO_PREVIEW = h("52 43 41 4d 01 00 03 ef cd ab 89 67 45 23 01")
PREVIEW_START = h("04 0b 00 00 00 00 00 00 00")
PREVIEW_STOP = h("05 0c 00 00 00 00 00 00 00")
PREVIEW_STARTED = h("""
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 02 06 0f 00
00 00 50 72 65 76 69 65 77 20 73 74 61 72 74 65
64""")
PREVIEW = h("""
52 50 56 57 a8 a7 a6 a5 a4 a3 a2 a1 15 8d 3a 93
75 e4 12 18 a8 61 00 00 00 00 00 00 00 00 00 41
80 02 00 00 e0 01 00 00 4a 50 45 47 00 28 00 00""")

IMAGE_VALUES = ImageHeader(image_id=IMAGE_ID, frame_seq=FRAME_SEQ, status=FrameStatus.OK, attempt=1,
                           timestamp=1734700000123456789, bytesused=18580480, frame_duration=33333,
                           exposure=10000, analogue_gain=2.0, width=4056, height=3040, stride=6112,
                           pixel_format=0x32314752, format_modifier=0x0B00000000000001)

PREVIEW_VALUES = PreviewHeader(preview_seq=FRAME_SEQ, timestamp=1734700000123456789, exposure=25000,
                               analogue_gain=8.0, width=640, height=480, pixel_format=JPEG_FOURCC, length=10240)


def test_struct_sizes() -> None:
    assert HELLO.size == 15
    assert CONTROL_HEADER.size == 9
    assert MESSAGE_HEADER.size == 34
    assert IMAGE_HEADER.size == 79
    assert len(ACK_BYTES) == 4
    assert GOODBYE.size == 13
    assert PREVIEW_HEADER.size == 48


# Test vectors, both ways.

def test_hello_encode() -> None:
    assert encode_hello(Role.DATA, CLIENT_ID) == HELLO_DATA
    assert encode_hello(Role.CONTROL, CLIENT_ID) == HELLO_CONTROL
    assert encode_hello(Role.PREVIEW, CLIENT_ID) == HELLO_PREVIEW


def test_hello_decode() -> None:
    assert Hello.unpack(HELLO_DATA) == Hello(1, Role.DATA, CLIENT_ID)
    assert check_server_hello(HELLO_CONTROL, Role.CONTROL).client_id == CLIENT_ID


def test_commands_encode() -> None:
    assert encode_status(10) == STATUS
    assert encode_capture(7, IMAGE_ID) == CAPTURE
    assert encode_set_exposure(8, 10000) == SET_EXPOSURE
    assert encode_set_gain(9, 2.0) == SET_GAIN
    assert encode_preview_start(11) == PREVIEW_START
    assert encode_preview_stop(12) == PREVIEW_STOP


def test_commands_decode() -> None:
    assert CONTROL_HEADER.unpack(CAPTURE[:9]) == (1, 7, 8)
    assert int.from_bytes(CAPTURE[9:], "little") == IMAGE_ID

    assert CONTROL_HEADER.unpack(STATUS) == (0, 10, 0)


def test_message_encode() -> None:
    assert encode_message("Capture requested", MessageStatus.OK, client_id=CLIENT_ID, request_id=7,
                          image_id=IMAGE_ID, frame_seq=FRAME_SEQ) == REPLY

    assert encode_message("", MessageStatus.INFO, MessageEvent.FRAME_DELIVERED, image_id=IMAGE_ID,
                          frame_seq=FRAME_SEQ) == EVENT


def test_preview_started_message() -> None:
    assert encode_message("Preview started", MessageStatus.INFO, MessageEvent.PREVIEW_STARTED) == PREVIEW_STARTED

    header = MessageHeader.unpack(PREVIEW_STARTED[:34])
    assert (header.status, header.event, header.length) == (MessageStatus.INFO, MessageEvent.PREVIEW_STARTED, 15)


def test_message_decode() -> None:
    header = MessageHeader.unpack(REPLY[:34])
    assert header == MessageHeader(CLIENT_ID, 7, IMAGE_ID, FRAME_SEQ, MessageStatus.OK, MessageEvent.NONE, 17)
    assert REPLY[34:].decode() == "Capture requested"

    header = MessageHeader.unpack(EVENT)
    assert (header.status, header.event, header.length) == (MessageStatus.INFO, MessageEvent.FRAME_DELIVERED, 0)


def test_image_encode() -> None:
    assert IMAGE_VALUES.pack() == IMAGE


def test_image_decode() -> None:
    assert ImageHeader.unpack(IMAGE) == IMAGE_VALUES


def test_preview_encode() -> None:
    assert PREVIEW_VALUES.pack() == PREVIEW


def test_preview_decode() -> None:
    assert PreviewHeader.unpack(PREVIEW) == PREVIEW_VALUES


def test_ack() -> None:
    assert ACK_BYTES == ACK


def test_goodbye() -> None:
    wire = h("52 42 59 45 01 ef cd ab 89 67 45 23 01")

    assert Goodbye(GoodbyeReason.REPLACED, 0x0123456789ABCDEF).pack() == wire
    assert Goodbye.unpack(wire) == Goodbye(GoodbyeReason.REPLACED, 0x0123456789ABCDEF)

    with pytest.raises(ProtocolError):
        Goodbye.unpack(h("52 42 59 45 09 ef cd ab 89 67 45 23 01"))


# Checks on what is received.

def test_wrong_version_rejected() -> None:
    bad = bytearray(HELLO_DATA)
    bad[4] = 2

    with pytest.raises(ProtocolError):
        check_server_hello(bytes(bad), Role.DATA)


def test_wrong_role_rejected() -> None:
    with pytest.raises(ProtocolError):
        check_server_hello(HELLO_DATA, Role.CONTROL)


@pytest.mark.parametrize("unpack, good", [(Hello.unpack, HELLO_DATA), (ImageHeader.unpack, IMAGE),
                                          (PreviewHeader.unpack, PREVIEW)], ids=["hello", "image", "preview"])
def test_bad_magic_rejected(unpack: Callable[[bytes], object], good: bytes) -> None:
    with pytest.raises(ProtocolError):
        unpack(b"XXXX" + good[4:])


@pytest.mark.parametrize("unpack, good, offset", [
    (MessageHeader.unpack, EVENT, 28),      # message status
    (MessageHeader.unpack, EVENT, 29),      # message event
    (ImageHeader.unpack, IMAGE, 20),        # frame status
    (Hello.unpack, HELLO_DATA, 6),          # role
], ids=["message-status", "message-event", "frame-status", "role"])
def test_unknown_enum_values_rejected(unpack: Callable[[bytes], object], good: bytes, offset: int) -> None:
    """Version 1 defines every value, so anything else is a protocol error."""

    bad = bytearray(good)
    bad[offset] = 9

    with pytest.raises(ProtocolError):
        unpack(bytes(bad))


def test_message_text_limit() -> None:
    too_long = MessageHeader(0, 0, 0, 0, MessageStatus.OK, MessageEvent.NONE, 4097).pack()

    with pytest.raises(ProtocolError):
        MessageHeader.unpack(too_long)


def test_frame_size_limit() -> None:
    huge = dataclasses.replace(IMAGE_VALUES, bytesused=256 * 1024 * 1024 + 1).pack()

    with pytest.raises(ProtocolError):
        ImageHeader.unpack(huge)


def test_preview_size_limit() -> None:
    assert PreviewHeader.unpack(dataclasses.replace(PREVIEW_VALUES, length=MAX_PREVIEW_BYTES).pack()).length == \
        MAX_PREVIEW_BYTES

    with pytest.raises(ProtocolError):
        PreviewHeader.unpack(dataclasses.replace(PREVIEW_VALUES, length=MAX_PREVIEW_BYTES + 1).pack())


# Wrong types are passed on purpose below, to check they are rejected at run time.

@pytest.mark.parametrize("exposure", [0, -1, 2**31, 1.5, True])
def test_bad_exposure_rejected(exposure: object) -> None:
    with pytest.raises(ValueError):
        encode_set_exposure(1, exposure)  # type: ignore[arg-type]


@pytest.mark.parametrize("gain", [0, -1.0, float("nan"), float("inf"), "2"])
def test_bad_gain_rejected(gain: object) -> None:
    with pytest.raises(ValueError):
        encode_set_gain(1, gain)  # type: ignore[arg-type]


@pytest.mark.parametrize("image_id", [-1, 2**64, 1.0])
def test_bad_image_id_rejected(image_id: object) -> None:
    with pytest.raises(ValueError):
        encode_capture(1, image_id)  # type: ignore[arg-type]


def test_image_id_zero_allowed() -> None:
    encode_capture(1, 0)


def test_request_id_zero_reserved() -> None:
    with pytest.raises(ValueError):
        encode_status(0)


def test_truncate_utf8() -> None:
    truncated = truncate_utf8("é" * 3000)

    assert len(truncated) == 4096
    truncated.decode("utf-8")


def test_status_text() -> None:
    parsed = parse_status_text("camera: available\nexposure_us: 10000\nnonsense\nfuture_key: x")

    assert parsed["camera"] == "available"
    assert parsed["exposure_us"] == "10000"
    assert parsed["future_key"] == "x"
