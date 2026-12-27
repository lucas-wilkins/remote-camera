"""Qt signals for the API's events, so that GUI handlers run on the GUI thread.

The API calls its listeners on a dispatcher thread of its own, and Qt widgets may only be touched from
the GUI thread. The classes here subscribe to a client and re-emit each event as a Qt signal on the
thread the object was created on, which should be the GUI thread:

    cam = RemoteCamera(config)
    signals = CameraSignals(cam)                 # create on the GUI thread
    signals.data.frame.connect(show_frame)       # show_frame(frame) runs on the GUI thread
    signals.control.message.connect(log_message)
    cam.start()
    ...
    signals.close()                              # stops relaying, then closes the clients

**Back-pressure is kept.** For each frame, the API's dispatcher waits until the GUI thread has emitted
it and every connected handler has returned. A busy GUI therefore fills the DataClient's queue, and the
DataClient stops acknowledging, so the server holds the frames instead of Qt's event queue growing
without limit. Other events don't wait.

**Close through the adapter.** Call ``close()`` on the signals object, not on the client directly, from
the GUI thread: the dispatcher may be waiting for the GUI thread, and closing the client alone would wait
for the dispatcher. Frames the client still hands out after ``close()`` are not emitted.

**Preview frames never wait.** ``PreviewSignals`` keeps only the newest preview frame: while the GUI thread
is busy, a newer frame replaces the one waiting, and the API is never held up by the GUI.

This is the only module in the client package that imports PySide6.
"""

import threading
from dataclasses import dataclass

from PySide6.QtCore import QObject, Qt, Signal, Slot

from .camera import RemoteCamera
from .control import ControlClient
from .data import DataClient
from .events import ConnectionEvent, ListenerError, Message, Subscription
from .frame import Frame, FrameFailed
from .messages import MessageClient
from .preview import PreviewClient, PreviewFrame

# How often a dispatcher waiting for the GUI thread checks whether the adapter has been closed.
CLOSE_POLL_S = 0.1

Relayed = Message | Frame | FrameFailed | PreviewFrame | ConnectionEvent | ListenerError


@dataclass(frozen=True)
class _Delivery:
    """An event on its way to the GUI thread; ``handled`` is set once it has been emitted there, if given."""

    item: Relayed
    handled: threading.Event | None


class _Relay(QObject):
    """Moves events from the API's dispatcher thread to this object's thread, and emits them there."""

    _incoming = Signal(object)

    def __init__(self, parent: QObject | None = None) -> None:
        super().__init__(parent)

        self._closed = threading.Event()
        self._subscriptions: list[Subscription] = []

        # Queued, so _deliver always runs on this object's thread, whichever thread emits.
        self._incoming.connect(self._deliver, Qt.ConnectionType.QueuedConnection)

    def close(self) -> None:
        """Stop relaying: remove the subscriptions, and release a dispatcher waiting for the GUI thread."""

        self._closed.set()

        for subscription in self._subscriptions:
            subscription.remove()

        self._subscriptions.clear()

    @property
    def closed(self) -> bool:
        return self._closed.is_set()

    def _subscribe(self, subscription: Subscription) -> None:
        self._subscriptions.append(subscription)

    def _relay(self, item: Relayed) -> None:
        """Runs on the dispatcher thread: pass the event on, without waiting."""

        if self._closed.is_set():
            return

        self._incoming.emit(_Delivery(item, None))

    def _relay_and_wait(self, item: Relayed) -> None:
        """Runs on the dispatcher thread: pass the event on, then wait until the GUI thread has emitted it."""

        if self._closed.is_set():
            return

        handled = threading.Event()
        self._incoming.emit(_Delivery(item, handled))

        while not handled.wait(CLOSE_POLL_S):
            if self._closed.is_set():
                return

    @Slot(object)
    def _deliver(self, delivery: _Delivery) -> None:
        """Runs on this object's thread: emit the matching public signal."""

        try:
            if not self._closed.is_set():
                self._emit(delivery.item)

        finally:
            if delivery.handled is not None:
                delivery.handled.set()

    def _emit(self, item: Relayed) -> None:
        raise NotImplementedError


