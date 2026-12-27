"""Event types, typed listener lists, and the dispatcher thread that calls listeners."""

import logging
import threading
import time
from collections import deque
from collections.abc import Callable
from dataclasses import dataclass
from enum import StrEnum
from typing import Generic, Literal, TypeVar

from .errors import TimeoutError
from .protocol import MessageEvent, MessageHeader, MessageStatus

log = logging.getLogger("client_api")

T = TypeVar("T")

SocketName = Literal["control", "message", "data", "preview"]


class ConnectionState(StrEnum):
    CONNECTED = "connected"
    DISCONNECTED = "disconnected"
    RECONNECTING = "reconnecting"   # a connection attempt failed; another follows after a delay
    CLOSED = "closed"               # the client was closed, or reconnect is off and the connection ended


CONNECTED = ConnectionState.CONNECTED
DISCONNECTED = ConnectionState.DISCONNECTED
RECONNECTING = ConnectionState.RECONNECTING
CLOSED = ConnectionState.CLOSED


@dataclass(frozen=True)
class ConnectionEvent:
    socket: SocketName
    state: ConnectionState
    reason: str = ""     # why it disconnected or failed to connect; empty when there is no reason


@dataclass(frozen=True)
class Message:
    """One message from the message port."""

    text: str
    status: MessageStatus
    event: MessageEvent
    client_id: int
    request_id: int
    image_id: int
    frame_seq: int

    @classmethod
    def from_header(cls, header: MessageHeader, text: str) -> "Message":
        return cls(text, header.status, header.event, header.client_id, header.request_id, header.image_id,
                   header.frame_seq)

    @property
    def is_error(self) -> bool:
        return self.status == MessageStatus.ERROR

    @property
    def is_reply(self) -> bool:
        """True for a reply to a command (from any control client)."""

        return self.request_id != 0


@dataclass(frozen=True)
class ListenerError:
    """A listener raised. ``kind`` names the listener list ("message", "frame", ...)."""

    kind: str
    listener: Callable[..., object]
    exception: Exception


class Subscription:
    """Returned by every ``on_*()`` call; ``remove()`` unregisters the listener."""

    def __init__(self, remove: Callable[[], None]) -> None:
        self._remove: Callable[[], None] | None = remove

    def remove(self) -> None:
        if self._remove is not None:
            self._remove()
            self._remove = None


class Listeners(Generic[T]):
    """The listeners for one kind of event. Thread-safe.

    ``call`` runs every listener in order. A listener that raises is logged and passed to
    ``on_failure``; it never stops the others.
    """

    def __init__(self, kind: str, on_failure: Callable[[ListenerError], None] | None) -> None:
        self.kind = kind
        self._on_failure = on_failure

        self._lock = threading.Lock()
        self._items: list[Callable[[T], object]] = []

    def add(self, listener: Callable[[T], object]) -> Subscription:

        if not callable(listener):
            raise TypeError(f"listener must be callable, got {listener!r}")

        with self._lock:
            self._items.append(listener)

        return Subscription(lambda: self._discard(listener))

    def _discard(self, listener: Callable[[T], object]) -> None:
        with self._lock:
            if listener in self._items:
                self._items.remove(listener)

    def __bool__(self) -> bool:
        with self._lock:
            return bool(self._items)

    def call(self, item: T) -> bool:
        """Call every listener with ``item``. Returns False if there were none."""

        with self._lock:
            listeners = list(self._items)

        for listener in listeners:
            try:
                listener(item)
            except Exception as exc:
                log.exception("client_api: %s listener %r raised", self.kind, listener)
                if self._on_failure is not None:
                    self._on_failure(ListenerError(self.kind, listener, exc))

        return bool(listeners)


class Dispatcher(Generic[T]):
    """Hands posted items, in order, to ``route`` on a thread of its own.

    Items come from socket reader threads, so a slow listener delays later events but never
    a reader.
    """

    def __init__(self, name: str, route: Callable[[T], None]) -> None:
        self._name = name
        self._route = route

        self._cond = threading.Condition()
        self._items: deque[T] = deque()
        self._thread: threading.Thread | None = None
        self._stopping = False

    def post(self, item: T) -> None:
        with self._cond:
            self._items.append(item)
            self._cond.notify()

    def start(self) -> None:
        with self._cond:
            if self._thread is not None:
                return

            self._stopping = False
            self._thread = threading.Thread(target=self._run, name=f"client_api-{self._name}-dispatch",
                                            daemon=True)
            self._thread.start()

    def stop(self, timeout: float | None = None) -> None:
        """Stop after every item already posted has been handled."""

        with self._cond:
            self._stopping = True
            self._cond.notify()
            thread = self._thread

        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout)

    def _run(self) -> None:

        while True:

            with self._cond:
                while not self._items and not self._stopping:
                    self._cond.wait()
                if not self._items:
                    return
                item = self._items.popleft()

            try:
                self._route(item)
            except Exception:
                log.exception("client_api: error while dispatching %r", item)


class PullBuffer(Generic[T]):
    """Items waiting for a blocking ``wait_for_*`` call. Drops the oldest beyond ``maxlen``."""

    def __init__(self, maxlen: int | None = None) -> None:
        self._items: deque[T] = deque()
        self._maxlen = maxlen
        self._cond = threading.Condition()

        # Once set, raised by take() whenever no waiting item matches.
        self._failure: BaseException | None = None

    def put(self, item: T) -> None:
        with self._cond:
            self._items.append(item)

            if self._maxlen is not None and len(self._items) > self._maxlen:
                self._items.popleft()

            self._cond.notify_all()

    def fail(self, error: BaseException) -> None:
        """From now on, ``take`` raises ``error`` instead of waiting, once no waiting item matches."""

        with self._cond:
            self._failure = error
            self._cond.notify_all()

    def take(self, match: Callable[[T], bool], timeout: float | None = None) -> T:
        """Remove and return the oldest item for which ``match(item)`` is true."""

        deadline = None if timeout is None else time.monotonic() + timeout

        with self._cond:

            while True:

                for index, item in enumerate(self._items):
                    if match(item):
                        del self._items[index]
                        return item

                if self._failure is not None:
                    raise self._failure

                if deadline is None:
                    self._cond.wait()
                else:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise TimeoutError("timed out waiting")
                    self._cond.wait(remaining)

    def __len__(self) -> int:
        with self._cond:
            return len(self._items)
