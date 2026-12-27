"""Integration tests: client_api against the server when connections fail, with the data client in its own process.

These cover the rows of docs/improvements.md §6 that can be run without a second machine or pulling a cable. The
data client is always tests/receiver.py, a separate program, so nothing depends on it sharing a process with the
control client. Where connections are cut, they go through tests/proxy.py, which can end them at any moment: in
the middle of a frame, between a frame and its acknowledgement, or between a command and its reply.

On the Pi these run against the real server (./run_end_to_end_tests.sh); on a PC, against server_sim in WSL, where
every frame's bytes are also checked.
"""

from __future__ import annotations

import random
import socket
import threading
import time
from collections import Counter
from collections.abc import Callable, Iterator

import pytest

from client_api import CommandError, ConnectionConfig, ControlClient, MessageEvent, NotConnectedError, PreviewClient
from client_api.protocol import Role
from client_api.transport import close_quietly, new_client_id, open_connection
from conftest import (DATA_PORT, HOST, PROXY_DATA_PORT, SHUTDOWN_TIMEOUT, STARTUP_TIMEOUT, TIMEOUT, Closeable,
                      Proxies, Receiver, ServerProcess, eventually, simulated_frame_digest, status, wait_for_camera)

BUFFERS_IN_USE = "buffers in use"
PREVIEW_RUNNING = "preview running"
NOT_YET_DELIVERED = "not yet delivered"

# In the loss test, the preview is started and stopped again after every this many capture attempts.
PREVIEW_SWITCH_EVERY = 10

# How long a switch keeps asking for the preview while raw frames are still on their way.
PREVIEW_START_TIMEOUT = 15.0

# A stuck write to a stalled data connection gives up after the server's send timeouts (10-15 s), and the
# frames then take a few seconds more to arrive through the receiver.
STALLED_HANDOVER_TIMEOUT = 30.0


def connect_control(config: ConnectionConfig, to_close: list[Closeable]) -> ControlClient:
    client = ControlClient(config)
    to_close.append(client)

    client.start()
    assert client.wait_connected(STARTUP_TIMEOUT), "the control client didn't connect"

    wait_for_camera(client)

    return client


def buffers_total(control: ControlClient) -> int:
    return int(status(control)["buffers_total"])


def all_buffers_free(control: ControlClient) -> bool:
    values = status(control)

    return values["buffers_free"] == values["buffers_total"]


def wait_for_data_client(control: ControlClient) -> None:
    assert eventually(lambda: status(control)["data_client"] == "connected", timeout=STARTUP_TIMEOUT), \
        "the receiver never connected"


def capture(control: ControlClient, image_id: int) -> int:
    """Capture; returns the frame's frame_seq."""

    return control.capture(image_id).result(TIMEOUT).frame_seq


def check_contents(receiver: Receiver, simulated: bool) -> None:
    """Every frame arrived whole; with server_sim, byte for byte, with its own image_id in its first bytes."""

    for record in receiver.records():
        assert record["status"] == "OK", record

        if simulated:
            expected = simulated_frame_digest(int(str(record["length"])), int(str(record["image_id"])))
            assert record["sha256"] == expected, record


@pytest.fixture
def stalled_socket() -> Iterator[Callable[[], socket.socket]]:
    """Data connections that complete the handshake, then never read or acknowledge anything."""

    sockets: list[socket.socket] = []

    def connect() -> socket.socket:
        sock = open_connection(HOST, DATA_PORT, Role.DATA, new_client_id(), 5.0, True)
        sockets.append(sock)

        return sock

    yield connect

    for sock in sockets:
        close_quietly(sock)