class MessageSignals(_Relay):
    """Qt signals for a MessageClient's or ControlClient's events."""

    message = Signal(Message)
    connection = Signal(ConnectionEvent)
    listener_error = Signal(ListenerError)

    def __init__(self, client: MessageClient | ControlClient, parent: QObject | None = None) -> None:
        super().__init__(parent)

        self.client: MessageClient | ControlClient = client

        self._subscribe(client.on_message(self._relay))
        self._subscribe(client.on_connection(self._relay))
        self._subscribe(client.on_error(self._relay))

    def close(self) -> None:
        """Stop relaying, then close the client."""

        super().close()

        self.client.close()

    def _emit(self, item: Relayed) -> None:

        if isinstance(item, Message):
            self.message.emit(item)
        elif isinstance(item, ConnectionEvent):
            self.connection.emit(item)
        elif isinstance(item, ListenerError):
            self.listener_error.emit(item)


class DataSignals(_Relay):
    """Qt signals for a DataClient's events. Each frame waits for the GUI thread (see the module notes)."""

    frame = Signal(Frame)
    frame_failed = Signal(FrameFailed)
    connection = Signal(ConnectionEvent)
    listener_error = Signal(ListenerError)

    def __init__(self, client: DataClient, parent: QObject | None = None) -> None:
        super().__init__(parent)

        self.client: DataClient = client

        self._subscribe(client.on_frame(self._relay_and_wait))
        self._subscribe(client.on_frame_failed(self._relay))
        self._subscribe(client.on_connection(self._relay))
        self._subscribe(client.on_error(self._relay))

    def close(self) -> None:
        """Stop relaying, then close the client."""

        super().close()

        self.client.close()

    def _emit(self, item: Relayed) -> None:

        if isinstance(item, Frame):
            self.frame.emit(item)
        elif isinstance(item, FrameFailed):
            self.frame_failed.emit(item)
        elif isinstance(item, ConnectionEvent):
            self.connection.emit(item)
        elif isinstance(item, ListenerError):
            self.listener_error.emit(item)


class PreviewSignals(_Relay):
    """Qt signals for a PreviewClient's events. Only the newest preview frame is emitted (see the module notes)."""

    preview = Signal(PreviewFrame)
    connection = Signal(ConnectionEvent)
    listener_error = Signal(ListenerError)

    def __init__(self, client: PreviewClient, parent: QObject | None = None) -> None:
        super().__init__(parent)

        self.client: PreviewClient = client

        # The newest frame not yet emitted, and whether a delivery for it is on its way to the GUI thread.
        self._lock = threading.Lock()
        self._latest: PreviewFrame | None = None

        self._subscribe(client.on_preview(self._relay_newest))
        self._subscribe(client.on_connection(self._relay))
        self._subscribe(client.on_error(self._relay))

    def close(self) -> None:
        """Stop relaying, then close the client."""

        super().close()

        self.client.close()

    def _relay_newest(self, frame: PreviewFrame) -> None:
        """Runs on the dispatcher thread: replace the waiting frame; post a delivery only if none is on its way."""

        with self._lock:
            already_posted = self._latest is not None
            self._latest = frame

        if not already_posted:
            self._relay(frame)

    def _emit(self, item: Relayed) -> None:

        if isinstance(item, PreviewFrame):

            # Emit whatever is newest now, which may be newer than the frame this delivery was posted for.
            with self._lock:
                frame = self._latest
                self._latest = None

            if frame is not None:
                self.preview.emit(frame)

        elif isinstance(item, ConnectionEvent):
            self.connection.emit(item)
        elif isinstance(item, ListenerError):
            self.listener_error.emit(item)


class CameraSignals(QObject):
    """Qt signals for a RemoteCamera: ``control`` for its ControlClient, ``data`` for its DataClient."""

    def __init__(self, camera: RemoteCamera, parent: QObject | None = None) -> None:
        super().__init__(parent)

        self.camera: RemoteCamera = camera

        self.control: MessageSignals = MessageSignals(camera.control, self)
        self.data: DataSignals = DataSignals(camera.data, self)

    def close(self) -> None:
        """Stop relaying, then close both clients."""

        self.control.close()
        self.data.close()
