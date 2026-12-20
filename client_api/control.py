"""ControlClient: sends commands, and receives their replies on its own message connection."""

import secrets
import socket
import threading
import time
from collections.abc import Callable
from concurrent.futures import Future

from .errors import CommandError, NotConnectedError, ProtocolError
from .events import ConnectionEvent, ConnectionState, ListenerError, Message, SocketName, Subscription
from .messages import MessageClient
from .protocol import (MAX_UINT32, ControlType, MessageStatus, Role, capture_payload, encode_control,
                       exposure_payload, gain_payload)
from .transport import ConnectionConfig, Link, Stopped, new_client_id


class CommandHandle(Future[Message]):
    """A command in progress; behaves like ``concurrent.futures.Future``.

    ``result()`` gives the server's reply. An ERROR reply raises ``CommandError``; losing
    the connection before the reply raises ``NotConnectedError``. Callbacks added with
    ``add_done_callback`` run on the API's reader thread.
    """

    def __init__(self, request_id: int, command: ControlType, image_id: int | None = None) -> None:
        super().__init__()

        self.request_id: int = request_id
        self.command: ControlType = command
        self.image_id: int | None = image_id    # set for CAPTURE only


class ControlClient:
    """Sends commands on the control port.

    It owns a control connection and a message connection with the same ``client_id``,
    and keeps them connected together: if either drops, the other is dropped too and both
    reconnect. Every message on its message connection goes to ``on_message`` listeners
    (or ``wait_for_message``), as for ``MessageClient``.

    Commands are never queued or resent: they raise ``NotConnectedError`` when either
    socket is down, and fail with it if the connection drops before the reply arrives.
    """

    def __init__(self, config: ConnectionConfig | None = None, *, client_id: int | None = None) -> None:

        self.config: ConnectionConfig = config if config is not None else ConnectionConfig()
        self.client_id: int = client_id if client_id is not None else new_client_id()

        # The message connection: replies arrive here, and its dispatcher calls our listeners.
        self._messages = MessageClient(self.config, client_id=self.client_id)
        self._messages._reply_hook = self._on_wire_message
        self._messages._state_hooks.append(self._link_changed)

        self._control = Link(name="control", config=self.config, port=self.config.control_port,
                             role=Role.CONTROL, client_id=self.client_id, nodelay=True,
                             serve=self._serve_control, on_state=self._control_state)
        self._links: dict[SocketName, Link] = {"control": self._control, "message": self._messages._link}

        # Commands waiting for their reply, by request_id.
        self._lock = threading.Lock()
        self._pending: dict[int, CommandHandle] = {}
        self._last_request_id = 0

        # Link name -> the connection generation this client dropped on purpose.
        self._caused_by_us: dict[SocketName, int] = {}

    # --- listeners ---

    def on_message(self, listener: Callable[[Message], object]) -> Subscription:
        return self._messages.on_message(listener)

    def on_connection(self, listener: Callable[[ConnectionEvent], object]) -> Subscription:
        """Connection events for both sockets; ``event.socket`` is "control" or "message"."""

        return self._messages.on_connection(listener)

    def on_error(self, listener: Callable[[ListenerError], object]) -> Subscription:
        return self._messages.on_error(listener)

    def wait_for_message(self, timeout: float | None = None,
                         match: Callable[[Message], bool] | None = None) -> Message:
        return self._messages.wait_for_message(timeout, match)

    # --- lifecycle ---

    def start(self) -> "ControlClient":
        self._messages.start()
        self._control.start()

        return self

    def close(self) -> None:
        self._control.close()
        self._messages.close()

        self._fail_pending("client closed")

    def __enter__(self) -> "ControlClient":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.close()

    @property
    def connected(self) -> bool:
        return self._control.connected and self._messages.connected

    def wait_connected(self, timeout: float | None = None) -> bool:
        """Wait until both sockets are connected. Returns False on timeout."""

        deadline = None if timeout is None else time.monotonic() + timeout

        for link in self._links.values():
            remaining = None if deadline is None else max(0.0, deadline - time.monotonic())
            if not link.wait_connected(remaining):
                return False

        return self.connected

    # --- commands ---

    def status(self) -> CommandHandle:
        return self._command(ControlType.STATUS, b"")

    def set_exposure(self, exposure_us: int) -> CommandHandle:
        """Exposure time in microseconds, for later captures."""

        return self._command(ControlType.SET_EXPOSURE, exposure_payload(exposure_us))

    def set_gain(self, gain: float) -> CommandHandle:
        """Analogue gain, for later captures."""

        return self._command(ControlType.SET_GAIN, gain_payload(gain))

    def capture(self, image_id: int | None = None) -> CommandHandle:
        """Ask for one frame. ``image_id`` is your own label (random 64-bit if not given).

        The server never checks it, so repeats are allowed. The reply only says whether the
        capture was accepted; the frame itself arrives on the data port.
        """

        label = image_id if image_id is not None else secrets.randbits(64)

        return self._command(ControlType.CAPTURE, capture_payload(label), label)

    def _command(self, command: ControlType, payload: bytes, image_id: int | None = None) -> CommandHandle:

        if not self.connected:
            raise NotConnectedError("control client is not connected")

        # Register the handle before sending, so the reply can't arrive before it.
        with self._lock:
            self._last_request_id = self._last_request_id % MAX_UINT32 + 1
            handle = CommandHandle(self._last_request_id, command, image_id)
            self._pending[handle.request_id] = handle

        try:
            self._control.send(encode_control(command, handle.request_id, payload))
        except BaseException:
            with self._lock:
                self._pending.pop(handle.request_id, None)
            raise

        return handle

    # --- internals ---

    def _on_wire_message(self, message: Message) -> None:
        """Runs on the message reader thread: complete the matching command, if it is ours."""

        if message.request_id == 0 or message.client_id != self.client_id:
            return

        with self._lock:
            handle = self._pending.pop(message.request_id, None)

        if handle is None:
            return

        if message.status == MessageStatus.ERROR:
            handle.set_exception(CommandError(message))
        else:
            handle.set_result(message)

    def _fail_pending(self, reason: str) -> None:

        with self._lock:
            pending = list(self._pending.values())
            self._pending.clear()

        for handle in pending:
            if not handle.done():
                handle.set_exception(NotConnectedError(f"no reply to request {handle.request_id}: {reason}"))

    def _control_state(self, state: ConnectionState, reason: str) -> None:
        self._messages._dispatcher.post(ConnectionEvent("control", state, reason))
        self._link_changed("control", state)

    def _link_changed(self, which: SocketName, state: ConnectionState) -> None:

        if state == ConnectionState.CONNECTED:
            return

        # Replies arrive on the message socket, so a command is unanswerable once either
        # socket has gone.
        self._fail_pending(f"{which} connection {state}")

        if state != ConnectionState.DISCONNECTED:
            return

        ended = self._links[which].generation
        with self._lock:
            if self._caused_by_us.get(which) == ended:
                # We dropped this one because the other went; don't bounce it back.
                del self._caused_by_us[which]
                return

        # Drop the other socket too, so both reconnect together. Only its current
        # connection is dropped, and that drop is remembered so it doesn't echo back.
        other_name: SocketName = "message" if which == "control" else "control"
        other = self._links[other_name]
        generation = other.generation

        with self._lock:
            self._caused_by_us[other_name] = generation

        if not other.drop(generation):
            with self._lock:
                if self._caused_by_us.get(other_name) == generation:
                    del self._caused_by_us[other_name]

    def _serve_control(self, sock: socket.socket, stop: threading.Event) -> None:
        """The server sends nothing on the control socket; reading only detects it closing."""

        while True:

            try:
                data = sock.recv(64)
            except socket.timeout:
                if stop.is_set():
                    raise Stopped() from None
                continue

            if not data:
                raise ConnectionError("connection closed by the server")

            raise ProtocolError("server sent unexpected data on the control socket")
