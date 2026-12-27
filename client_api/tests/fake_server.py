"""A fake v1 server, built on client_api.protocol, for testing the API without a camera.

It speaks protocol.md: the handshake on all ports, framed control commands, broadcast
messages to up to 8 message clients, frames held until acknowledged and resent after
a reconnect, and preview mode, with preview frames (whatever bytes a test publishes) sent
newest-first to up to 4 preview clients. Frames are small synthetic 12-bit packed Bayer images whose pixels can be
predicted with ``expected_pixels(frame_seq)``.

Faults can be injected: cut the data connection partway through a frame, lose an
acknowledgement, fail a frame, reject captures, hold back replies, or random faults.
"""

import dataclasses
import random
import socket
import struct
import threading
import time
from collections import deque
from collections.abc import Callable
from typing import Any

import numpy as np
import numpy.typing as npt

from client_api.frame import MIPI_CSI2_PACKED, fourcc
from client_api.protocol import (ACK_MAGIC, CONTROL_HEADER, DATA_ACK, HELLO, HELLO_MAGIC, JPEG_FOURCC,
                                 MAX_CONTROL_PAYLOAD, MAX_EXPOSURE_US, MAX_MESSAGE_CLIENTS, MAX_PREVIEW_CLIENTS,
                                 MAX_QUEUED_MESSAGES, PROTOCOL_VERSION, ControlHeader, ControlType, FrameStatus,
                                 Goodbye, GoodbyeReason, ImageHeader, MessageEvent, MessageStatus, PreviewHeader,
                                 Role, encode_message)
from client_api.transport import ConnectionConfig

POLL = 0.05

# The preview's frame period: longer exposures are cut to this and the gain raised (protocol.md §7.3).
PREVIEW_FRAME_US = 25000

Pixels = npt.NDArray[np.uint16]


