"""The control window: connect, send commands, and see every message from the server.

Run on its own with ``python -m gui.control_window [--host ADDRESS]``, from the repository root, or with the
data window through ``python -m gui``.
"""

import sys
from collections.abc import Callable

from PySide6.QtGui import QCloseEvent, QDoubleValidator, QIntValidator
from PySide6.QtWidgets import (QApplication, QFormLayout, QGroupBox, QHBoxLayout, QLabel, QLineEdit, QPushButton,
                               QVBoxLayout, QWidget)

from client_api import (CommandHandle, ConnectionConfig, ConnectionEvent, ConnectionState, ControlClient, Message,
                        RemoteCameraError, ReplacedError, SocketName)
from client_api.qt import MessageSignals

from .common import LogView, parse_host

MAX_IMAGE_ID = (1 << 64) - 1
MAX_EXPOSURE_US = 2_147_483_647


class ControlWindow(QWidget):
    """Commands on the left, the log on the right. Commands go through a ControlClient, which reconnects
    by itself; its replies, and everything else the server says, arrive in the log."""

    def __init__(self, host: str, parent: QWidget | None = None) -> None:
        super().__init__(parent)

        self.setWindowTitle("Camera Control")

        self._client: ControlClient | None = None
        self._signals: MessageSignals | None = None
        self._states: dict[SocketName, ConnectionState] = {}

        # Connection: address, connect and disconnect, and how each socket is doing.
        self._host = QLineEdit(host)

        connect_button = QPushButton("Connect")
        connect_button.clicked.connect(self.connect_to_server)

        disconnect_button = QPushButton("Disconnect")
        disconnect_button.clicked.connect(self.disconnect_from_server)

        self._link_state = QLabel("Not connected")

        connection = QGroupBox("Connection")
        connection_layout = QFormLayout(connection)
        connection_layout.addRow("Server", self._host)
        connection_layout.addRow(connect_button)
        connection_layout.addRow(disconnect_button)
        connection_layout.addRow(self._link_state)

        # Commands.
        status_button = QPushButton("Status")
        status_button.clicked.connect(self.request_status)

        self._image_id = QLineEdit("0")
        self._image_id.setToolTip("The label sent with the next capture; it goes up by one after each.")

        capture_button = QPushButton("Capture")
        capture_button.clicked.connect(self.capture)

        self._exposure = QLineEdit("10000")
        self._exposure.setValidator(QIntValidator(1, MAX_EXPOSURE_US, self._exposure))

        exposure_button = QPushButton("Set exposure")
        exposure_button.clicked.connect(self.set_exposure)

        self._gain = QLineEdit("2.0")
        gain_validator = QDoubleValidator(0.001, 1000.0, 3, self._gain)
        gain_validator.setNotation(QDoubleValidator.Notation.StandardNotation)
        self._gain.setValidator(gain_validator)

        gain_button = QPushButton("Set gain")
        gain_button.clicked.connect(self.set_gain)

        preview_start_button = QPushButton("Start preview")
        preview_start_button.setToolTip("Live view in the preview window. Captures are refused until it is stopped.")
        preview_start_button.clicked.connect(self.start_preview)

        preview_stop_button = QPushButton("Stop preview")
        preview_stop_button.clicked.connect(self.stop_preview)

        commands = QGroupBox("Commands")
        commands_layout = QFormLayout(commands)
        commands_layout.addRow(status_button)
        commands_layout.addRow("Next image ID", self._image_id)
        commands_layout.addRow(capture_button)
        commands_layout.addRow("Exposure (µs)", self._exposure)
        commands_layout.addRow(exposure_button)
        commands_layout.addRow("Gain", self._gain)
        commands_layout.addRow(gain_button)
        commands_layout.addRow(preview_start_button)
        commands_layout.addRow(preview_stop_button)

        panel = QVBoxLayout()
        panel.addWidget(connection)
        panel.addWidget(commands)
        panel.addStretch()

        # Log.
        self._log = LogView()

        layout = QHBoxLayout(self)
        layout.addLayout(panel)
        layout.addWidget(self._log, stretch=1)

        self.resize(900, 500)

    # Connecting

    def connect_to_server(self) -> None:

        if self._client is not None:
            self._log.client("Already connected")
            return

        host = self._host.text().strip()
        client = ControlClient(ConnectionConfig(host=host))

        # Signals first, so nothing the client reports is missed.
        signals = MessageSignals(client)
        signals.message.connect(self._on_message)
        signals.connection.connect(self._on_connection)
        signals.listener_error.connect(lambda error: self._log.client(f"Listener error: {error}"))

        self._client = client
        self._signals = signals
        self._states = {}

        self._log.client(f"Connecting to {host} as client 0x{client.client_id:016X}")
        client.start()

    def disconnect_from_server(self) -> None:

        if self._signals is None:
            self._log.client("Already disconnected")
            return

        self._signals.close()

        self._client = None
        self._signals = None
        self._states = {}

        self._link_state.setText("Not connected")
        self._log.client("Disconnected")

    def closeEvent(self, event: QCloseEvent) -> None:

        if self._signals is not None:
            self._signals.close()

        super().closeEvent(event)

    # Commands

    def request_status(self) -> None:
        self._send("STATUS", lambda client: client.status())

    def capture(self) -> None:

        try:
            image_id = int(self._image_id.text())

            if not 0 <= image_id <= MAX_IMAGE_ID:
                raise ValueError

        except ValueError:
            self._log.client(f"The image ID must be a whole number from 0 to {MAX_IMAGE_ID}")
            return

        if self._send(f"CAPTURE, image ID {image_id}", lambda client: client.capture(image_id)):
            self._image_id.setText(str(image_id + 1 if image_id < MAX_IMAGE_ID else 0))

    def set_exposure(self) -> None:

        try:
            exposure = int(self._exposure.text())

        except ValueError:
            self._log.client("The exposure must be a whole number of microseconds")
            return

        self._send(f"SET_EXPOSURE {exposure} µs", lambda client: client.set_exposure(exposure))

    def set_gain(self) -> None:

        try:
            gain = float(self._gain.text())

        except ValueError:
            self._log.client("The gain must be a number")
            return

        self._send(f"SET_GAIN {gain}", lambda client: client.set_gain(gain))

    def start_preview(self) -> None:
        self._send("PREVIEW_START", lambda client: client.preview_start())

    def stop_preview(self) -> None:
        self._send("PREVIEW_STOP", lambda client: client.preview_stop())

    def _send(self, what: str, command: Callable[[ControlClient], CommandHandle]) -> bool:
        """Send a command, logging that it went or why it didn't. Its reply arrives as a message."""

        if self._client is None:
            self._log.client("Not connected")
            return False

        try:
            handle = command(self._client)

        except ReplacedError as error:
            self._log.client(f"Not sent: {error}. Disconnect and connect again to take control back.")
            return False

        except (ValueError, RemoteCameraError) as error:
            self._log.client(f"Not sent: {error}")
            return False

        self._log.client(f"Sent {what} (request {handle.request_id})")

        return True

    # Events, on the GUI thread

    def _on_message(self, message: Message) -> None:
        own = self._client.client_id if self._client is not None else None

        self._log.server(message, own)

    def _on_connection(self, event: ConnectionEvent) -> None:
        self._log.connection(event)

        self._states[event.socket] = event.state
        self._link_state.setText(", ".join(f"{name}: {state.value}" for name, state in sorted(self._states.items())))


def main() -> int:
    host = parse_host("The remote camera's control window.")

    app = QApplication(sys.argv[:1])

    window = ControlWindow(host)
    window.show()

    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
