"""Python API for the remote camera server (wire protocol v1, docs/protocol.md)."""

from .camera import RemoteCamera
from .control import CommandHandle, ControlClient
from .data import DataClient
from .errors import (CommandError, FrameFailedError, NotConnectedError, ProtocolError, RemoteCameraError,
                     ReplacedError, TimeoutError, UnsupportedFormatError)
from .events import (CLOSED, CONNECTED, DISCONNECTED, RECONNECTING, ConnectionEvent, ConnectionState, ListenerError,
                     Message, SocketName, Subscription)
from .frame import Frame, FrameFailed
from .messages import MessageClient
from .protocol import FrameStatus, MessageEvent, MessageStatus, parse_status_text
from .transport import ConnectionConfig

__all__ = [
    "RemoteCamera", "ControlClient", "DataClient", "MessageClient", "CommandHandle", "ConnectionConfig",
    "Frame", "FrameFailed", "Message", "ConnectionEvent", "ConnectionState", "SocketName", "ListenerError", "Subscription",
    "FrameStatus", "MessageEvent", "MessageStatus", "parse_status_text",
    "CONNECTED", "DISCONNECTED", "RECONNECTING", "CLOSED",
    "RemoteCameraError", "NotConnectedError", "ReplacedError", "ProtocolError", "CommandError", "TimeoutError",
    "FrameFailedError", "UnsupportedFormatError",
]
