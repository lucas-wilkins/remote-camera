"""PreviewClient: receives the live JPEG preview on the preview port (protocol.md §7)."""

import socket
import threading
from collections.abc import Callable
from dataclasses import dataclass, field
from types import ModuleType

import numpy as np
import numpy.typing as npt

from .errors import UnsupportedFormatError
from .events import ConnectionEvent, ConnectionState, Dispatcher, ListenerError, Listeners, PullBuffer, Subscription
from .frame import fourcc_name
from .protocol import JPEG_FOURCC, PREVIEW_HEADER, PreviewHeader, Role
from .transport import ConnectionConfig, Link, new_client_id, recv_exact

ImageArray = npt.NDArray[np.uint8]


@dataclass(frozen=True)
class PreviewFrame:
    """One preview frame: the header's values and the JPEG bytes.

    ``to_bgr()`` and ``to_rgb()`` decode the JPEG with OpenCV, which is imported only when
    one of them is called.
    """

    preview_seq: int     # counts the server's preview frames; gaps are frames this client didn't get
    timestamp: int       # ns since the Unix epoch, 0 if unknown
    exposure: int        # µs actually used, 0 if unknown
    gain: float          # analogue gain actually used, 0 if unknown
    width: int
    height: int
    pixel_format: int    # fourcc, "JPEG"
    jpeg: bytes = field(repr=False)

    @classmethod
    def from_header(cls, header: PreviewHeader, jpeg: bytes) -> "PreviewFrame":
        return cls(header.preview_seq, header.timestamp, header.exposure, header.analogue_gain, header.width,
                   header.height, header.pixel_format, jpeg)

    def __repr__(self) -> str:
        return (f"PreviewFrame(preview_seq={self.preview_seq}, {self.width}x{self.height} "
                f"{fourcc_name(self.pixel_format)}, {len(self.jpeg)} bytes)")

    def to_bgr(self) -> ImageArray:
        """Decode to a (height, width, 3) uint8 array in OpenCV's BGR order."""

        cv2 = _opencv()

        if self.pixel_format != JPEG_FOURCC:
            raise UnsupportedFormatError(f"preview pixel format {fourcc_name(self.pixel_format)!r} isn't JPEG")

        decoded = cv2.imdecode(np.frombuffer(self.jpeg, dtype=np.uint8), cv2.IMREAD_COLOR)

        if decoded is None:
            raise UnsupportedFormatError(f"preview frame {self.preview_seq}: the JPEG couldn't be decoded")

        image: ImageArray = np.asarray(decoded, dtype=np.uint8)

        return image

    def to_rgb(self) -> ImageArray:
        """Decode to a (height, width, 3) uint8 array in RGB order."""

        image: ImageArray = np.ascontiguousarray(self.to_bgr()[:, :, ::-1])

        return image


def _opencv() -> ModuleType:

    try:
        import cv2
    except ImportError as exc:
        raise ImportError("decoding preview frames needs OpenCV (pip install opencv-python)") from exc

    return cv2


class _NewestFrame:
    """Posted to the dispatcher when a newer frame is waiting in the client's one-frame slot."""


_NEWEST = _NewestFrame()

# What the preview dispatcher thread handles, in the order the reader posted it.
PreviewItem = _NewestFrame | ConnectionEvent | ListenerError


class PreviewClient:
    """Receives preview frames. Only the newest frame is ever kept.

    Frames go to ``on_preview`` listeners if there are any, otherwise they wait for
    ``wait_for_preview()``. A frame that arrives while a listener is still busy with an
    earlier one replaces any frame already waiting, so a slow listener skips frames and is
    never handed an old one. Nothing is acknowledged: the server drops frames a slow client
    can't take, too.

    Any number of preview clients can run at once (up to the server's limit of 4), on any
    machines. They reconnect on their own, and stay connected while the camera is in capture
    mode, when no frames are sent.
    """

    def __init__(self, config: ConnectionConfig | None = None, *, client_id: int | None = None) -> None:

        self.config: ConnectionConfig = config if config is not None else ConnectionConfig()
        self.client_id: int = client_id if client_id is not None else new_client_id()

        # Listeners, and the thread that calls them.
        self._dispatcher: Dispatcher[PreviewItem] = Dispatcher("preview", self._route)
        self._errors: Listeners[ListenerError] = Listeners("error", None)
        self._previews: Listeners[PreviewFrame] = Listeners("preview", self._dispatcher.post)
        self._connections: Listeners[ConnectionEvent] = Listeners("connection", self._dispatcher.post)

        # The newest frame not yet handed on, guarded by _lock.
        self._lock = threading.Lock()
        self._latest: PreviewFrame | None = None

        # The newest frame waiting for wait_for_preview().
        self._pull: PullBuffer[PreviewFrame] = PullBuffer(maxlen=1)

        self._link = Link(name="preview", config=self.config, port=self.config.preview_port, role=Role.PREVIEW,
                          client_id=self.client_id, nodelay=False, serve=self._serve, on_state=self._link_state)

    # --- listeners ---

    def on_preview(self, listener: Callable[[PreviewFrame], object]) -> Subscription:
        """``listener(PreviewFrame)`` for the newest frame, whenever the previous call has returned."""

        return self._previews.add(listener)

    def on_connection(self, listener: Callable[[ConnectionEvent], object]) -> Subscription:
        return self._connections.add(listener)

    def on_error(self, listener: Callable[[ListenerError], object]) -> Subscription:
        return self._errors.add(listener)

    # --- lifecycle ---

    def start(self) -> "PreviewClient":
        self._dispatcher.start()
        self._link.start()

        return self

    def close(self) -> None:
        self._link.close()
        self._dispatcher.stop()

    def __enter__(self) -> "PreviewClient":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.close()

    @property
    def connected(self) -> bool:
        return self._link.connected

    def wait_connected(self, timeout: float | None = None) -> bool:
        return self._link.wait_connected(timeout)

    # --- blocking pull ---

    def wait_for_preview(self, timeout: float | None = None) -> PreviewFrame:
        """Return the newest frame not yet taken, waiting for one if there is none.

        Only available while no ``on_preview`` listener is registered. Raises
        ``client_api.TimeoutError`` on timeout, for example while the camera is in capture mode.
        """

        if self._previews:
            raise RuntimeError("wait_for_preview can't be used while on_preview listeners are registered")

        return self._pull.take(lambda frame: True, timeout)

    # --- internals ---

    def _link_state(self, state: ConnectionState, reason: str) -> None:
        self._dispatcher.post(ConnectionEvent("preview", state, reason))

    def _serve(self, sock: socket.socket, stop: threading.Event) -> None:

        while True:

            header = PreviewHeader.unpack(recv_exact(sock, PREVIEW_HEADER.size, stop))
            jpeg = recv_exact(sock, header.length, stop) if header.length else b""

            frame = PreviewFrame.from_header(header, jpeg)

            # Replace any frame still waiting; only tell the dispatcher if it hasn't been told yet.
            with self._lock:
                already_posted = self._latest is not None
                self._latest = frame

            if not already_posted:
                self._dispatcher.post(_NEWEST)

    def _route(self, item: PreviewItem) -> None:

        if isinstance(item, _NewestFrame):

            with self._lock:
                frame = self._latest
                self._latest = None

            if frame is not None and not self._previews.call(frame):
                self._pull.put(frame)

        elif isinstance(item, ConnectionEvent):
            self._connections.call(item)

        else:
            self._errors.call(item)
