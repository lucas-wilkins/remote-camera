"""Pieces shared by the control and data windows: the log view, the frame view, and the --host option."""

import argparse
import html

import numpy as np
import numpy.typing as npt
from PySide6.QtCore import Qt
from PySide6.QtGui import QFont, QImage, QPixmap, QResizeEvent
from PySide6.QtWidgets import QLabel, QSizePolicy, QTextEdit, QWidget

from client_api import ConnectionConfig, ConnectionEvent, ConnectionState, Message, MessageEvent, MessageStatus

# Most recent lines kept in a log view.
LOG_LINES = 10_000

# Longest side, in pixels, of a frame as displayed. Larger frames are shown at a reduced size.
DISPLAY_MAX = 1600

CLIENT_COLOUR = "#c0508a"
STATUS_COLOURS: dict[MessageStatus, str] = {
    MessageStatus.OK: "#2e7d32",
    MessageStatus.ERROR: "#c62828",
    MessageStatus.INFO: "#5e35b1",
}
CONNECTION_COLOURS: dict[ConnectionState, str] = {
    ConnectionState.CONNECTED: "#2e7d32",
    ConnectionState.DISCONNECTED: "#ef6c00",
    ConnectionState.RECONNECTING: "#9e9e9e",
    ConnectionState.CLOSED: "#616161",
}

# Events about one frame, which carry its image ID.
FRAME_EVENTS = frozenset({MessageEvent.FRAME_CAPTURED, MessageEvent.FRAME_DELIVERED, MessageEvent.FRAME_FAILED})

DisplayArray = npt.NDArray[np.uint8]


def parse_host(description: str) -> str:
    """The server's address from the command line, defaulting to the API's."""

    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--host", default=ConnectionConfig().host, help="the server's address")

    return str(parser.parse_args().host)


class LogView(QTextEdit):
    """A read-only, coloured log: lines from this program, from the server, and connection changes."""

    def __init__(self, parent: QWidget | None = None) -> None:
        super().__init__(parent)

        self.setReadOnly(True)
        self.setLineWrapMode(QTextEdit.LineWrapMode.NoWrap)
        self.document().setMaximumBlockCount(LOG_LINES)
        self.setFont(QFont("Monospace"))

    def client(self, text: str) -> None:
        self._append("CLIENT", text, CLIENT_COLOUR)

    def server(self, message: Message, own_client_id: int | None = None) -> None:
        """A message from the server, labelled with what it is: a reply, a frame event, or news."""

        if message.request_id != 0:
            whose = "" if message.client_id == own_client_id else f" to client 0x{message.client_id:016X}"
            label = f"{message.status.name} reply{whose} (request {message.request_id})"
        elif message.event in FRAME_EVENTS:
            label = f"{message.event.name} (image ID {message.image_id})"
        elif message.event != MessageEvent.NONE:
            label = message.event.name
        else:
            label = message.status.name

        self._append("SERVER", f"{label}: {message.text}", STATUS_COLOURS[message.status])

    def connection(self, event: ConnectionEvent) -> None:
        reason = f" ({event.reason})" if event.reason else ""

        self._append("LINK", f"{event.socket} {event.state.value}{reason}", CONNECTION_COLOURS[event.state])

    def _append(self, source: str, text: str, colour: str) -> None:
        body = html.escape(text).replace("\n", "<br>")

        self.append(f'<span style="color: {colour};">[{source}] {body}</span>')


class ImageView(QLabel):
    """Shows one image, scaled to fit the widget and keeping its shape."""

    def __init__(self, parent: QWidget | None = None) -> None:
        super().__init__(parent)

        self._pixmap: QPixmap | None = None

        self.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.setMinimumSize(320, 240)
        self.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Expanding)
        self.setStyleSheet("background-color: #202020; color: #e0e0e0;")

    def show_image(self, image: QImage) -> None:
        self._pixmap = QPixmap.fromImage(image)
        self._rescale()

    def show_text(self, text: str) -> None:
        self._pixmap = None
        self.setPixmap(QPixmap())
        self.setText(text)

    def resizeEvent(self, event: QResizeEvent) -> None:
        super().resizeEvent(event)
        self._rescale()

    def _rescale(self) -> None:

        if self._pixmap is None:
            return

        scaled = self._pixmap.scaled(self.size(), Qt.AspectRatioMode.KeepAspectRatio,
                                     Qt.TransformationMode.SmoothTransformation)
        self.setPixmap(scaled)


def display_array(sensor: npt.NDArray[np.uint16], bit_depth: int, stretch: bool,
                  max_size: int = DISPLAY_MAX) -> DisplayArray:
    """Raw sensor values as an 8-bit grey image for display.

    Each 2x2 Bayer cell is averaged, so the colour mosaic doesn't show as a pattern, and the result is
    thinned to at most ``max_size`` pixels on its longer side. Without ``stretch``, black to white is the
    sensor's full range, so the brightness on screen reflects the exposure; with it, the darkest and
    brightest 0.5% set the range, which shows detail in dim images.
    """

    rows, columns = sensor.shape[0] // 2, sensor.shape[1] // 2
    cells = sensor[:rows * 2, :columns * 2].reshape(rows, 2, columns, 2).mean(axis=(1, 3), dtype=np.float32)

    step = max(1, -(-max(rows, columns) // max_size))
    small = cells[::step, ::step]

    if stretch:
        low, high = (float(value) for value in np.percentile(small, (0.5, 99.5)))
    else:
        low, high = 0.0, float((1 << bit_depth) - 1)

    if high <= low:
        high = low + 1.0

    scaled = np.clip((small - low) * (255.0 / (high - low)), 0.0, 255.0)

    return np.ascontiguousarray(scaled.astype(np.uint8))


def to_qimage(grey: DisplayArray) -> QImage:
    """An 8-bit grey array as a QImage that owns its own copy of the pixels."""

    height, width = grey.shape

    return QImage(grey.data, width, height, width, QImage.Format.Format_Grayscale8).copy()