def test_loss_test_every_accepted_capture_arrives_exactly_once(request: pytest.FixtureRequest, proxies: Proxies,
                                                               config: ConnectionConfig, to_close: list[Closeable],
                                                               start_receiver: Callable[..., Receiver],
                                                               server: ServerProcess, simulated: bool) -> None:
    """improvements §6's main check: captures with every socket cut at random points, and nothing lost.

    Every so often the camera is switched to preview mode and back, while connections are still being cut, and
    a preview client watches. The preview is refused while raw frames are still waiting, and captures are
    refused while it runs; neither may lose a frame.
    """

    total = int(request.config.getoption("--loss-captures"))

    # Everything goes through the proxies, so any connection can be cut.
    control = connect_control(proxies.config(), to_close)
    receiver = start_receiver(PROXY_DATA_PORT)

    preview = PreviewClient(config)
    to_close.append(preview)
    preview.start()

    # Cut a random socket every so often, for as long as captures are being made.
    rng = random.Random(1234)
    stop = threading.Event()

    def cut_at_random() -> None:
        while not stop.wait(rng.uniform(0.2, 1.0)):
            rng.choice(proxies.all()).cut()

    cutter = threading.Thread(target=cut_at_random, name="cutter", daemon=True)
    cutter.start()

    # frame_seq -> image_id for every capture the server accepted, and the image IDs whose reply never came.
    accepted: dict[int, int] = {}
    unanswered: set[int] = set()
    image_id = 0
    previews_started = 0
    deadline = time.monotonic() + max(600.0, total * 1.0)

    try:
        while len(accepted) < total:

            assert time.monotonic() < deadline, f"only {len(accepted)} of {total} captures accepted in time"

            image_id += 1

            if not control.wait_connected(TIMEOUT):
                pytest.fail("the control client didn't reconnect")

            if image_id % PREVIEW_SWITCH_EVERY == 0:
                previews_started += switch_preview(control)

            try:
                accepted[capture(control, image_id)] = image_id

            except CommandError as error:
                if PREVIEW_RUNNING in str(error):
                    # A PREVIEW_STOP whose reply was lost never ran: stop the preview again.
                    stop_preview_quietly(control)
                else:
                    # Every buffer is held: wait for the receiver to catch up. No frame was made.
                    assert BUFFERS_IN_USE in str(error), str(error)
                    time.sleep(0.05)

            except (NotConnectedError, TimeoutError):
                # The reply was lost with a connection: the capture may or may not have been made.
                unanswered.add(image_id)

    finally:
        stop.set()
        cutter.join(5)

    # Everything accepted arrives, once the cutting has stopped.
    def received() -> set[int]:
        return {int(str(record["frame_seq"])) for record in receiver.records()}

    assert eventually(lambda: accepted.keys() <= received(), timeout=STARTUP_TIMEOUT), \
        f"{len(accepted.keys() - received())} accepted frame(s) never arrived"

    direct = connect_control(config, to_close)
    assert eventually(lambda: all_buffers_free(direct), timeout=STARTUP_TIMEOUT)

    records = receiver.records()
    counts = Counter(int(str(record["frame_seq"])) for record in records)

    # Exactly once each, whatever was cut, and whole.
    assert [seq for seq, count in counts.items() if count > 1] == []

    # A frame no OK reply told us about can only be from a capture whose reply was lost.
    for record in records:
        seq = int(str(record["frame_seq"]))
        if seq not in accepted:
            assert int(str(record["image_id"])) in unanswered, record

    check_contents(receiver, simulated)

    assert server.alive()
    assert sum(proxy.cuts for proxy in proxies.all()) > 0
    assert previews_started > 0, "the preview was never started"


def switch_preview(control: ControlClient) -> int:
    """Start the preview and stop it again. Returns 1 if it started.

    It is refused while raw frames wait for the receiver, so it is tried again until they have arrived, for up
    to PREVIEW_START_TIMEOUT. Either reply may be lost with a cut connection; a stop whose reply was lost is
    caught by the next capture being refused.
    """

    deadline = time.monotonic() + PREVIEW_START_TIMEOUT

    while True:

        try:
            control.preview_start().result(TIMEOUT)
            break

        except CommandError as error:
            assert NOT_YET_DELIVERED in str(error), str(error)

            if time.monotonic() > deadline:
                return 0

            time.sleep(0.2)

        except (NotConnectedError, TimeoutError):
            stop_preview_quietly(control)
            return 0

    stop_preview_quietly(control)

    return 1


def stop_preview_quietly(control: ControlClient) -> None:
    """Stop the preview, if the connection allows; if not, the next capture's refusal says to try again."""

    if not control.wait_connected(TIMEOUT):
        pytest.fail("the control client didn't reconnect")

    try:
        control.preview_stop().result(TIMEOUT)
    except (NotConnectedError, TimeoutError):
        pass


