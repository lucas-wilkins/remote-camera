"""Sockets: connecting with the handshake, exact reads, keepalive, and the reconnect loop."""

import logging
import secrets
import socket
import threading
from collections.abc import Callable
from dataclasses import dataclass

from .errors import NotConnectedError, ProtocolError
from .events import ConnectionState, SocketName
from .protocol import HELLO, Role, check_server_hello, encode_hello

log = logging.getLogger("client_api")

# Reads wake up this often to check whether their connection is being stopped.
POLL_INTERVAL = 0.2

# A reader: reads from the socket until the connection fails. The event is set when the
# connection is being dropped or the link closed.
Serve = Callable[[socket.socket, threading.Event], None]

# Called on every connection state change, with a reason ("" when there is none).
StateCallback = Callable[[ConnectionState, str], None]


@dataclass
class ConnectionConfig:
    host: str = "192.168.1.9"
    control_port: int = 10001
    message_port: int = 10002
    data_port: int = 10003
    preview_port: int = 10004
    reconnect: bool = True
    backoff: tuple[float, float] = (0.5, 10.0)   # first and maximum retry delay, in seconds
    connect_timeout: float = 5.0                 # for connecting and for the handshake


def new_client_id() -> int:
    """A random non-zero 64-bit client_id."""

    while True:
        value = secrets.randbits(64)
        if value:
            return value


class Stopped(Exception):
    """Raised inside a reader when its connection is being dropped or the client is closing."""


def set_keepalive(sock: socket.socket, idle: int = 5, interval: int = 2, count: int = 3) -> None:
    """TCP keepalive as protocol.md §8 asks: a dead peer is noticed after about 11 s."""

    sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)

    # Per-socket timings, where the platform has the options.
    options = [("TCP_KEEPIDLE", idle), ("TCP_KEEPINTVL", interval), ("TCP_KEEPCNT", count)]
    applied = False

    for name, value in options:
        option = getattr(socket, name, None)
        if option is None:
            continue

        try:
            sock.setsockopt(socket.IPPROTO_TCP, option, value)
            applied = True
        except OSError:
            pass

    # Older Windows: the same timings through an ioctl.
    ioctl_code = getattr(socket, "SIO_KEEPALIVE_VALS", None)
    if not applied and ioctl_code is not None:
        sock.ioctl(ioctl_code, (1, idle * 1000, interval * 1000))


def recv_exact(sock: socket.socket, n: int, stop: threading.Event | None = None) -> bytes:
    """Read exactly ``n`` bytes.

    With ``stop``, socket timeouts are only wake-ups to check it, and ``Stopped`` is raised
    once it is set. Without it, a timeout propagates as ``socket.timeout``.
    """

    buf = bytearray(n)
    view = memoryview(buf)
    pos = 0

    while pos < n:

        try:
            received = sock.recv_into(view[pos:], n - pos)
        except socket.timeout:
            if stop is None:
                raise
            if stop.is_set():
                raise Stopped() from None
            continue

        if received == 0:
            raise ConnectionError("connection closed by the server")

        pos += received

    return bytes(buf)


def open_connection(host: str, port: int, role: Role, client_id: int, timeout: float, nodelay: bool,
                    stop: threading.Event | None = None) -> socket.socket:
    """Connect, set socket options, and do the handshake. Returns the connected socket."""

    sock = socket.create_connection((host, port), timeout=timeout)

    try:
        set_keepalive(sock)
        if nodelay:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        sock.sendall(encode_hello(role, client_id))
        try:
            reply = recv_exact(sock, HELLO.size)
        except socket.timeout:
            raise ConnectionError("timed out waiting for the server's Hello") from None
        check_server_hello(reply, role)

        if stop is not None and stop.is_set():
            raise Stopped()

        sock.settimeout(POLL_INTERVAL)
        return sock

    except BaseException:
        close_quietly(sock)
        raise


def close_quietly(sock: socket.socket) -> None:

    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass

    try:
        sock.close()
    except OSError:
        pass


class Backoff:

    def __init__(self, first: float, maximum: float) -> None:
        self._first = first
        self._maximum = maximum
        self._next = first

    def next(self) -> float:
        delay = self._next
        self._next = min(self._next * 2, self._maximum)

        return delay

    def reset(self) -> None:
        self._next = self._first


def describe(exc: BaseException) -> str:
    text = str(exc)

    return f"{type(exc).__name__}: {text}" if text else type(exc).__name__