def pack12(pixels: Pixels, stride: int) -> bytes:
    """Pack a (height, width) array of 12-bit values as MIPI CSI-2 rows of ``stride`` bytes."""

    height, width = pixels.shape
    p = pixels.astype(np.uint16)

    out = np.zeros((height, stride), dtype=np.uint8)
    row = out[:, : width * 3 // 2].reshape(height, width // 2, 3)
    row[..., 0] = p[:, 0::2] >> 4
    row[..., 1] = p[:, 1::2] >> 4
    row[..., 2] = (p[:, 0::2] & 0x0F) | ((p[:, 1::2] & 0x0F) << 4)

    return out.tobytes()


def _close(sock: socket.socket) -> None:

    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass

    try:
        sock.close()
    except OSError:
        pass


def _recv_exact(sock: socket.socket, n: int, keep_going: Callable[[], bool]) -> bytes:

    buf = bytearray()

    while len(buf) < n:

        try:
            chunk = sock.recv(n - len(buf))
        except socket.timeout:
            if not keep_going():
                raise ConnectionError("stopped waiting") from None
            continue

        if not chunk:
            raise ConnectionError("closed")

        buf += chunk

    return bytes(buf)


@dataclasses.dataclass
class _FakeFrame:
    header: ImageHeader    # attempt is filled in each time the frame is sent
    body: bytes
    sends: int = 0


class _MessageConn:
    """One message client, with its own send queue and sender thread."""

    def __init__(self, server: "FakeServer", sock: socket.socket, client_id: int) -> None:
        self.server = server
        self.sock = sock
        self.client_id = client_id

        self.queue: deque[bytes] = deque()
        self.cond = threading.Condition()
        self.alive = True

        self.thread = threading.Thread(target=self._run, name="fake-message-send", daemon=True)

    def put(self, data: bytes) -> None:
        with self.cond:

            if not self.alive:
                return

            # A client that falls too far behind is disconnected (protocol.md §5.3).
            if len(self.queue) >= MAX_QUEUED_MESSAGES:
                self.alive = False
                self.cond.notify()
                return

            self.queue.append(data)
            self.cond.notify()

    def kill(self) -> None:
        with self.cond:
            self.alive = False
            self.cond.notify()

        _close(self.sock)

    def _run(self) -> None:

        try:
            while True:

                with self.cond:
                    while self.alive and not self.queue and self.server.running:
                        self.cond.wait(POLL)
                    if not self.alive or not self.server.running:
                        return
                    data = self.queue.popleft()

                self.sock.sendall(data)

        except OSError:
            pass

        finally:
            self.server._remove_message_conn(self)
            _close(self.sock)


class _PreviewConn:
    """One preview client: only the newest frame waits to be sent, by its own sender thread."""

    def __init__(self, server: "FakeServer", sock: socket.socket, client_id: int) -> None:
        self.server = server
        self.sock = sock
        self.client_id = client_id

        self.latest: bytes | None = None
        self.cond = threading.Condition()
        self.alive = True

        self.thread = threading.Thread(target=self._run, name="fake-preview-send", daemon=True)

    def put(self, data: bytes) -> None:
        with self.cond:
            self.latest = data
            self.cond.notify()

    def kill(self) -> None:
        with self.cond:
            self.alive = False
            self.cond.notify()

        _close(self.sock)

    def _run(self) -> None:

        try:
            while True:

                with self.cond:
                    while self.alive and self.latest is None and self.server.running:
                        self.cond.wait(POLL)
                    if not self.alive or not self.server.running or self.latest is None:
                        return
                    data = self.latest
                    self.latest = None

                self.sock.sendall(data)

        except OSError:
            pass

        finally:
            self.server._remove_preview_conn(self)
            _close(self.sock)


class FakeServer:

    def __init__(self, *, width: int = 64, height: int = 4, stride: int = 128, buffers: int = 4,
                 hello_version: int = PROTOCOL_VERSION) -> None:

        self.width = width
        self.height = height
        self.stride = stride
        self.buffers = buffers
        self.hello_version = hello_version
        self.running = False

        # Connections and frames, guarded by _lock.
        self._lock = threading.Condition()
        self._listeners: dict[Role, socket.socket] = {}
        self._threads: list[threading.Thread] = []
        self._control_sock: socket.socket | None = None
        self._control_client_id = 0
        self._message_conns: list[_MessageConn] = []
        self._data_sock: socket.socket | None = None
        self._data_client_id = 0
        self._preview_conns: list[_PreviewConn] = []

        # Preview mode, and the next preview frame's number.
        self.preview_running = False
        self._preview_seq = 0

        # Held while a frame is written, so a Goodbye only ever goes between frames, as on the real server.
        self._data_write_lock = threading.Lock()
        self._pending: deque[_FakeFrame] = deque()
        self._next_seq = random.getrandbits(64)

        # Camera settings.
        self.exposure_us = 10000
        self.gain = 2.0

        # Observations, for tests.
        self.acks_received = 0
        self.frames_delivered = 0
        self.data_connections = 0

        # Faults.
        self.reject_reason: str | None = None
        self.suppress_replies = False
        self._cut_next_frame_at: int | None = None
        self._lose_next_ack = False
        self._fail_next: FrameStatus | None = None
        self._random: random.Random | None = None
        self._p_cut = 0.0
        self._p_lose_ack = 0.0

    # --- setup ---

    def start(self) -> "FakeServer":
        self.running = True

        for role in Role:
            lsock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            lsock.bind(("127.0.0.1", 0))
            lsock.listen(16)
            lsock.settimeout(POLL)

            self._listeners[role] = lsock
            self._spawn(self._accept_loop, role, name=f"fake-accept-{role.name}")

        self._spawn(self._data_worker, name="fake-data")

        return self

    def stop(self) -> None:
        self.running = False

        with self._lock:
            self._lock.notify_all()

        for thread in self._threads:
            thread.join(2)

        for lsock in self._listeners.values():
            lsock.close()

        if self._control_sock is not None:
            _close(self._control_sock)

        for conn in list(self._message_conns):
            conn.kill()

        for preview_conn in list(self._preview_conns):
            preview_conn.kill()

        if self._data_sock is not None:
            _close(self._data_sock)

    def __enter__(self) -> "FakeServer":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.stop()

    def port(self, role: Role) -> int:
        port: int = self._listeners[role].getsockname()[1]

        return port

    def config(self, **overrides: Any) -> ConnectionConfig:
        config = ConnectionConfig(host="127.0.0.1", control_port=self.port(Role.CONTROL),
                                  message_port=self.port(Role.MESSAGE), data_port=self.port(Role.DATA),
                                  preview_port=self.port(Role.PREVIEW), backoff=(0.01, 0.05), connect_timeout=2.0)

        return dataclasses.replace(config, **overrides)

    def _spawn(self, target: Callable[..., None], *args: object, name: str) -> None:
        thread = threading.Thread(target=target, args=args, name=name, daemon=True)
        thread.start()

        self._threads.append(thread)

    # --- faults and helpers for tests ---

    def cut_next_frame_at(self, nbytes: int) -> None:
        """Close the data connection after sending ``nbytes`` of the next frame (header included)."""

        self._cut_next_frame_at = nbytes

    def lose_next_ack(self) -> None:
        """Accept the next acknowledgement, then act as if it never arrived: close and resend."""

        self._lose_next_ack = True

    def fail_next_capture(self, status: FrameStatus = FrameStatus.CANCELLED) -> None:
        self._fail_next = status

    def random_faults(self, seed: int, p_cut: float = 0.0, p_lose_ack: float = 0.0) -> None:
        self._random = random.Random(seed)
        self._p_cut = p_cut
        self._p_lose_ack = p_lose_ack

    def push_message(self, text: str, status: MessageStatus = MessageStatus.INFO,
                     event: MessageEvent = MessageEvent.NONE, *, image_id: int = 0, frame_seq: int = 0) -> None:
        self._broadcast(encode_message(text, status, event, image_id=image_id, frame_seq=frame_seq))

    def drop_control(self) -> None:
        with self._lock:
            sock = self._control_sock

        if sock is not None:
            _close(sock)

    def drop_data(self) -> None:
        with self._lock:
            sock = self._data_sock

        if sock is not None:
            _close(sock)

    def publish_preview(self, jpeg: bytes, width: int = 640, height: int = 480) -> int | None:
        """Send a preview frame to every preview client, as the camera would in preview mode.

        Does nothing in capture mode, as on the real server. Returns the frame's preview_seq, or None.
        """

        with self._lock:
            if not self.preview_running:
                return None

            seq = self._preview_seq
            self._preview_seq += 1
            conns = list(self._preview_conns)

        exposure, gain = self.preview_settings()
        header = PreviewHeader(preview_seq=seq, timestamp=time.time_ns(), exposure=exposure, analogue_gain=gain,
                               width=width, height=height, pixel_format=JPEG_FOURCC, length=len(jpeg))
        data = header.pack() + jpeg

        for conn in conns:
            conn.put(data)

        return seq

    def send_raw_preview(self, data: bytes) -> None:
        """Send these bytes to every preview client as they are, to break the stream on purpose."""

        with self._lock:
            conns = list(self._preview_conns)

        for conn in conns:
            conn.put(data)

    def preview_settings(self) -> tuple[int, float]:
        """The exposure and gain a preview frame is taken with: capped exposure, gain raised to match."""

        if self.exposure_us <= PREVIEW_FRAME_US:
            return self.exposure_us, self.gain

        return PREVIEW_FRAME_US, self.gain * self.exposure_us / PREVIEW_FRAME_US

    def preview_client_count(self) -> int:
        with self._lock:
            return len(self._preview_conns)

    def drop_previews(self) -> None:
        """Close every preview connection, as a network failure would."""

        with self._lock:
            conns = list(self._preview_conns)

        for conn in conns:
            _close(conn.sock)

    def message_client_count(self) -> int:
        with self._lock:
            return len(self._message_conns)

    def pending_count(self) -> int:
        with self._lock:
            return len(self._pending)

    def expected_pixels(self, frame_seq: int) -> Pixels:
        y, x = np.mgrid[0: self.height, 0: self.width]

        return ((x + y * self.width + (frame_seq & 0xFFF)) & 0xFFF).astype(np.uint16)

    # --- accepting and the handshake ---

    def _accept_loop(self, role: Role) -> None:

        lsock = self._listeners[role]

        while self.running:

            try:
                sock, _ = lsock.accept()
            except socket.timeout:
                continue
            except OSError:
                return

            threading.Thread(target=self._admit, args=(role, sock), name="fake-admit", daemon=True).start()

    def _admit(self, role: Role, sock: socket.socket) -> None:

        try:
            sock.settimeout(5.0)
            magic, version, client_role, client_id = HELLO.unpack(
                _recv_exact(sock, HELLO.size, lambda: self.running))

            if magic != HELLO_MAGIC:
                _close(sock)
                return

            sock.sendall(HELLO.pack(HELLO_MAGIC, self.hello_version, role, client_id))

            if version != PROTOCOL_VERSION or client_role != role or self.hello_version != PROTOCOL_VERSION:
                _close(sock)
                return

            sock.settimeout(POLL)

            if role == Role.CONTROL:
                self._admit_control(sock, client_id)
            elif role == Role.MESSAGE:
                self._admit_message(sock, client_id)
            elif role == Role.PREVIEW:
                self._admit_preview(sock, client_id)
            else:
                self._admit_data(sock, client_id)

        except OSError:
            _close(sock)

    def _admit_control(self, sock: socket.socket, client_id: int) -> None:

        with self._lock:
            old = self._control_sock
            old_client_id = self._control_client_id
            self._control_sock = sock
            self._control_client_id = client_id

        # Newest wins; a different client is told who replaced it (protocol.md §3.5).
        if old is not None:
            if old_client_id != client_id:
                try:
                    old.sendall(Goodbye(GoodbyeReason.REPLACED, client_id).pack())
                except OSError:
                    pass

            _close(old)

        self._control_loop(sock, client_id)

    def _admit_message(self, sock: socket.socket, client_id: int) -> None:

        conn = _MessageConn(self, sock, client_id)
        to_close: list[_MessageConn] = []

        # Replace a connection with the same client_id; make room if the limit is reached.
        with self._lock:
            for existing in list(self._message_conns):
                if existing.client_id == client_id:
                    to_close.append(existing)
                    self._message_conns.remove(existing)

            while len(self._message_conns) >= MAX_MESSAGE_CLIENTS:
                to_close.append(self._message_conns.pop(0))

            self._message_conns.append(conn)

        for old in to_close:
            old.kill()

        # The camera state always comes first, then the mode if previewing (protocol.md §5.3).
        conn.put(encode_message("Camera available", MessageStatus.INFO, MessageEvent.CAMERA_AVAILABLE))

        if self.preview_running:
            conn.put(encode_message("Preview started", MessageStatus.INFO, MessageEvent.PREVIEW_STARTED))

        conn.thread.start()

    def _admit_preview(self, sock: socket.socket, client_id: int) -> None:

        conn = _PreviewConn(self, sock, client_id)
        to_close: list[_PreviewConn] = []

        # Replace a connection with the same client_id; make room if the limit is reached (protocol.md §3.3).
        with self._lock:
            for existing in list(self._preview_conns):
                if existing.client_id == client_id:
                    to_close.append(existing)
                    self._preview_conns.remove(existing)

            while len(self._preview_conns) >= MAX_PREVIEW_CLIENTS:
                to_close.append(self._preview_conns.pop(0))

            self._preview_conns.append(conn)

        for old in to_close:
            old.kill()

        conn.thread.start()

    def _remove_preview_conn(self, conn: _PreviewConn) -> None:
        with self._lock:
            if conn in self._preview_conns:
                self._preview_conns.remove(conn)

    def _remove_message_conn(self, conn: _MessageConn) -> None:
        with self._lock:
            if conn in self._message_conns:
                self._message_conns.remove(conn)

    def _admit_data(self, sock: socket.socket, client_id: int) -> None:

        with self._lock:
            old = self._data_sock
            old_client_id = self._data_client_id
            self._data_sock = sock
            self._data_client_id = client_id
            self.data_connections += 1
            self._lock.notify_all()

        # Newest wins; a different client is told who replaced it (protocol.md §3.5).
        if old is not None:
            if old_client_id != client_id:
                with self._data_write_lock:
                    try:
                        old.sendall(Goodbye(GoodbyeReason.REPLACED, client_id).pack())
                    except OSError:
                        pass

            _close(old)

    # --- messages ---

    def _broadcast(self, data: bytes) -> None:

        with self._lock:
            conns = list(self._message_conns)

        for conn in conns:
            conn.put(data)

    def _reply(self, client_id: int, request_id: int, status: MessageStatus, text: str, *, image_id: int = 0,
               frame_seq: int = 0) -> None:

        if self.suppress_replies:
            return

        self._broadcast(encode_message(text, status, MessageEvent.NONE, client_id=client_id,
                                       request_id=request_id, image_id=image_id, frame_seq=frame_seq))

    # --- control ---

    def _control_loop(self, sock: socket.socket, client_id: int) -> None:

        buf = bytearray()

        try:
            while self.running:

                try:
                    chunk = sock.recv(4096)
                except socket.timeout:
                    continue

                if not chunk:
                    break

                buf += chunk

                # Handle every complete command; keep a partial one for the next read.
                while len(buf) >= CONTROL_HEADER.size:

                    header = ControlHeader.unpack(bytes(buf[: CONTROL_HEADER.size]))
                    if header.length > MAX_CONTROL_PAYLOAD:
                        raise ConnectionError("protocol error: payload too long")

                    end = CONTROL_HEADER.size + header.length
                    if len(buf) < end:
                        break

                    payload = bytes(buf[CONTROL_HEADER.size: end])
                    del buf[:end]

                    self._handle_command(client_id, header, payload)

        except OSError:
            pass

        finally:
            with self._lock:
                if self._control_sock is sock:
                    self._control_sock = None

            _close(sock)

    def _handle_command(self, client_id: int, header: ControlHeader, payload: bytes) -> None:

        request_id = header.request_id
        expected = {ControlType.STATUS: 0, ControlType.CAPTURE: 8, ControlType.SET_EXPOSURE: 8,
                    ControlType.SET_GAIN: 4, ControlType.PREVIEW_START: 0, ControlType.PREVIEW_STOP: 0}

        try:
            command = ControlType(header.type)
        except ValueError:
            self._reply(client_id, request_id, MessageStatus.ERROR, f"unknown command type {header.type}")
            return

        if len(payload) != expected[command]:
            self._reply(client_id, request_id, MessageStatus.ERROR, f"wrong payload length {len(payload)}")
            return

        if command == ControlType.STATUS:
            self._reply(client_id, request_id, MessageStatus.OK, self._status_text())

        elif command == ControlType.SET_EXPOSURE:
            (exposure,) = struct.unpack("<q", payload)
            if not 1 <= exposure <= MAX_EXPOSURE_US:
                self._reply(client_id, request_id, MessageStatus.ERROR, "exposure out of range")
            else:
                self.exposure_us = exposure
                self._reply(client_id, request_id, MessageStatus.OK, f"Exposure set to {exposure} us")

        elif command == ControlType.SET_GAIN:
            (gain,) = struct.unpack("<f", payload)
            self.gain = gain
            self._reply(client_id, request_id, MessageStatus.OK, f"Gain set to {gain}")

        elif command == ControlType.PREVIEW_START:
            self._preview_start(client_id, request_id)

        elif command == ControlType.PREVIEW_STOP:
            self._preview_stop(client_id, request_id)

        else:
            (image_id,) = struct.unpack("<Q", payload)
            self._capture(client_id, request_id, image_id)

    def _preview_start(self, client_id: int, request_id: int) -> None:

        with self._lock:
            already = self.preview_running
            pending = len(self._pending)
            if not already and not pending:
                self.preview_running = True

        if already:
            self._reply(client_id, request_id, MessageStatus.OK, "Preview already running")
            return

        if pending:
            self._reply(client_id, request_id, MessageStatus.ERROR,
                        f"Preview refused: {pending} raw frames not yet delivered")
            return

        # The reply first, then the event (protocol.md §7.2).
        self._reply(client_id, request_id, MessageStatus.OK, "Preview started")
        self.push_message("Preview started", MessageStatus.INFO, MessageEvent.PREVIEW_STARTED)

    def _preview_stop(self, client_id: int, request_id: int) -> None:

        with self._lock:
            was_running = self.preview_running
            self.preview_running = False

        if not was_running:
            self._reply(client_id, request_id, MessageStatus.OK, "Preview not running")
            return

        self._reply(client_id, request_id, MessageStatus.OK, "Preview stopped")
        self.push_message("Preview stopped", MessageStatus.INFO, MessageEvent.PREVIEW_STOPPED)

    def _status_text(self) -> str:

        with self._lock:
            pending = len(self._pending)
            in_flight = 1 if self._pending and self._pending[0].sends and self._data_sock else 0
            data_client = "connected" if self._data_sock is not None else "disconnected"
            mode = "preview" if self.preview_running else "capture"
            preview_clients = len(self._preview_conns)

        return "\n".join([
            "camera: available", f"exposure_us: {self.exposure_us}", f"gain: {self.gain}",
            f"buffers_total: {self.buffers}", f"buffers_free: {self.buffers - pending}", "capturing: 0",
            f"ready: {pending - in_flight}", f"in_flight: {in_flight}", f"data_client: {data_client}",
            f"mode: {mode}", f"preview_clients: {preview_clients}", "preview_fps: 0.0",
        ])

    def _capture(self, client_id: int, request_id: int, image_id: int) -> None:

        if self.reject_reason is not None:
            self._reply(client_id, request_id, MessageStatus.ERROR, self.reject_reason, image_id=image_id)
            return

        if self.preview_running:
            self._reply(client_id, request_id, MessageStatus.ERROR, "Capture refused: preview running",
                        image_id=image_id)
            return

        with self._lock:
            full = len(self._pending) >= self.buffers
            seq = self._next_seq
            if not full:
                self._next_seq = (self._next_seq + 1) % 2**64

        if full:
            self._reply(client_id, request_id, MessageStatus.ERROR,
                        f"all {self.buffers} camera buffers in use", image_id=image_id)
            return

        # The OK reply always goes before any event about the frame (protocol.md §4.4).
        self._reply(client_id, request_id, MessageStatus.OK, "Capture requested", image_id=image_id,
                    frame_seq=seq)

        # "Capture" the frame.
        status = self._fail_next if self._fail_next is not None else FrameStatus.OK
        self._fail_next = None

        body = pack12(self.expected_pixels(seq), self.stride) if status == FrameStatus.OK else b""
        header = ImageHeader(image_id=image_id, frame_seq=seq, status=status, attempt=0,
                             timestamp=time.time_ns(), bytesused=len(body), frame_duration=33333,
                             exposure=self.exposure_us, analogue_gain=self.gain, width=self.width,
                             height=self.height, stride=self.stride, pixel_format=fourcc("RG12"),
                             format_modifier=MIPI_CSI2_PACKED)

        with self._lock:
            self._pending.append(_FakeFrame(header, body))
            self._lock.notify_all()

        if status == FrameStatus.OK:
            self.push_message("Frame captured", MessageStatus.INFO, MessageEvent.FRAME_CAPTURED,
                              image_id=image_id, frame_seq=seq)
        else:
            self.push_message("Frame failed", MessageStatus.ERROR, MessageEvent.FRAME_FAILED,
                              image_id=image_id, frame_seq=seq)

    # --- data ---

    def _data_worker(self) -> None:

        while self.running:

            with self._lock:
                while self.running and not (self._data_sock is not None and self._pending):
                    self._lock.wait(POLL)
                if not self.running or self._data_sock is None:
                    return
                sock = self._data_sock
                frame = self._pending[0]

            try:
                self._send_frame(sock, frame)
            except OSError:
                with self._lock:
                    if self._data_sock is sock:
                        self._data_sock = None
                _close(sock)

    def _send_frame(self, sock: socket.socket, frame: _FakeFrame) -> None:

        header = dataclasses.replace(frame.header, attempt=frame.sends)
        frame.sends += 1
        payload = header.pack() + frame.body

        # Send it, unless a fault cuts the connection partway through.
        cut = self._cut_next_frame_at
        self._cut_next_frame_at = None
        if cut is None and self._random is not None and self._random.random() < self._p_cut:
            cut = self._random.randrange(1, len(payload))

        sock.settimeout(5.0)
        with self._data_write_lock:
            if cut is not None:
                sock.sendall(payload[:cut])
                raise ConnectionError("fault: connection cut partway through a frame")
            sock.sendall(payload)

        # Wait for the acknowledgement.
        sock.settimeout(POLL)
        ack = _recv_exact(sock, DATA_ACK.size, lambda: self.running and self._data_sock is sock)

        (magic,) = DATA_ACK.unpack(ack)
        if magic != ACK_MAGIC:
            raise ConnectionError("protocol error: bad ack")

        self.acks_received += 1

        # A lost acknowledgement: keep the frame and drop the connection, so it is resent.
        lose = self._lose_next_ack
        self._lose_next_ack = False
        if not lose and self._random is not None and self._random.random() < self._p_lose_ack:
            lose = True

        if lose:
            raise ConnectionError("fault: acknowledgement lost")

        # Delivered: release the frame.
        with self._lock:
            self._pending.popleft()
            self.frames_delivered += 1

        self.push_message("Frame delivered", MessageStatus.INFO, MessageEvent.FRAME_DELIVERED,
                          image_id=header.image_id, frame_seq=header.frame_seq)