def test_a_new_data_client_takes_over_from_a_stalled_one(control: ControlClient,
                                                         stalled_socket: Callable[[], socket.socket],
                                                         start_receiver: Callable[..., Receiver],
                                                         simulated: bool) -> None:
    """A half-open data connection holds things up only until the server's send timeout: then the next
    data client takes over and gets every frame, the cut-off one included.

    The server writes each frame in one write, so it can't hand the port over while that write is stuck on
    the stalled connection. The write gives up once a send makes no progress for SEND_TIMEOUT (5 s); a
    few partial sends first can stretch that to 10-15 s.
    """

    stalled_socket()
    wait_for_data_client(control)

    count = buffers_total(control)
    seqs = [capture(control, 500 + i) for i in range(count)]

    # Within the stuck write's send timeouts, plus the frames' own transfer time.
    receiver = start_receiver()
    assert receiver.wait_for(count, timeout=STALLED_HANDOVER_TIMEOUT), \
        f"{len(receiver.records())} of {count} frames within {STALLED_HANDOVER_TIMEOUT} s"

    records = receiver.records()
    assert [record["frame_seq"] for record in records] == seqs

    # The first frame had already gone to the stalled connection, so this is its second attempt.
    assert records[0]["attempt"] == 1

    check_contents(receiver, simulated)


def test_frames_keep_flowing_while_the_control_client_is_away(control: ControlClient, config: ConnectionConfig,
                                                              to_close: list[Closeable],
                                                              start_receiver: Callable[..., Receiver]) -> None:
    receiver = start_receiver(queue_size=1, delay=1.0)
    wait_for_data_client(control)

    count = buffers_total(control)
    seqs = [capture(control, 600 + i) for i in range(count)]

    # The controller goes; delivery carries on without it.
    control.close()
    assert receiver.wait_for(count, timeout=count * 1.0 + TIMEOUT)
    assert [record["frame_seq"] for record in receiver.records()] == seqs

    # A controller that comes back is told the camera state first, and sees nothing left outstanding.
    returning = ControlClient(config)
    to_close.append(returning)
    returning.start()

    first = returning.wait_for_message(TIMEOUT)
    assert first.event == MessageEvent.CAMERA_AVAILABLE

    assert returning.wait_connected(TIMEOUT)
    assert eventually(lambda: all_buffers_free(returning))


def test_a_slow_data_program_holds_frames_back_and_nothing_is_lost(control: ControlClient,
                                                                   start_receiver: Callable[..., Receiver],
                                                                   simulated: bool) -> None:
    """A receiver that is slow to handle frames: the server waits, then refuses captures, and loses nothing."""

    receiver = start_receiver(queue_size=1, delay=1.0)
    wait_for_data_client(control)

    seqs: list[int] = []
    refused = False

    for image_id in range(700, 720):
        try:
            seqs.append(capture(control, image_id))
        except CommandError as error:
            assert BUFFERS_IN_USE in str(error), str(error)
            refused = True
            break

    assert refused, "captures were never refused, so the receiver never held anything back"

    assert receiver.wait_for(len(seqs), timeout=len(seqs) * 1.0 + TIMEOUT)
    assert [record["frame_seq"] for record in receiver.records()] == seqs

    check_contents(receiver, simulated)


def test_ctrl_c_with_frames_outstanding_delivers_them_then_exits(server: ServerProcess, control: ControlClient,
                                                                 start_receiver: Callable[..., Receiver]) -> None:
    receiver = start_receiver(queue_size=1, delay=1.0)
    wait_for_data_client(control)

    count = buffers_total(control)
    seqs = [capture(control, 800 + i) for i in range(count)]

    server.interrupt()

    assert server.wait(count * 1.0 + SHUTDOWN_TIMEOUT) == 0, "the server didn't exit cleanly after draining"
    assert receiver.wait_for(count)
    assert [record["frame_seq"] for record in receiver.records()] == seqs

    assert "All frames delivered" in server.read_log()


def test_ctrl_c_twice_without_a_data_client_exits_and_names_the_frames_left(server: ServerProcess,
                                                                            control: ControlClient) -> None:
    image_ids = [4401, 4402]

    for image_id in image_ids:
        capture(control, image_id)

    # The first Ctrl-C waits for a data client that never comes; the second gives up.
    server.interrupt()
    assert server.wait(1.0) is None, "the server exited without waiting for its frames"

    server.interrupt()
    assert server.wait(SHUTDOWN_TIMEOUT) is not None, "the second Ctrl-C didn't make the server exit"

    log = server.read_log()

    assert f"Forced exit: {len(image_ids)} frame(s) not delivered, image IDs: 4401 4402" in log