class Link:
    """One socket to one server port, kept connected by a background thread.

    ``serve(sock, stop)`` is called after each successful handshake and reads until the
    connection fails. ``stop`` is set when this connection is dropped or the link closed;
    readers check it whenever a socket timeout wakes them, because shutting a socket down
    from another thread does not wake a waiting reader on every platform (Windows).
    ``on_state(state, reason)`` is called on every state change.
    """

    def __init__(self, *, name: SocketName, config: ConnectionConfig, port: int, role: Role, client_id: int,
                 nodelay: bool, serve: Serve, on_state: StateCallback) -> None:

        self.name: SocketName = name
        self._config = config
        self._port = port
        self._role = role
        self._client_id = client_id
        self._nodelay = nodelay
        self._serve = serve
        self._on_state = on_state

        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

        # The current connection, guarded by _lock.
        self._lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._conn_stop: threading.Event | None = None
        self._generation = 0
        self._connected = threading.Event()

        self._send_lock = threading.Lock()

        # Why the link stopped, when it stopped itself (retire()); reported with CLOSED.
        self._closed_reason = ""

    @property
    def generation(self) -> int:
        """Counts successful connections. During a DISCONNECTED callback it is still the
        number of the connection that just ended."""

        return self._generation

    @property
    def connected(self) -> bool:
        return self._connected.is_set()

    def wait_connected(self, timeout: float | None = None) -> bool:
        return self._connected.wait(timeout)

    def start(self) -> None:
        if self._thread is None:
            self._thread = threading.Thread(target=self._run, name=f"client_api-{self.name}-link", daemon=True)
            self._thread.start()

    def close(self, timeout: float | None = None) -> None:
        self._stop.set()
        self.drop()

        thread = self._thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout)

    def retire(self, reason: str) -> None:
        """Stop for good without waiting, from any thread: end the current connection and never
        reconnect. ``reason`` goes with the CLOSED event."""

        self._closed_reason = reason
        self._stop.set()
        self.drop()

    def drop(self, generation: int | None = None) -> bool:
        """End the current connection, if any (and only if it is ``generation``, when given).

        The link reconnects unless it is closing. Returns True if a connection was ended.
        """

        with self._lock:
            sock = self._sock
            conn_stop = self._conn_stop

            if sock is None or conn_stop is None:
                return False
            if generation is not None and generation != self._generation:
                return False

            conn_stop.set()

        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

        return True

    def send(self, data: bytes) -> None:

        with self._send_lock:

            with self._lock:
                sock = self._sock

            if sock is None or not self._connected.is_set():
                raise NotConnectedError(f"{self.name} socket is not connected")

            try:
                sock.sendall(data)
            except OSError as exc:
                self.drop()
                raise NotConnectedError(f"{self.name} socket failed: {exc}") from exc

    def _state(self, state: ConnectionState, reason: str = "") -> None:
        try:
            self._on_state(state, reason)
        except Exception:
            log.exception("client_api: state callback failed")

    def _run(self) -> None:

        backoff = Backoff(*self._config.backoff)

        while not self._stop.is_set():

            # Connect and handshake; on failure, wait and try again.
            try:
                sock = open_connection(self._config.host, self._port, self._role, self._client_id,
                                       self._config.connect_timeout, self._nodelay, self._stop)
            except Stopped:
                break
            except (OSError, ProtocolError) as exc:
                self._state(ConnectionState.RECONNECTING, describe(exc))
                if not self._config.reconnect or self._stop.wait(backoff.next()):
                    break
                continue

            # Make it the current connection.
            conn_stop = threading.Event()
            with self._lock:
                if self._stop.is_set():
                    close_quietly(sock)
                    break
                self._sock = sock
                self._conn_stop = conn_stop
                self._generation += 1

            backoff.reset()
            self._connected.set()
            self._state(ConnectionState.CONNECTED)

            # Read until the connection fails or is dropped.
            reason = ""
            try:
                self._serve(sock, conn_stop)
            except Stopped:
                reason = "dropped by the client"
            except (OSError, ProtocolError) as exc:
                reason = describe(exc)
            except Exception as exc:
                log.exception("client_api: %s reader failed", self.name)
                reason = f"internal error: {describe(exc)}"
            finally:
                self._connected.clear()
                with self._lock:
                    self._sock = None
                    self._conn_stop = None
                close_quietly(sock)

            if self._stop.is_set():
                break

            self._state(ConnectionState.DISCONNECTED, reason)
            if not self._config.reconnect or self._stop.wait(backoff.next()):
                break

        self._connected.clear()
        self._state(ConnectionState.CLOSED, self._closed_reason)
