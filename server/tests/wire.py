"""The v1 protocol (docs/protocol.md) on raw sockets, for the server's own checks: test_sim.py and pi_checks.py.

Standard library only, so it runs on the Pi and in WSL with nothing installed. It is deliberately not
the client package: these checks test the server, and need to send things a proper client never would.
"""

from __future__ import annotations

import enum
import select
import socket
import struct
import time
from collections.abc import Callable
from dataclasses import dataclass, field

HELLO_MAGIC = 0x4D414352     # "RCAM"
IMAGE_MAGIC = 0x474D4952     # "RIMG"
ACK_MAGIC = 0x4B434152       # "RACK"
PREVIEW_MAGIC = 0x57565052   # "RPVW"
JPEG_FOURCC = 0x4745504A     # "JPEG"
VERSION = 1

HELLO = struct.Struct("<IHBQ")
CONTROL_HEADER = struct.Struct("<BII")
MESSAGE_HEADER = struct.Struct("<QIQQBBI")
IMAGE_HEADER = struct.Struct("<IQQBHQIqqfIIIIQ")
PREVIEW_HEADER = struct.Struct("<IQQqfIIII")
ACK = struct.pack("<I", ACK_MAGIC)

MAX_CONTROL_PAYLOAD = 4096
MAX_MESSAGE_TEXT = 4096
MAX_PREVIEW_BYTES = 4 * 1024 * 1024

TIMEOUT = 10.0


class WireError(Exception):
    """The server broke the protocol, closed a connection, or didn't answer in time."""


class Role(enum.IntEnum):
    CONTROL = 0
    MESSAGE = 1
    DATA = 2
    PREVIEW = 3


class Command(enum.IntEnum):
    STATUS = 0
    CAPTURE = 1
    SET_EXPOSURE = 2
    SET_GAIN = 3
    PREVIEW_START = 4
    PREVIEW_STOP = 5


class Status(enum.IntEnum):
    OK = 0
    ERROR = 1
    INFO = 2


class Event(enum.IntEnum):
    NONE = 0
    FRAME_CAPTURED = 1
    FRAME_DELIVERED = 2
    FRAME_FAILED = 3
    CAMERA_AVAILABLE = 4
    CAMERA_UNAVAILABLE = 5
    PREVIEW_STARTED = 6
    PREVIEW_STOPPED = 7


class FrameStatus(enum.IntEnum):
    OK = 0
    CANCELLED = 1
    CAMERA_ERROR = 2


@dataclass(frozen=True)
class Hello:
    magic: int
    version: int
    role: int
    client_id: int


@dataclass(frozen=True)
class Message:
    client_id: int
    request_id: int
    image_id: int
    frame_seq: int
    status: Status
    event: Event
    text: str


MessagePredicate = Callable[[Message], bool]


@dataclass(frozen=True)
class ImageHeader:
    magic: int
    image_id: int
    frame_seq: int
    status: FrameStatus
    attempt: int
    timestamp: int
    bytesused: int
    frame_duration: int
    exposure: int
    analogue_gain: float
    width: int
    height: int
    stride: int
    pixel_format: int
    format_modifier: int


@dataclass(frozen=True)
class PreviewHeader:
    magic: int
    preview_seq: int
    timestamp: int
    exposure: int
    analogue_gain: float
    width: int
    height: int
    pixel_format: int
    length: int


# Encoding


def encode_hello(role: Role, client_id: int, version: int = VERSION, magic: int = HELLO_MAGIC) -> bytes:
    return HELLO.pack(magic, version, int(role), client_id)


def encode_command(command: int, request_id: int, payload: bytes = b"") -> bytes:
    return CONTROL_HEADER.pack(command, request_id, len(payload)) + payload


def capture_payload(image_id: int) -> bytes:
    return struct.pack("<Q", image_id)


def exposure_payload(microseconds: int) -> bytes:
    return struct.pack("<q", microseconds)


def gain_payload(gain: float) -> bytes:
    return struct.pack("<f", gain)


# Sockets


def recv_exact(sock: socket.socket, count: int) -> bytes:
    data = bytearray(count)
    view = memoryview(data)
    position = 0

    while position < count:
        received = sock.recv_into(view[position:])

        if received == 0:
            raise WireError("connection closed by the server")

        position += received

    return bytes(data)


def connect_raw(host: str, port: int, timeout: float = TIMEOUT) -> socket.socket:
    """A TCP connection, retried until the server is listening."""

    deadline = time.monotonic() + timeout

    while True:

        try:
            sock = socket.create_connection((host, port), timeout=timeout)
            sock.settimeout(timeout)

            return sock

        except OSError:
            if time.monotonic() > deadline:
                raise

            time.sleep(0.1)


def handshake(sock: socket.socket, role: Role, client_id: int) -> Hello:
    """Send a Hello and check the server's: it must answer as this role, version 1, echoing client_id."""

    sock.sendall(encode_hello(role, client_id))

    hello = Hello(*HELLO.unpack(recv_exact(sock, HELLO.size)))

    if hello.magic != HELLO_MAGIC or hello.version != VERSION or hello.role != role or hello.client_id != client_id:
        raise WireError(f"unexpected Hello from the server: {hello}")

    return hello


