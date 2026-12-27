"""End-to-end test setup: a server process, and clients from the client package connected to it.

On the Raspberry Pi the server is the real one (server/build/server), with the camera. On a Windows PC it is
server_sim, run in WSL, which shares localhost with Windows. Choose another binary with --server, and pass it
options with --server-args (e.g. server_sim's).

Each test gets its own server process, on ports of its own, so tests never share buffers or clients.
"""

from __future__ import annotations

import hashlib
import json
import signal
import socket
import subprocess
import sys
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Protocol

import pytest

REPOSITORY = Path(__file__).resolve().parents[1]
TESTS = Path(__file__).resolve().parent

# The repository, for client; and this folder, for proxy.py, whatever pytest's import mode.
for folder in (REPOSITORY, TESTS):
    if str(folder) not in sys.path:
        sys.path.insert(0, str(folder))

from client import (ConnectionConfig, ControlClient, DataClient, Message, MessageClient,  # noqa: E402
                        parse_status_text)
from proxy import Proxy  # noqa: E402

ON_WINDOWS = sys.platform == "win32"

DEFAULT_SERVER = REPOSITORY / "server" / ("build-wsl/server_sim" if ON_WINDOWS else "build/server")

HOST = "127.0.0.1"
CONTROL_PORT = 10101
MESSAGE_PORT = 10102
DATA_PORT = 10103
PREVIEW_PORT = 10104

# Proxies in front of those ports, for tests that cut connections.
PROXY_CONTROL_PORT = 10111
PROXY_MESSAGE_PORT = 10112
PROXY_DATA_PORT = 10113

STARTUP_TIMEOUT = 30.0    # the camera's setup and warm-up
SHUTDOWN_TIMEOUT = 15.0
TIMEOUT = 20.0            # for one reply or one frame


def pytest_addoption(parser: pytest.Parser) -> None:
    parser.addoption("--server", default=str(DEFAULT_SERVER), help="the server binary")
    parser.addoption("--server-args", default="", help="extra arguments for the server, e.g. server_sim's options")
    parser.addoption("--loss-captures", type=int, default=100, help="captures in the loss test")


class ServerProcess:
    """The server, started directly, or in WSL on Windows. Its output goes to a log file."""

    def __init__(self, binary: Path, extra: list[str], log_name: str) -> None:
        self.binary: Path = binary
        self.arguments: list[str] = ["-c", str(CONTROL_PORT), "-m", str(MESSAGE_PORT), "-d", str(DATA_PORT),
                                      "-p", str(PREVIEW_PORT), *extra]
        self.log_path: str = f"/tmp/{log_name}.log"
        self.process: subprocess.Popen[str] | None = None
        self.pid: int = 0

    def start(self) -> None:
        if ON_WINDOWS:
            binary = subprocess.run(["wsl", "-e", "wslpath", "-a", str(self.binary)], capture_output=True,
                                    text=True, check=True).stdout.strip()

            # The shell prints its process ID, then becomes the server, so that ID is the server's.
            command = " ".join([f"'{binary}'", *self.arguments])
            script = f"echo $$; exec {command} >> {self.log_path} 2>&1"

            self.process = subprocess.Popen(["wsl", "-e", "bash", "-c", script], stdout=subprocess.PIPE, text=True)
            assert self.process.stdout is not None
            self.pid = int(self.process.stdout.readline())

        else:
            with open(self.log_path, "a") as log:
                self.process = subprocess.Popen([str(self.binary), *self.arguments], stdout=log,
                                                stderr=subprocess.STDOUT, text=True)

            self.pid = self.process.pid

    def alive(self) -> bool:
        return self.process is not None and self.process.poll() is None

    def stop(self) -> int | None:
        """Stop with SIGTERM. Returns the exit code, or None if it had to be killed."""

        if self.process is None:
            return None

        self._signal("TERM")

        try:
            return self.process.wait(SHUTDOWN_TIMEOUT)

        except subprocess.TimeoutExpired:
            self._signal("KILL")
            self.process.kill()
            self.process.wait()

            return None

        finally:
            self.process = None

    def interrupt(self) -> None:
        """Ctrl-C."""

        self._signal("INT")

    def wait(self, timeout: float) -> int | None:
        """Wait for the server to exit by itself. Returns its exit code, or None if it is still running."""

        if self.process is None:
            return None

        try:
            code = self.process.wait(timeout)
        except subprocess.TimeoutExpired:
            return None

        self.process = None

        return code

    def read_log(self) -> str:
        if ON_WINDOWS:
            return subprocess.run(["wsl", "-e", "cat", self.log_path], capture_output=True, text=True).stdout

        return Path(self.log_path).read_text()

    def _signal(self, name: str) -> None:
        if ON_WINDOWS:
            subprocess.run(["wsl", "-e", "kill", f"-{name}", str(self.pid)], check=False)

        elif self.process is not None:
            self.process.send_signal(signal.Signals[f"SIG{name}"])


