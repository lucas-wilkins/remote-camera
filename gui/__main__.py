"""The control, data and preview windows together: ``python -m gui [--host ADDRESS]``, from the repository root."""

import sys

from PySide6.QtCore import QPoint
from PySide6.QtWidgets import QApplication

from .common import parse_host
from .control_window import ControlWindow
from .data_window import DataWindow
from .preview_window import PreviewWindow


def main() -> int:
    host = parse_host("The remote camera's control, data and preview windows.")

    app = QApplication(sys.argv[:1])

    control = ControlWindow(host)
    data = DataWindow(host)
    preview = PreviewWindow(host)

    control.show()
    data.show()
    preview.show()

    data.move(control.pos() + QPoint(60, 60))
    preview.move(control.pos() + QPoint(120, 120))

    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