def connect(host: str, port: int, role: Role, client_id: int, timeout: float = TIMEOUT) -> socket.socket:
    sock = connect_raw(host, port, timeout)
    handshake(sock, role, client_id)

    return sock


def closed_by_server(sock: socket.socket, timeout: float = TIMEOUT) -> bool:
    """Whether the server closes this connection within the timeout. Anything it sends meanwhile is discarded."""

    deadline = time.monotonic() + timeout

    while time.monotonic() < deadline:
        sock.settimeout(max(0.05, deadline - time.monotonic()))

        try:
            if not sock.recv(65536):
                return True

        except socket.timeout:
            return False

        except ConnectionResetError:
            return True

    return False


# The message port


def read_message(sock: socket.socket) -> Message:
    client_id, request_id, image_id, frame_seq, status, event, length = MESSAGE_HEADER.unpack(
        recv_exact(sock, MESSAGE_HEADER.size))

    if length > MAX_MESSAGE_TEXT:
        raise WireError(f"message text of {length} bytes is over the limit")

    text = recv_exact(sock, length).decode("utf-8")

    return Message(client_id, request_id, image_id, frame_seq, Status(status), Event(event), text)


class MessageListener:
    """A message client. Everything it receives is kept, in order, in .messages."""

    def __init__(self, host: str, port: int, client_id: int, timeout: float = TIMEOUT) -> None:
        self.sock: socket.socket = connect(host, port, Role.MESSAGE, client_id, timeout)
        self.messages: list[Message] = []

    def close(self) -> None:
        self.sock.close()

    def read_for(self, seconds: float) -> None:
        """Read whatever arrives within the time."""

        deadline = time.monotonic() + seconds

        while True:
            remaining = deadline - time.monotonic()

            if remaining <= 0:
                return

            self.sock.settimeout(remaining)

            try:
                # A header's first byte has arrived: read the rest of the message, however long it takes.
                first = self.sock.recv(1, socket.MSG_PEEK)

                if not first:
                    raise WireError("the message connection was closed")

            except socket.timeout:
                return

            self.sock.settimeout(TIMEOUT)
            self.messages.append(read_message(self.sock))

    def wait_for(self, what: str, matches: MessagePredicate, seconds: float = TIMEOUT, count: int = 1) -> Message:
        """The count-th message (counting from the start) that matches, waiting for it if needed."""

        deadline = time.monotonic() + seconds

        while True:
            found = [message for message in self.messages if matches(message)]

            if len(found) >= count:
                return found[count - 1]

            if time.monotonic() > deadline:
                recent = [f"{m.status.name} {m.event.name} {m.text!r}" for m in self.messages[-8:]]
                raise WireError(f"no {what} within {seconds:.0f} s (last messages: {recent})")

            self.read_for(0.2)

    def wait_for_text(self, text: str, seconds: float = TIMEOUT, count: int = 1) -> Message:
        return self.wait_for(repr(text), lambda message: text in message.text, seconds, count)

    def wait_for_event(self, event: Event, frame_seq: int | None = None, seconds: float = TIMEOUT) -> Message:
        def matches(message: Message) -> bool:
            return message.event == event and (frame_seq is None or message.frame_seq == frame_seq)

        return self.wait_for(f"{event.name} event", matches, seconds)

    def count(self, matches: MessagePredicate) -> int:
        return sum(1 for message in self.messages if matches(message))


# The data port


def read_image_header(sock: socket.socket) -> ImageHeader:
    """A frame's header, and nothing more."""

    (magic, image_id, frame_seq, status, attempt, timestamp, bytesused, frame_duration, exposure, analogue_gain,
     width, height, stride, pixel_format, format_modifier) = IMAGE_HEADER.unpack(recv_exact(sock, IMAGE_HEADER.size))

    if magic != IMAGE_MAGIC:
        raise WireError(f"frame header has the wrong magic number 0x{magic:08X}")

    return ImageHeader(magic, image_id, frame_seq, FrameStatus(status), attempt, timestamp, bytesused,
                       frame_duration, exposure, analogue_gain, width, height, stride, pixel_format, format_modifier)


def read_frame(sock: socket.socket) -> tuple[ImageHeader, bytes]:
    """One frame: its header and its body. Not acknowledged."""

    header = read_image_header(sock)
    body = recv_exact(sock, header.bytesused)

    return header, body


# The preview port


def read_preview(sock: socket.socket) -> tuple[PreviewHeader, bytes]:
    """One preview frame: its header and its JPEG."""

    header = PreviewHeader(*PREVIEW_HEADER.unpack(recv_exact(sock, PREVIEW_HEADER.size)))

    if header.magic != PREVIEW_MAGIC:
        raise WireError(f"preview header has the wrong magic number 0x{header.magic:08X}")

    if header.length > MAX_PREVIEW_BYTES:
        raise WireError(f"preview frame of {header.length} bytes is over the limit")

    return header, recv_exact(sock, header.length)