def port_in_use(port: int) -> bool:
    try:
        socket.create_connection((HOST, port), timeout=1).close()
        return True

    except OSError:
        return False


@pytest.fixture
def server(request: pytest.FixtureRequest) -> Iterator[ServerProcess]:
    binary = Path(str(request.config.getoption("--server")))
    extra = str(request.config.getoption("--server-args")).split()

    if not binary.exists():
        pytest.fail(f"no server binary at {binary}: build it first")

    # The last test's server may have only just gone: WSL's localhost relay lets go of a port a moment later.
    def busy() -> list[int]:
        return [port for port in (CONTROL_PORT, MESSAGE_PORT, DATA_PORT, PREVIEW_PORT) if port_in_use(port)]

    if not eventually(lambda: not busy(), timeout=10.0):
        pytest.fail(f"something is already listening on port(s) {busy()}")

    process = ServerProcess(binary, extra, f"end_to_end_{request.node.name}")
    process.start()

    yield process

    process.stop()


@pytest.fixture
def config(server: ServerProcess) -> ConnectionConfig:
    return ConnectionConfig(host=HOST, control_port=CONTROL_PORT, message_port=MESSAGE_PORT, data_port=DATA_PORT,
                            preview_port=PREVIEW_PORT, backoff=(0.2, 1.0), connect_timeout=5.0)


@pytest.fixture
def simulated(request: pytest.FixtureRequest) -> bool:
    """Whether the server is server_sim, whose frames all hold the same known bytes."""

    return "sim" in Path(str(request.config.getoption("--server"))).name


