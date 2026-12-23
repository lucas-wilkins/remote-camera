"""The data window: receive frames from the camera and show them.

Run on its own with ``python -m gui.data_window [--host ADDRESS]``, from the repository root, or with the
control window through ``python -m gui``. It can run on a different machine from the control window.
"""

import sys
from collections import deque

import numpy as np
from PySide6.QtCore import Qt
from PySide6.QtGui import QBrush, QCloseEvent, QColor
from PySide6.QtWidgets import (QApplication, QCheckBox, QHBoxLayout, QLabel, QLineEdit, QListWidget,
                               QListWidgetItem, QPushButton, QSplitter, QVBoxLayout, QWidget)

from client_api import (ConnectionConfig, ConnectionEvent, ConnectionState, DataClient, Frame, FrameFailed,
                        ListenerError, UnsupportedFormatError)
from client_api.qt import DataSignals

from .common import ImageView, display_array, parse_host, to_qimage

# Entries kept in the list, failed frames included. Each full-size raw frame is about 18 MB, unpacked to
# 25 MB once shown.
FRAMES_KEPT = 8

# Frames the API may hold while the window is busy, before the server is asked to wait.
QUEUE_SIZE = 4

FAILED_COLOUR = QColor("#c62828")


class DataWindow(QWidget):
    """The frames received, newest first, on the left; the selected frame and its details on the right."""

    def __init__(self, host: str, parent: QWidget | None = None) -> None:
        super().__init__(parent)

        self.setWindowTitle("Camera Data")

        self._client: DataClient | None = None
        self._signals: DataSignals | None = None
        # Newest first, in step with the rows of the list.
        self._entries: deque[Frame | FrameFailed] = deque(maxlen=FRAMES_KEPT)
        self._shown: Frame | None = None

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

        # Frames received, and how to show them.
        self._list = QListWidget()
        self._list.currentItemChanged.connect(self._on_selected)

        self._follow = QCheckBox("Show each new frame")
        self._follow.setChecked(True)

        self._stretch = QCheckBox("Stretch contrast")
        self._stretch.setToolTip("Off: black to white is the sensor's full range. On: set by the image itself.")
        self._stretch.toggled.connect(self._redraw)

        left = QVBoxLayout()
        left.addWidget(self._list, stretch=1)
        left.addWidget(self._follow)
        left.addWidget(self._stretch)

        left_panel = QWidget()
        left_panel.setLayout(left)

        # The selected frame.
        self._view = ImageView()
        self._view.show_text("No frame yet")

        self._details = QLabel("")
        self._details.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        self._details.setWordWrap(True)

        right = QVBoxLayout()
        right.addWidget(self._view, stretch=1)
        right.addWidget(self._details)

        right_panel = QWidget()
        right_panel.setLayout(right)

        splitter = QSplitter()
        splitter.addWidget(left_panel)
        splitter.addWidget(right_panel)
        splitter.setStretchFactor(1, 1)

        layout = QVBoxLayout(self)
        layout.addLayout(top)
        layout.addWidget(splitter, stretch=1)

        self.resize(1100, 700)

    # Connecting

    def connect_to_server(self) -> None:

        if self._client is not None:
            self._link_state.setText("Already connected")
            return

        client = DataClient(ConnectionConfig(host=self._host.text().strip()), queue_size=QUEUE_SIZE)

        # Signals first, so nothing the client reports is missed.
        signals = DataSignals(client)
        signals.frame.connect(self._on_frame)
        signals.frame_failed.connect(self._on_frame_failed)
        signals.connection.connect(self._on_connection)
        signals.listener_error.connect(self._on_listener_error)

        self._client = client
        self._signals = signals

        client.start()

    def disconnect_from_server(self) -> None:

        if self._signals is None:
            return

        # Frames received but not yet shown are kept by the server, which sends them to the next data client.
        self._signals.close()

        self._client = None
        self._signals = None

        self._link_state.setText("Not connected")

    def closeEvent(self, event: QCloseEvent) -> None:

        if self._signals is not None:
            self._signals.close()

        super().closeEvent(event)

    # Events, on the GUI thread

    def _on_frame(self, frame: Frame) -> None:
        item = self._add_entry(frame, f"Image {frame.image_id}  ·  {frame.exposure} µs, gain {frame.gain:.2f}")

        if self._follow.isChecked() or self._shown is None:
            self._list.setCurrentItem(item)

    def _on_frame_failed(self, failed: FrameFailed) -> None:
        item = self._add_entry(failed, f"Image {failed.image_id}  ·  failed: {failed.status.name}")
        item.setForeground(QBrush(FAILED_COLOUR))

    def _add_entry(self, entry: Frame | FrameFailed, text: str) -> QListWidgetItem:
        """Put an entry at the top of the list; the oldest drops off the bottom once there are enough."""

        if len(self._entries) == self._entries.maxlen:
            self._list.takeItem(self._list.count() - 1)

        self._entries.appendleft(entry)

        item = QListWidgetItem(text)
        self._list.insertItem(0, item)

        return item

    def _on_connection(self, event: ConnectionEvent) -> None:
        reason = f" ({event.reason})" if event.reason else ""

        self._link_state.setText(f"data: {event.state.value}{reason}")

        if event.state == ConnectionState.CLOSED and self._client is not None and self._client.replaced:
            self._link_state.setText(f"Another data program took over{reason}. Connect again to take it back.")

    def _on_listener_error(self, error: ListenerError) -> None:
        self._link_state.setText(f"Listener error: {error}")

    def _on_selected(self, item: QListWidgetItem | None, _previous: QListWidgetItem | None) -> None:

        if item is None:
            return

        entry = self._entries[self._list.row(item)]

        if isinstance(entry, Frame):
            self._show(entry)
        else:
            self._details.setText(f"Image ID {entry.image_id}, frame_seq {entry.frame_seq}: the camera reported "
                                  f"this frame as {entry.status.name}; there is no image.")

    def _redraw(self) -> None:

        if self._shown is not None:
            self._show(self._shown)

    def _show(self, frame: Frame) -> None:
        self._shown = frame

        self._details.setText(
            f"Image ID {frame.image_id}, frame_seq {frame.frame_seq}, attempt {frame.attempt}  ·  "
            f"{frame.width}x{frame.height} {frame.pixel_format_name}  ·  exposure {frame.exposure} µs, "
            f"gain {frame.gain:.2f}, frame duration {frame.frame_duration} µs")

        try:
            sensor = frame.to_array()

        except UnsupportedFormatError as error:
            self._view.show_text(f"Can't display this frame: {error}")
            return

        depth = frame.bit_depth if frame.bit_depth is not None else 16
        grey = display_array(sensor, depth, self._stretch.isChecked())
        self._view.show_image(to_qimage(grey))

        full = (1 << depth) - 1
        saturated = int(np.count_nonzero(sensor >= full))
        self._details.setText(self._details.text() +
                              f"\nmin {int(sensor.min())}, max {int(sensor.max())} of {full}, "
                              f"mean {float(sensor.mean()):.1f}, {saturated} pixels saturated")


def main() -> int:
    host = parse_host("The remote camera's data window.")

    app = QApplication(sys.argv[:1])

    window = DataWindow(host)
    window.show()

    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
