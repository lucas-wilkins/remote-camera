"""DataClient against the fake server: ordering, acknowledgements, resends, back-pressure, loss."""

import time
from collections.abc import Callable

import numpy as np
import pytest

from client_api import (CLOSED, CommandError, ConnectionEvent, ControlClient, DataClient, Frame, FrameFailed,
                        FrameFailedError, FrameStatus, ListenerError, Message, RemoteCamera, ReplacedError,
                        TimeoutError)
from client_api.protocol import IMAGE_HEADER
from client_api.tests.conftest import Closeable
from client_api.tests.fake_server import FakeServer
from client_api.tests.util import api_threads, wait_until

MakeData = Callable[[int], DataClient]
Capture = Callable[[int], Message]


def test_frames_through_listener_in_order(server: FakeServer, make_data: MakeData, capture: Capture) -> None:
    data = make_data(4)
    frames: list[Frame] = []
    data.on_frame(frames.append)
    data.start()

    seqs = [capture(i).frame_seq for i in range(3)]
    wait_until(lambda: len(frames) == 3)

    assert [f.frame_seq for f in frames] == seqs
    assert [f.image_id for f in frames] == [0, 1, 2]

    for frame in frames:
        np.testing.assert_array_equal(frame.to_array(), server.expected_pixels(frame.frame_seq))
        assert (frame.width, frame.height, frame.stride) == (64, 4, 128)
        assert frame.exposure == 10000
        assert frame.gain == 2.0


def test_wait_for_frame_in_order_and_by_image_id(make_data: MakeData, capture: Capture) -> None:
    data = make_data(4).start()

    for i in (10, 11, 12):
        capture(i)

    assert data.wait_for_frame(image_id=12, timeout=5).image_id == 12
    assert data.wait_for_frame(timeout=5).image_id == 10
    assert data.wait_for_frame(timeout=5).image_id == 11

    with pytest.raises(TimeoutError):
        data.wait_for_frame(timeout=0.2)


def test_replaced_data_client_hands_out_what_it_has_then_stops(server: FakeServer, make_data: MakeData,
                                                              capture: Capture) -> None:
    first = make_data(4)
    closed: list[ConnectionEvent] = []
    first.on_connection(lambda event: closed.append(event) if event.state == CLOSED else None)
    first.start()

    # Two frames received by the first, and waiting for wait_for_frame().
    seqs = [capture(i).frame_seq for i in (20, 21)]
    wait_until(lambda: server.frames_delivered == 2)

    second = make_data(4)
    received: list[Frame] = []
    second.on_frame(received.append)
    second.start()

    reason = f"replaced by data client 0x{second.client_id:016X}"
    wait_until(lambda: first.replaced)

    # What it already had still comes out, in order; after that, it says why there's nothing more.
    assert [first.wait_for_frame(timeout=5).frame_seq for _ in seqs] == seqs

    with pytest.raises(ReplacedError, match=reason):
        first.wait_for_frame(timeout=5)

    assert [event.reason for event in closed] == [reason]

    # It doesn't come back: the next frame goes to the second.
    time.sleep(2)

    later = capture(22).frame_seq
    wait_until(lambda: [frame.frame_seq for frame in received] == [later])

    assert second.connected and not second.replaced


def test_wait_for_frame_refused_with_listeners(make_data: MakeData) -> None:
    data = make_data(4)
    data.on_frame(lambda f: None)

    with pytest.raises(RuntimeError):
        data.wait_for_frame(timeout=0)


def test_ack_only_after_queued_and_full_queue_holds_back(server: FakeServer, make_data: MakeData,
                                                         capture: Capture) -> None:
    data = make_data(1).start()

    for i in range(3):
        capture(i)

    wait_until(lambda: server.acks_received == 1)
    time.sleep(0.5)

    # Frame 0 is queued and acknowledged. Frame 1 has arrived but waits for space, unacknowledged.
    assert server.acks_received == 1
    assert server.pending_count() == 2

    received = [data.wait_for_frame(timeout=5).image_id for _ in range(3)]
    assert received == [0, 1, 2]

    wait_until(lambda: server.acks_received == 3 and server.pending_count() == 0)


def test_lost_ack_resend_is_acknowledged_and_skipped(server: FakeServer, make_data: MakeData,
                                                     capture: Capture) -> None:
    data = make_data(4).start()
    server.lose_next_ack()

    seq = capture(5).frame_seq
    frame = data.wait_for_frame(timeout=5)
    assert (frame.frame_seq, frame.attempt) == (seq, 0)

    # The resend was acknowledged too, but not handed on a second time.
    wait_until(lambda: server.acks_received == 2 and server.pending_count() == 0)

    with pytest.raises(TimeoutError):
        data.wait_for_frame(timeout=0.3)


def test_repeated_image_id_frames_are_both_kept(make_data: MakeData, capture: Capture) -> None:
    data = make_data(4).start()

    first = capture(7).frame_seq
    second = capture(7).frame_seq
    assert first != second

    got = [data.wait_for_frame(timeout=5) for _ in range(2)]
    assert [f.frame_seq for f in got] == [first, second]
    assert [f.image_id for f in got] == [7, 7]