def simulated_frame_digest(length: int, image_id: int) -> str:
    """The SHA-256 of a server_sim frame of ``length`` bytes: byte i is i & 0xff, except that the first 8 bytes
    hold the image_id (little-endian)."""

    pattern = bytes(range(256))
    data = bytearray(pattern * (length // 256) + pattern[: length % 256])

    stamp = image_id.to_bytes(8, "little")[:length]
    data[: len(stamp)] = stamp

    return hashlib.sha256(data).hexdigest()


class Proxies:
    """A cuttable proxy in front of the control, message and data ports, and a client configuration that goes
    through them. The preview port has none: preview clients connect to it directly."""

    def __init__(self) -> None:
        self.control: Proxy = Proxy(PROXY_CONTROL_PORT, HOST, CONTROL_PORT)
        self.message: Proxy = Proxy(PROXY_MESSAGE_PORT, HOST, MESSAGE_PORT)
        self.data: Proxy = Proxy(PROXY_DATA_PORT, HOST, DATA_PORT)

    def config(self) -> ConnectionConfig:
        return ConnectionConfig(host=HOST, control_port=PROXY_CONTROL_PORT, message_port=PROXY_MESSAGE_PORT,
                                data_port=PROXY_DATA_PORT, preview_port=PREVIEW_PORT, backoff=(0.2, 1.0),
                                connect_timeout=5.0)

    def all(self) -> list[Proxy]:
        return [self.control, self.message, self.data]

    def close(self) -> None:
        for proxy in self.all():
            proxy.close()


@pytest.fixture
def proxies(server: ServerProcess) -> Iterator[Proxies]:
    created = Proxies()

    yield created

    created.close()


class Receiver:
    """tests/receiver.py, a data client program, run as a separate process. Collects the frames it reports."""

    def __init__(self, port: int, queue_size: int = 4, delay: float = 0.0) -> None:

        script = Path(__file__).with_name("receiver.py")
        self.process: subprocess.Popen[str] = subprocess.Popen(
            [sys.executable, str(script), "--port", str(port), "--queue-size", str(queue_size), "--delay", str(delay)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

        self._records: list[dict[str, object]] = []
        self._changed = threading.Condition()

        self._reader = threading.Thread(target=self._read, name="receiver-output", daemon=True)
        self._reader.start()

    def records(self) -> list[dict[str, object]]:
        with self._changed:
            return list(self._records)

    def wait_for(self, count: int, timeout: float = TIMEOUT) -> bool:
        """Wait until at least ``count`` frames have been reported."""

        with self._changed:
            return self._changed.wait_for(lambda: len(self._records) >= count, timeout)

    def close(self) -> None:
        """Ask it to finish (its standard input closes), and wait for it to exit."""

        if self.process.stdin is not None and not self.process.stdin.closed:
            self.process.stdin.close()

        try:
            self.process.wait(10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()

        self._reader.join(5)

    def _read(self) -> None:
        assert self.process.stdout is not None

        for line in self.process.stdout:
            with self._changed:
                self._records.append(json.loads(line))
                self._changed.notify_all()


@pytest.fixture
def start_receiver(to_close: list[Closeable]) -> Callable[..., Receiver]:
    """Start receiver processes: ``start_receiver(port, queue_size=4, delay=0.0)``. Each is closed at the end."""

    def start(port: int = DATA_PORT, queue_size: int = 4, delay: float = 0.0) -> Receiver:
        receiver = Receiver(port, queue_size, delay)
        to_close.append(receiver)

        return receiver

    return start


class Closeable(Protocol):

    def close(self) -> None: ...


@pytest.fixture
def to_close() -> Iterator[list[Closeable]]:
    """Clients a test has made, closed newest first when it ends."""

    clients: list[Closeable] = []

    yield clients

    for client in reversed(clients):
        client.close()


@pytest.fixture
def control(config: ConnectionConfig, to_close: list[Closeable]) -> ControlClient:
    """A connected control client, once the server's camera is available."""

    client = ControlClient(config)
    to_close.append(client)

    client.start()
    assert client.wait_connected(STARTUP_TIMEOUT), "the control client didn't connect"

    wait_for_camera(client)

    return client


@pytest.fixture
def new_data_client(config: ConnectionConfig, to_close: list[Closeable]) -> Callable[[], DataClient]:
    """Make and connect a data client."""

    def make() -> DataClient:
        client = DataClient(config)
        to_close.append(client)

        client.start()
        assert client.wait_connected(TIMEOUT), "the data client didn't connect"

        return client

    return make


@pytest.fixture
def data(new_data_client: Callable[[], DataClient]) -> DataClient:
    return new_data_client()


class Collected:
    """Every message a MessageClient receives, in order."""

    def __init__(self) -> None:
        self._condition = threading.Condition()
        self.messages: list[Message] = []

    def add(self, message: Message) -> None:
        with self._condition:
            self.messages.append(message)
            self._condition.notify_all()

    def wait_for(self, what: str, matches: Callable[[Message], bool], timeout: float = TIMEOUT) -> Message:
        deadline = time.monotonic() + timeout

        with self._condition:
            while True:
                for message in self.messages:
                    if matches(message):
                        return message

                remaining = deadline - time.monotonic()

                if remaining <= 0:
                    raise AssertionError(f"the message client never received {what}")

                self._condition.wait(remaining)

    def index(self, message: Message) -> int:
        with self._condition:
            return self.messages.index(message)


@pytest.fixture
def listened(config: ConnectionConfig, to_close: list[Closeable]) -> Collected:
    """Everything a separate, listen-only MessageClient receives."""

    collected = Collected()

    client = MessageClient(config)
    client.on_message(collected.add)
    to_close.append(client)

    client.start()
    assert client.wait_connected(TIMEOUT), "the message client didn't connect"

    return collected


def status(control: ControlClient) -> dict[str, str]:
    return parse_status_text(control.status().result(TIMEOUT).text)


def wait_for_camera(control: ControlClient, timeout: float = STARTUP_TIMEOUT) -> None:
    deadline = time.monotonic() + timeout

    while status(control).get("camera") != "available":
        assert time.monotonic() < deadline, "the camera did not become available (is another program using it?)"
        time.sleep(0.5)


def eventually(condition: Callable[[], bool], timeout: float = TIMEOUT) -> bool:
    deadline = time.monotonic() + timeout

    while not condition():
        if time.monotonic() > deadline:
            return False

        time.sleep(0.1)

    return True
