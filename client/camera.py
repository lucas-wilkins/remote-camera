"""RemoteCamera: a ControlClient and a DataClient together, for programs that do both."""

from .control import ControlClient
from .data import DataClient
from .transport import ConnectionConfig


class RemoteCamera:
    """``cam.control`` sends commands, ``cam.data`` receives frames.

    The two clients stay independent: each connects and reconnects on its own.
    """

    def __init__(self, config: ConnectionConfig | None = None, *, queue_size: int = 4) -> None:
        self.config: ConnectionConfig = config if config is not None else ConnectionConfig()

        self.control: ControlClient = ControlClient(self.config)
        self.data: DataClient = DataClient(self.config, queue_size=queue_size)

    def start(self) -> "RemoteCamera":
        self.data.start()
        self.control.start()

        return self

    def close(self) -> None:
        self.control.close()
        self.data.close()

    def wait_connected(self, timeout: float | None = None) -> bool:
        return self.control.wait_connected(timeout) and self.data.wait_connected(timeout)

    def __enter__(self) -> "RemoteCamera":
        return self.start()

    def __exit__(self, *exc: object) -> None:
        self.close()
