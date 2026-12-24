"""DataClient: receives frames on the data port and acknowledges them."""

import socket
import threading
from collections import deque
from collections.abc import Callable

from .errors import FrameFailedError, ReplacedError
from .events import (ConnectionEvent, ConnectionState, Dispatcher, ListenerError, Listeners, PullBuffer,
                     Subscription)
from .frame import Frame, FrameFailed
from .protocol import (ACK_BYTES, GOODBYE, GOODBYE_MAGIC, IMAGE_HEADER, MAGIC, FrameStatus, Goodbye, GoodbyeReason,
                       ImageHeader, Role)
from .transport import ConnectionConfig, Link, Stopped, new_client_id, recv_exact

# How many recent frame_seq values are remembered to recognise resent frames.
SEEN_HISTORY = 4096

# Something received on the data socket that takes a place in the queue.
Received = Frame | FrameFailed

# What the data dispatcher thread handles, in the order the reader posted it.
DataItem = Frame | FrameFailed | ConnectionEvent | ListenerError


class DataClient:
    """Receives frames, in capture order, and acknowledges each one.

    For each frame: receive all of it, skip it if it's a resend already received (same
    ``frame_seq``), put it on the API's queue, *then* acknowledge it, then hand it on.
    Frames go to ``on_frame`` listeners if there are any, otherwise they wait for
    ``wait_for_frame()``. At most ``queue_size`` frames are held this way; when the queue is
    full the reader stops before acknowledging, so the server holds the next frame instead
    of anything being dropped.

    If another data client takes over the data port, the server says so, and this client
    stops for good instead of reconnecting and taking the port back: a CLOSED event whose
    reason names the new client. Frames already received are still handed on; after them,
    ``wait_for_frame`` raises ``ReplacedError``. A frame this client had received but not
    yet acknowledged is sent to the new client as well.
    """

    def __init__(self, config: ConnectionConfig | None = None, *, client_id: int | None = None,
                 queue_size: int = 4) -> None:

        if queue_size < 1:
            raise ValueError("queue_size must be at least 1")

        self.config: ConnectionConfig = config if config is not None else ConnectionConfig()
        self.client_id: int = client_id if client_id is not None else new_client_id()
        self.queue_size: int = queue_size

        # Listeners, and the thread that calls them.
        self._dispatcher: Dispatcher[DataItem] = Dispatcher("data", self._route)
        self._errors: Listeners[ListenerError] = Listeners("error", None)
        self._frames: Listeners[Frame] = Listeners("frame", self._dispatcher.post)
        self._failures: Listeners[FrameFailed] = Listeners("frame_failed", self._dispatcher.post)
        self._connections: Listeners[ConnectionEvent] = Listeners("connection", self._dispatcher.post)

        # Frames waiting for wait_for_frame(), and how many frames are held in total.
        self._pull: PullBuffer[Received] = PullBuffer()
        self._space = threading.Condition()
        self._held = 0

        # Recently received frame_seq values, to recognise resends.
        self._seen_order: deque[int] = deque()
        self._seen: set[int] = set()

        # Set once another data client has replaced this one; empty until then.
        self._replaced_reason = ""

        self._link = Link(name="data", config=self.config, port=self.config.data_port, role=Role.DATA,
                          client_id=self.client_id, nodelay=True, serve=self._serve,
                          on_state=self._link_state)

    # --- listeners ---

    def on_frame(self, listener: Callable[[Frame], object]) -> Subscription:
        """``listener(Frame)`` for every frame, in capture order."""

        return self._frames.add(listener)

    def on_frame_failed(self, listener: Callable[[FrameFailed], object]) -> Subscription:
        """``listener(FrameFailed)`` when the camera cancelled or failed a frame."""

        return self._failures.add(listener)

    def on_connection(self, listener: Callable[[ConnectionEvent], object]) -> Subscription:
        return self._connections.add(listener)

    def on_error(self, listener: Callable[[ListenerError], object]) -> Subscription:
        return self._errors.add(listener)

    # --- lifecycle ---

    def start(self) -> "DataClient":
        self._dispatcher.start()
        self._link.start()

        return self

    def close(self) -> None:
        """Disconnect. Frames already acknowledged are still handed to listeners first.

        A frame being received, or waiting for queue space, is not acknowledged; the server
        keeps it and sends it to the next data client.
        """

        self._link.close()

        with self._space:
            self._space.notify_all()

        self._dispatcher.stop()

    def __enter__(self) -> "DataClient":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.close()

    @property
    def connected(self) -> bool:
        return self._link.connected

    @property
    def replaced(self) -> bool:
        """True once another data client has taken over the data port; this one has stopped."""

        return bool(self._replaced_reason)

    def wait_connected(self, timeout: float | None = None) -> bool:
        return self._link.wait_connected(timeout)

    # --- blocking pull ---

    def wait_for_frame(self, image_id: int | None = None, timeout: float | None = None) -> Frame:
        """Return the oldest waiting frame, or the oldest with this ``image_id``.

        Only available while no ``on_frame`` listener is registered. Raises
        ``FrameFailedError`` if the matching item is a failed frame (and no
        ``on_frame_failed`` listener took it), and ``client_api.TimeoutError`` on timeout.
        """

        if self._frames:
            raise RuntimeError("wait_for_frame can't be used while on_frame listeners are registered")

        def match(item: Received) -> bool:
            return image_id is None or item.image_id == image_id

        item = self._pull.take(match, timeout)
        self._release()

        if isinstance(item, FrameFailed):
            raise FrameFailedError(item)

        return item

    # --- internals ---

    def _link_state(self, state: ConnectionState, reason: str) -> None:
        self._dispatcher.post(ConnectionEvent("data", state, reason))

    def _remember(self, frame_seq: int) -> None:
        self._seen.add(frame_seq)
        self._seen_order.append(frame_seq)

        if len(self._seen_order) > SEEN_HISTORY:
            self._seen.discard(self._seen_order.popleft())

    def _reserve(self, stop: threading.Event) -> None:

        with self._space:

            while self._held >= self.queue_size:
                if stop.is_set():
                    raise Stopped()

                self._space.wait(0.2)

            self._held += 1

    def _release(self) -> None:
        with self._space:
            self._held -= 1
            self._space.notify_all()

    def _serve(self, sock: socket.socket, stop: threading.Event) -> None:

        while True:

            # A frame header, or a Goodbye: they differ from the first 4 bytes, their magic number.
            start = recv_exact(sock, MAGIC.size, stop)
            (magic,) = MAGIC.unpack(start)

            if magic == GOODBYE_MAGIC:
                self._goodbye(Goodbye.unpack(start + recv_exact(sock, GOODBYE.size - MAGIC.size, stop)))
                raise Stopped()

            header = ImageHeader.unpack(start + recv_exact(sock, IMAGE_HEADER.size - MAGIC.size, stop))
            body = recv_exact(sock, header.bytesused, stop) if header.bytesused else b""

            if header.frame_seq in self._seen:
                # A resend whose first acknowledgement was lost: acknowledge, keep one copy.
                sock.sendall(ACK_BYTES)
                continue

            item: Received
            if header.status == FrameStatus.OK:
                item = Frame.from_header(header, body)
            else:
                item = FrameFailed.from_header(header)

            self._reserve(stop)
            self._remember(header.frame_seq)

            self._dispatcher.post(item)

            sock.sendall(ACK_BYTES)

    def _goodbye(self, goodbye: Goodbye) -> None:
        """Runs on the data reader thread: stop for good."""

        if goodbye.reason == GoodbyeReason.REPLACED:
            self._replaced_reason = f"replaced by data client 0x{goodbye.by_client_id:016X}"

        self._link.retire(self._replaced_reason)

    def _route(self, item: DataItem) -> None:

        if isinstance(item, Frame):
            if self._frames.call(item):
                self._release()
            else:
                self._pull.put(item)

        elif isinstance(item, FrameFailed):
            if self._failures.call(item):
                self._release()
            else:
                self._pull.put(item)

        elif isinstance(item, ConnectionEvent):
            # Posted after every frame received before it, so wait_for_frame hands those out first.
            if item.state == ConnectionState.CLOSED and self._replaced_reason:
                self._pull.fail(ReplacedError(self._replaced_reason))

            self._connections.call(item)

        else:
            self._errors.call(item)
