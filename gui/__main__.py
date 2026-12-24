"""Both windows together: ``python -m gui [--host ADDRESS]``, from the repository root."""

import sys

from PySide6.QtCore import QPoint
from PySide6.QtWidgets import QApplication

from .common import parse_host
from .control_window import ControlWindow
from .data_window import DataWindow


def main() -> int:
    host = parse_host("The remote camera's control and data windows.")

    app = QApplication(sys.argv[:1])

    control = ControlWindow(host)
    data = DataWindow(host)

    control.show()
    data.show()
    data.move(control.pos() + QPoint(60, 60))

    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