def jpeg_size(jpeg: bytes) -> tuple[int, int]:
    """A JPEG's (width, height), from its frame header. Raises WireError if it isn't a whole baseline JPEG."""

    if not jpeg.startswith(b"\xff\xd8") or not jpeg.endswith(b"\xff\xd9"):
        raise WireError("not a whole JPEG: no start or end marker")

    start = jpeg.find(b"\xff\xc0")

    if start < 0:
        raise WireError("not a baseline JPEG: no SOF0 marker")

    height, width = struct.unpack_from(">HH", jpeg, start + 5)

    return width, height


# A whole session: control, message and data clients


@dataclass
class Session:
    """A control client with its own message connection, and a data client, on one server."""

    host: str
    control_port: int
    message_port: int
    data_port: int
    client_id: int = 0x5E5510
    data_client_id: int = 0xDA7A
    connect_data: bool = True
    connect_timeout: float = TIMEOUT    # for the first connections, e.g. while the server starts

    control: socket.socket = field(init=False)
    messages: MessageListener = field(init=False)
    data: socket.socket | None = field(init=False, default=None)
    _next_request: int = field(init=False, default=1)

    def __post_init__(self) -> None:
        self.messages = MessageListener(self.host, self.message_port, self.client_id, self.connect_timeout)
        self.control = connect(self.host, self.control_port, Role.CONTROL, self.client_id, self.connect_timeout)

        if self.connect_data:
            self.open_data()

    def close(self) -> None:
        self.messages.close()
        self.control.close()
        self.close_data()

    # Control

    def send_command(self, command: int, payload: bytes = b"") -> int:
        """Send a command. Returns its request_id."""

        request_id = self._next_request
        self._next_request += 1

        self.control.sendall(encode_command(command, request_id, payload))

        return request_id

    def reply(self, request_id: int, seconds: float = TIMEOUT) -> Message:
        """The reply to one of this session's commands."""

        def matches(message: Message) -> bool:
            return message.client_id == self.client_id and message.request_id == request_id

        return self.messages.wait_for(f"reply to request {request_id}", matches, seconds)

    def command(self, command: int, payload: bytes = b"") -> Message:
        return self.reply(self.send_command(command, payload))

    def capture(self, image_id: int) -> Message:
        return self.command(Command.CAPTURE, capture_payload(image_id))

    def set_exposure(self, microseconds: int) -> Message:
        return self.command(Command.SET_EXPOSURE, exposure_payload(microseconds))

    def set_gain(self, gain: float) -> Message:
        return self.command(Command.SET_GAIN, gain_payload(gain))

    def preview_start(self) -> Message:
        return self.command(Command.PREVIEW_START)

    def preview_stop(self) -> Message:
        return self.command(Command.PREVIEW_STOP)

    def status(self) -> dict[str, str]:
        """STATUS, as its key: value lines."""

        reply = self.command(Command.STATUS)

        if reply.status != Status.OK:
            raise WireError(f"STATUS failed: {reply.text}")

        values: dict[str, str] = {}

        for line in reply.text.splitlines():
            key, _, value = line.partition(": ")
            values[key] = value

        return values

    def buffers_free(self) -> bool:
        status = self.status()

        return status.get("buffers_free") == status.get("buffers_total")

    def wait_open(self, seconds: float = TIMEOUT) -> None:
        """Wait until STATUS says the camera is available."""

        deadline = time.monotonic() + seconds

        while self.status().get("camera") != "available":
            if time.monotonic() > deadline:
                raise WireError("the camera did not open")

            time.sleep(0.2)

    # Data

    def open_data(self) -> None:
        self.data = connect(self.host, self.data_port, Role.DATA, self.data_client_id, self.connect_timeout)

    def reconnect_control(self) -> None:
        self.control.close()
        self.control = connect(self.host, self.control_port, Role.CONTROL, self.client_id)

    def reconnect_messages(self) -> None:
        self.messages.close()
        self.messages = MessageListener(self.host, self.message_port, self.client_id)

    def close_data(self) -> None:
        if self.data is not None:
            self.data.close()
            self.data = None

    def receive_frame(self, acknowledge: bool = True) -> tuple[ImageHeader, bytes]:
        if self.data is None:
            raise WireError("no data client")

        self.data.settimeout(TIMEOUT)
        header, body = read_frame(self.data)

        if acknowledge:
            self.data.sendall(ACK)

        return header, body

    def drain_frames(self, seconds: float = TIMEOUT) -> list[ImageHeader]:
        """Receive and acknowledge frames until every buffer is free."""

        deadline = time.monotonic() + seconds
        received: list[ImageHeader] = []

        while not self.buffers_free():
            if time.monotonic() > deadline:
                raise WireError("buffers still in use after draining")

            if self.data is None:
                raise WireError("no data client")

            # Only start reading once a frame has begun to arrive, so a wait never ends part way through one.
            readable, _, _ = select.select([self.data], [], [], 0.5)

            if not readable:
                continue

            self.data.settimeout(TIMEOUT)
            header, _ = read_frame(self.data)

            self.data.sendall(ACK)
            received.append(header)

        return received
