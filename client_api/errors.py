"""Exceptions raised by the client API."""

import builtins
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from .events import Message
    from .frame import FrameFailed


class RemoteCameraError(Exception):
    """Base class for every error the API raises."""


class NotConnectedError(RemoteCameraError, ConnectionError):
    """The socket a call needs is not connected, or it dropped before the call completed."""


class ReplacedError(NotConnectedError):
    """Another client took over the control or data port, so this one has stopped for good.

    For a ControlClient, raised by commands after that, and by any command still waiting for its
    reply. For a DataClient, raised by ``wait_for_frame`` once the frames already received have
    been handed out.
    """


class ProtocolError(RemoteCameraError):
    """The server sent something that breaks the protocol (bad magic, version, role, value or length).

    The connection it happened on is dropped and reconnected.
    """


class CommandError(RemoteCameraError):
    """The server answered a command with an ERROR reply. ``message`` holds that reply."""

    def __init__(self, message: "Message") -> None:
        self.message = message
        super().__init__(message.text)


class TimeoutError(RemoteCameraError, builtins.TimeoutError):  # noqa: A001 - deliberately mirrors the builtin
    """A blocking call ran out of time."""


class FrameFailedError(RemoteCameraError):
    """``wait_for_frame`` found that the camera failed the frame. ``failure`` is the FrameFailed event."""

    def __init__(self, failure: "FrameFailed") -> None:
        self.failure = failure
        super().__init__(
            f"frame image_id={failure.image_id} frame_seq={failure.frame_seq} failed: {failure.status_name}"
        )


class UnsupportedFormatError(RemoteCameraError, ValueError):
    """The frame's pixel format can't be unpacked by this API."""
