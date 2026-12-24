"""client_api.qt against the fake server: events arrive as Qt signals on the GUI thread."""

import os
import threading
import time
from collections.abc import Callable, Iterator

import pytest

# No display needed; must be set before Qt is imported.
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

QtCore = pytest.importorskip("PySide6.QtCore")

from client_api import (ConnectionEvent, ControlClient, DataClient, Frame, FrameFailed, FrameStatus,  # noqa: E402
                        Message, MessageClient, RemoteCamera)
from client_api.qt import CameraSignals, DataSignals, MessageSignals  # noqa: E402
from client_api.tests.conftest import Closeable  # noqa: E402
from client_api.tests.fake_server import FakeServer  # noqa: E402

MakeData = Callable[[int], DataClient]
Capture = Callable[[int], Message]


@pytest.fixture(scope="module")
def app() -> QtCore.QCoreApplication:
    existing = QtCore.QCoreApplication.instance()

    return existing if existing is not None else QtCore.QCoreApplication([])


@pytest.fixture
def to_close_signals() -> Iterator[list[MessageSignals | DataSignals | CameraSignals]]:
    """Signal adapters a test has made. Closed after the test, which also closes their clients."""

    adapters: list[MessageSignals | DataSignals | CameraSignals] = []

    yield adapters

    for adapter in reversed(adapters):
        adapter.close()


def process_until(app: QtCore.QCoreApplication, predicate: Callable[[], bool], timeout: float = 5.0) -> None:
    """Run the Qt event loop until ``predicate`` is true; fail the test if it never is."""

    deadline = time.monotonic() + timeout

    while time.monotonic() < deadline:

        app.processEvents()

        if predicate():
            return

        time.sleep(0.01)

    raise AssertionError(f"condition not met within {timeout} s")


def process_for(app: QtCore.QCoreApplication, seconds: float) -> None:

    deadline = time.monotonic() + seconds

    while time.monotonic() < deadline:
        app.processEvents()
        time.sleep(0.01)


def test_frame_arrives_as_a_signal_on_the_gui_thread(app: QtCore.QCoreApplication, server: FakeServer,
                                                    make_data: MakeData, capture: Capture,
                                                    to_close_signals: list[MessageSignals | DataSignals | CameraSignals]
                                                    ) -> None:
    data = make_data(4)
    signals = DataSignals(data)
    to_close_signals.append(signals)

    # Each frame, with the thread it was handled on.
    frames: list[tuple[Frame, threading.Thread]] = []
    signals.frame.connect(lambda frame: frames.append((frame, threading.current_thread())))

    data.start()
    seqs = [capture(i).frame_seq for i in range(3)]

    process_until(app, lambda: len(frames) == 3)

    assert [frame.frame_seq for frame, _ in frames] == seqs
    assert all(thread is threading.main_thread() for _, thread in frames)


def test_failed_frame_arrives_as_a_signal(app: QtCore.QCoreApplication, server: FakeServer, make_data: MakeData,
                                         capture: Capture,
                                         to_close_signals: list[MessageSignals | DataSignals | CameraSignals]
                                         ) -> None:
    data = make_data(4)
    signals = DataSignals(data)
    to_close_signals.append(signals)

    failures: list[FrameFailed] = []
    signals.frame_failed.connect(failures.append)

    data.start()
    server.fail_next_capture(FrameStatus.CANCELLED)
    seq = capture(7).frame_seq

    process_until(app, lambda: len(failures) == 1)

    assert failures[0].frame_seq == seq
    assert failures[0].status == FrameStatus.CANCELLED


def test_message_and_connection_arrive_as_signals_on_the_gui_thread(
        app: QtCore.QCoreApplication, server: FakeServer, to_close: list[Closeable],
        to_close_signals: list[MessageSignals | DataSignals | CameraSignals]) -> None:

    client = MessageClient(server.config())
    signals = MessageSignals(client)
    to_close_signals.append(signals)

    messages: list[tuple[Message, threading.Thread]] = []
    connections: list[ConnectionEvent] = []
    signals.message.connect(lambda message: messages.append((message, threading.current_thread())))
    signals.connection.connect(connections.append)

    client.start()
    process_until(app, lambda: any(event.state == "connected" for event in connections))

    server.push_message("hello from the server")
    process_until(app, lambda: any(message.text == "hello from the server" for message, _ in messages))

    assert all(thread is threading.main_thread() for _, thread in messages)


def test_control_client_replies_arrive_as_message_signals(
        app: QtCore.QCoreApplication, server: FakeServer, control: ControlClient,
        to_close_signals: list[MessageSignals | DataSignals | CameraSignals]) -> None:

    signals = MessageSignals(control)
    to_close_signals.append(signals)

    messages: list[Message] = []
    signals.message.connect(messages.append)

    reply = control.status().result(5)
    process_until(app, lambda: any(message.request_id == reply.request_id for message in messages))


def test_busy_gui_holds_frames_back_at_the_server(app: QtCore.QCoreApplication, server: FakeServer,
                                                 make_data: MakeData, capture: Capture,
                                                 to_close_signals: list[MessageSignals | DataSignals | CameraSignals]
                                                 ) -> None:
    """While the GUI thread isn't handling events, frames stay unacknowledged at the server."""

    data = make_data(1)
    signals = DataSignals(data)
    to_close_signals.append(signals)

    frames: list[Frame] = []
    signals.frame.connect(frames.append)

    data.start()
    assert data.wait_connected(5)

    # One per fake-server buffer.
    seqs = [capture(i).frame_seq for i in range(4)]

    # No events processed: without the wait, every frame would be acknowledged and sit in Qt's queue.
    time.sleep(1.0)
    assert server.pending_count() > 0

    # Once the GUI thread runs, everything arrives, in order, and the server holds nothing.
    process_until(app, lambda: len(frames) == 4)

    assert [frame.frame_seq for frame in frames] == seqs
    assert server.pending_count() == 0


def test_close_from_the_gui_thread_while_a_frame_waits_does_not_hang(
        app: QtCore.QCoreApplication, server: FakeServer, make_data: MakeData, capture: Capture) -> None:

    data = make_data(1)
    signals = DataSignals(data)

    frames: list[Frame] = []
    signals.frame.connect(frames.append)

    data.start()
    assert data.wait_connected(5)

    for i in range(3):
        capture(i)

    # The dispatcher is now waiting for the GUI thread, which instead closes everything.
    time.sleep(0.5)

    started = time.monotonic()
    signals.close()

    assert time.monotonic() - started < 2.0
    assert not data.connected

    # Nothing is emitted after close.
    process_for(app, 0.3)
    assert frames == []


def test_camera_signals_relay_both_clients(app: QtCore.QCoreApplication, server: FakeServer,
                                          to_close_signals: list[MessageSignals | DataSignals | CameraSignals]
                                          ) -> None:
    camera = RemoteCamera(server.config())
    signals = CameraSignals(camera)
    to_close_signals.append(signals)

    frames: list[Frame] = []
    messages: list[Message] = []
    signals.data.frame.connect(frames.append)
    signals.control.message.connect(messages.append)

    camera.start()
    assert camera.wait_connected(5)

    handle = camera.control.capture(42)
    reply = handle.result(5)

    process_until(app, lambda: len(frames) == 1 and any(m.request_id == reply.request_id for m in messages))

    assert frames[0].image_id == 42
