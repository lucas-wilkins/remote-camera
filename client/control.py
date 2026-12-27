"""ControlClient: sends commands, and receives their replies on its own message connection."""

import secrets
import socket
import threading
import time
from collections.abc import Callable
from concurrent.futures import Future

from .errors import CommandError, NotConnectedError, ProtocolError, ReplacedError
from .events import ConnectionEvent, ConnectionState, ListenerError, Message, SocketName, Subscription
from .messages import MessageClient
from .protocol import (GOODBYE, MAX_UINT32, ControlType, Goodbye, GoodbyeReason, MessageStatus, Role,
                       capture_payload, encode_control, exposure_payload, gain_payload)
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

    If another control client takes over the control port, the server says so, and this
    client stops for good instead of reconnecting and taking the port back: both sockets
    close (a CLOSED event whose reason names the new client), and every command from then
    on, or still waiting for its reply, raises ``ReplacedError``.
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

        # Set once another control client has replaced this one; empty until then.
        self._replaced_reason = ""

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

    @property
    def replaced(self) -> bool:
        """True once another control client has taken over the control port; this one has stopped."""

        return bool(self._replaced_reason)

    def wait_connected(self, timeout: float | None = None) -> bool:
        """Wait until both sockets are connected. Returns False on timeout."""

        deadline = None if timeout is None else time.monotonic() + timeout

        # One socket may drop again while waiting for the other, so wait until both are up at once.
        while True:

            for link in self._links.values():
                remaining = None if deadline is None else max(0.0, deadline - time.monotonic())
                if not link.wait_connected(remaining):
                    return False

            if self.connected:
                return True

            if self._replaced_reason:
                return False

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

    def preview_start(self) -> CommandHandle:
        """Switch the camera to preview mode (protocol.md §7.2).

        The reply comes once the preview is running. It is an ERROR while raw frames are still
        waiting to be delivered, or with no camera. Captures are refused until ``preview_stop()``.
        """

        return self._command(ControlType.PREVIEW_START, b"")

    def preview_stop(self) -> CommandHandle:
        """Switch the camera back to capture mode. The reply comes once it is open for captures."""

        return self._command(ControlType.PREVIEW_STOP, b"")

    def _command(self, command: ControlType, payload: bytes, image_id: int | None = None) -> CommandHandle:

        if self._replaced_reason:
            raise ReplacedError(self._replaced_reason)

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

            if handle.done():
                continue

            text = f"no reply to request {handle.request_id}: {reason}"

            if self._replaced_reason:
                handle.set_exception(ReplacedError(f"{text} ({self._replaced_reason})"))
            else:
                handle.set_exception(NotConnectedError(text))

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
        """Reads the control socket, which only ever carries a Goodbye (protocol.md §3.5); otherwise
        reading just detects it closing."""

        received = b""

        while True:

            try:
                data = sock.recv(64)
            except socket.timeout:
                if stop.is_set():
                    raise Stopped() from None
                continue

            if not data:
                raise ConnectionError("connection closed by the server")

            received += data

            if len(received) < GOODBYE.size:
                continue

            if len(received) > GOODBYE.size:
                raise ProtocolError("server sent unexpected data on the control socket")

            self._goodbye(Goodbye.unpack(received))

            raise Stopped()

    def _goodbye(self, goodbye: Goodbye) -> None:
        """Runs on the control reader thread: stop both sockets for good."""

        if goodbye.reason == GoodbyeReason.REPLACED:
            self._replaced_reason = f"replaced by control client 0x{goodbye.by_client_id:016X}"

        # The reason is set before either link stops, so the commands they fail see it.
        self._messages._link.retire(self._replaced_reason)
        self._control.retire(self._replaced_reason)