@pytest.mark.parametrize("cut", [20, IMAGE_HEADER.size + 100], ids=["in-header", "in-body"])
def test_drop_partway_through_frame(server: FakeServer, make_data: MakeData, capture: Capture, cut: int) -> None:
    data = make_data(4).start()

    server.cut_next_frame_at(cut)
    seq = capture(cut).frame_seq

    frame = data.wait_for_frame(timeout=5)
    assert (frame.frame_seq, frame.attempt) == (seq, 1)
    np.testing.assert_array_equal(frame.to_array(), server.expected_pixels(seq))

    with pytest.raises(TimeoutError):
        data.wait_for_frame(timeout=0.3)


def test_failed_frame_raises_from_wait(server: FakeServer, make_data: MakeData, capture: Capture) -> None:
    """With no on_frame_failed listener, wait_for_frame raises."""

    data = make_data(4).start()
    server.fail_next_capture(FrameStatus.CAMERA_ERROR)
    capture(3)

    with pytest.raises(FrameFailedError) as caught:
        data.wait_for_frame(timeout=5)

    assert caught.value.failure.status == FrameStatus.CAMERA_ERROR
    wait_until(lambda: server.pending_count() == 0)


def test_failed_frame_goes_to_listener(server: FakeServer, make_data: MakeData, capture: Capture) -> None:
    data = make_data(4)
    failures: list[FrameFailed] = []
    data.on_frame_failed(failures.append)
    data.start()

    server.fail_next_capture(FrameStatus.CANCELLED)
    capture(4)

    wait_until(lambda: len(failures) == 1)
    assert (failures[0].image_id, failures[0].status) == (4, FrameStatus.CANCELLED)
    wait_until(lambda: server.pending_count() == 0)


def test_dispatcher_survives_raising_listener(make_data: MakeData, capture: Capture) -> None:
    data = make_data(4)
    frames: list[Frame] = []
    errors: list[ListenerError] = []

    def bad(frame: Frame) -> None:
        if frame.image_id == 0:
            raise ValueError("listener bug")

    data.on_frame(bad)
    data.on_frame(frames.append)
    data.on_error(errors.append)
    data.start()

    capture(0)
    capture(1)

    wait_until(lambda: len(frames) == 2)
    wait_until(lambda: len(errors) == 1)
    assert isinstance(errors[0].exception, ValueError)


def test_close_leaves_unacknowledged_frame_with_server(server: FakeServer, make_data: MakeData,
                                                       capture: Capture) -> None:
    data = make_data(1).start()

    capture(0)
    capture(1)
    wait_until(lambda: server.acks_received == 1)

    data.close()

    assert data.wait_for_frame(timeout=1).image_id == 0   # still available after close
    assert server.pending_count() == 1

    replacement = make_data(4).start()
    assert replacement.wait_for_frame(timeout=5).image_id == 1


def test_no_threads_left_after_close(server: FakeServer, make_data: MakeData, capture: Capture) -> None:
    # The capture fixture has already connected a control client, so its threads are in "before".
    before = set(api_threads())

    data = make_data(1)
    data.on_frame(lambda f: time.sleep(0.2))
    data.start()

    for i in range(3):
        capture(i)
    wait_until(lambda: server.acks_received >= 1)

    data.close()

    # The control client is still running; no data-client thread may be left.
    wait_until(lambda: not [t for t in set(api_threads()) - before if t.name.startswith("client_api-data")],
               timeout=3)


def test_remote_camera(server: FakeServer) -> None:
    with RemoteCamera(server.config()) as cam:
        assert cam.wait_connected(5)

        handle = cam.control.capture()
        handle.result(5)

        frame = cam.data.wait_for_frame(image_id=handle.image_id, timeout=5)
        assert frame.image_id == handle.image_id


CAPTURES = 1000


def test_every_capture_received_exactly_once(server: FakeServer, to_close: list[Closeable]) -> None:
    """1000 captures with random connection cuts and lost acknowledgements: each arrives exactly once."""

    server.random_faults(seed=1234, p_cut=0.05, p_lose_ack=0.05)

    control = ControlClient(server.config())
    data = DataClient(server.config(), queue_size=2)
    to_close.extend([control, data])

    received: list[Frame] = []
    data.on_frame(received.append)

    control.start()
    data.start()
    assert control.wait_connected(5)

    # Capture until 1000 have been accepted, waiting whenever all buffers are in use.
    accepted: list[int] = []
    deadline = time.monotonic() + 120

    while len(accepted) < CAPTURES:
        assert time.monotonic() < deadline, "captures took too long"

        try:
            reply = control.capture(image_id=len(accepted) % 50).result(5)   # image_ids repeat
        except CommandError:
            time.sleep(0.002)
            continue

        accepted.append(reply.frame_seq)

    wait_until(lambda: len(received) >= CAPTURES, timeout=120)
    time.sleep(0.3)

    seqs = [f.frame_seq for f in received]
    assert len(seqs) == CAPTURES, "a frame was received twice"
    assert seqs == accepted, "frames missing or out of order"
    assert server.data_connections > 20, "the faults didn't happen"

    for frame in received[:: 97]:
        np.testing.assert_array_equal(frame.to_array(), server.expected_pixels(frame.frame_seq))
