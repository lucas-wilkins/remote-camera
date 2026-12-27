"""The preview window: the camera's live view, for pointing and focusing.

Run with ``python -m gui.preview_window [--host ADDRESS]``, from the repository root, on any machine. Frames
arrive only while the camera is in preview mode: start it with Start preview in the control window.
"""

import sys
import time
from collections import deque

from PySide6.QtGui import QCloseEvent, QImage
from PySide6.QtWidgets import QApplication, QHBoxLayout, QLabel, QLineEdit, QPushButton, QVBoxLayout, QWidget

from client_api import ConnectionConfig, ConnectionEvent, ListenerError, PreviewClient, PreviewFrame
from client_api.qt import PreviewSignals

from .common import ImageView, parse_host

# The frame rate shown is over the frames displayed in about this many seconds.
FPS_WINDOW_S = 1.0

WAITING_TEXT = "Waiting for preview frames (Start preview in the control window)"


class PreviewWindow(QWidget):
    """The newest preview frame, scaled to fit, with the frame rate and the exposure and gain it was taken with."""

    def __init__(self, host: str, parent: QWidget | None = None) -> None:
        super().__init__(parent)

        self.setWindowTitle("Camera Preview")

        self._client: PreviewClient | None = None
        self._signals: PreviewSignals | None = None

        # When recent frames were displayed, for the frame rate; and the last frame's number, for skipped frames.
        self._shown_at: deque[float] = deque()
        self._last_seq: int | None = None
        self._skipped = 0

        # Connection.
        self._host = QLineEdit(host)

        connect_button = QPushButton("Connect")
        connect_button.clicked.connect(self.connect_to_server)

        disconnect_button = QPushButton("Disconnect")
        disconnect_button.clicked.connect(self.disconnect_from_server)

        self._link_state = QLabel("Not connected")

        top = QHBoxLayout()
        top.addWidget(QLabel("Server"))
        top.addWidget(self._host)
        top.addWidget(connect_button)
        top.addWidget(disconnect_button)
        top.addWidget(self._link_state, stretch=1)

        # The view, and what the frame was taken with.
        self._view = ImageView()
        self._view.show_text("Not connected")

        self._details = QLabel("")

        layout = QVBoxLayout(self)
        layout.addLayout(top)
        layout.addWidget(self._view, stretch=1)
        layout.addWidget(self._details)

        self.resize(800, 640)

    # Connecting

    def connect_to_server(self) -> None:

        if self._client is not None:
            self._link_state.setText("Already connected")
            return

        client = PreviewClient(ConnectionConfig(host=self._host.text().strip()))

        # Signals first, so nothing the client reports is missed.
        signals = PreviewSignals(client)
        signals.preview.connect(self._on_preview)
        signals.connection.connect(self._on_connection)
        signals.listener_error.connect(self._on_listener_error)

        self._client = client
        self._signals = signals
        self._reset_counts()

        self._view.show_text(WAITING_TEXT)

        client.start()

    def disconnect_from_server(self) -> None:

        if self._signals is None:
            return

        self._signals.close()

        self._client = None
        self._signals = None

        self._link_state.setText("Not connected")
        self._view.show_text("Not connected")
        self._details.setText("")

    def closeEvent(self, event: QCloseEvent) -> None:

        if self._signals is not None:
            self._signals.close()

        super().closeEvent(event)

    # Events, on the GUI thread

    def _on_preview(self, frame: PreviewFrame) -> None:

        # Qt decodes the JPEG itself; OpenCV isn't needed here.
        image = QImage.fromData(frame.jpeg, "JPG")

        if image.isNull():
            self._view.show_text(f"Preview frame {frame.preview_seq} couldn't be decoded")
            return

        self._view.show_image(image)

        # Frames skipped since the last one shown: the server's, the API's or this window's.
        if self._last_seq is not None and frame.preview_seq > self._last_seq:
            self._skipped += frame.preview_seq - self._last_seq - 1

        self._last_seq = frame.preview_seq

        self._details.setText(
            f"Frame {frame.preview_seq}  ·  {frame.width}x{frame.height}  ·  {self._fps():.1f} fps shown  ·  "
            f"exposure {frame.exposure} µs, gain {frame.gain:.2f}  ·  {self._skipped} skipped")

    def _on_connection(self, event: ConnectionEvent) -> None:
        reason = f" ({event.reason})" if event.reason else ""

        self._link_state.setText(f"preview: {event.state.value}{reason}")

    def _on_listener_error(self, error: ListenerError) -> None:
        self._link_state.setText(f"Listener error: {error}")

    def _fps(self) -> float:
        """Frames shown per second, over the last FPS_WINDOW_S, counting the one being shown now."""

        now = time.monotonic()
        self._shown_at.append(now)

        while now - self._shown_at[0] > FPS_WINDOW_S:
            self._shown_at.popleft()

        if len(self._shown_at) < 2:
            return 0.0

        return (len(self._shown_at) - 1) / (self._shown_at[-1] - self._shown_at[0])

    def _reset_counts(self) -> None:
        self._shown_at.clear()
        self._last_seq = None
        self._skipped = 0


def main() -> int:
    host = parse_host("The remote camera's preview window.")

    app = QApplication(sys.argv[:1])

    window = PreviewWindow(host)
    window.show()

    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
