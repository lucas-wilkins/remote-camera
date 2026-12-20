"""MessageClient: listens on the message port."""

import socket
import threading
from collections.abc import Callable

from .events import (ConnectionEvent, ConnectionState, Dispatcher, ListenerError, Listeners, Message, PullBuffer,
                     SocketName, Subscription)
from .protocol import MESSAGE_HEADER, MessageHeader, Role
from .transport import ConnectionConfig, Link, new_client_id, recv_exact

# What the message dispatcher thread handles, in the order the readers posted it.
MessageItem = Message | ConnectionEvent | ListenerError

# Internal hooks used by ControlClient, called on reader threads.
ReplyHook = Callable[[Message], None]
StateHook = Callable[[SocketName, ConnectionState], None]


class MessageClient:
    """Receives every message the server sends on the message port.

    Messages go to ``on_message`` listeners if there are any. With none registered they
    are kept for ``wait_for_message()``, up to ``buffer_size`` (the oldest are dropped).
    The server keeps no backlog: messages sent while this client is disconnected are gone.
    """

    def __init__(self, config: ConnectionConfig | None = None, *, client_id: int | None = None,
                 buffer_size: int = 1000) -> None:

        self.config: ConnectionConfig = config if config is not None else ConnectionConfig()
        self.client_id: int = client_id if client_id is not None else new_client_id()

        # Listeners, and the thread that calls them.
        self._dispatcher: Dispatcher[MessageItem] = Dispatcher("message", self._route)
        self._errors: Listeners[ListenerError] = Listeners("error", None)
        self._messages: Listeners[Message] = Listeners("message", self._dispatcher.post)
        self._connections: Listeners[ConnectionEvent] = Listeners("connection", self._dispatcher.post)

        # Messages waiting for wait_for_message().
        self._pull: PullBuffer[Message] = PullBuffer(maxlen=buffer_size)

        # Set by ControlClient.
        self._reply_hook: ReplyHook | None = None
        self._state_hooks: list[StateHook] = []

        self._link = Link(name="message", config=self.config, port=self.config.message_port,
                          role=Role.MESSAGE, client_id=self.client_id, nodelay=False,
                          serve=self._serve, on_state=self._link_state)

    # --- listeners ---

    def on_message(self, listener: Callable[[Message], object]) -> Subscription:
        """``listener(Message)`` for every message."""

        return self._messages.add(listener)

    def on_connection(self, listener: Callable[[ConnectionEvent], object]) -> Subscription:
        """``listener(ConnectionEvent)`` on connect, disconnect, failed attempts and close."""

        return self._connections.add(listener)

    def on_error(self, listener: Callable[[ListenerError], object]) -> Subscription:
        """``listener(ListenerError)`` when another listener raises."""

        return self._errors.add(listener)

    # --- lifecycle ---

    def start(self) -> "MessageClient":
        """Start connecting in the background. Returns at once."""

        self._dispatcher.start()
        self._link.start()

        return self

    def close(self) -> None:
        self._link.close()
        self._dispatcher.stop()

    def __enter__(self) -> "MessageClient":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.close()

    @property
    def connected(self) -> bool:
        return self._link.connected

    def wait_connected(self, timeout: float | None = None) -> bool:
        return self._link.wait_connected(timeout)

    # --- blocking pull ---

    def wait_for_message(self, timeout: float | None = None,
                         match: Callable[[Message], bool] | None = None) -> Message:
        """Return the oldest kept message (for which ``match(message)`` is true, if given).

        Only available while no ``on_message`` listener is registered, because messages
        then go to the listeners instead. Raises ``client_api.TimeoutError``.
        """

        if self._messages:
            raise RuntimeError("wait_for_message can't be used while on_message listeners are registered")

        return self._pull.take(lambda m: match is None or match(m), timeout)

    # --- internals ---

    def _link_state(self, state: ConnectionState, reason: str) -> None:
        self._dispatcher.post(ConnectionEvent("message", state, reason))

        for hook in list(self._state_hooks):
            hook("message", state)

    def _serve(self, sock: socket.socket, stop: threading.Event) -> None:

        while True:

            header = MessageHeader.unpack(recv_exact(sock, MESSAGE_HEADER.size, stop))
            body = recv_exact(sock, header.length, stop) if header.length else b""
            message = Message.from_header(header, body.decode("utf-8", errors="replace"))

            if self._reply_hook is not None:
                self._reply_hook(message)

            self._dispatcher.post(message)

    def _route(self, item: MessageItem) -> None:

        if isinstance(item, Message):
            if not self._messages.call(item):
                self._pull.put(item)

        elif isinstance(item, ConnectionEvent):
            self._connections.call(item)

        else:
            self._errors.call(item)
