"""PreviewClient and the preview commands against the fake server."""

import sys
import threading
import time
from collections.abc import Callable

import numpy as np
import pytest

from client_api import (CONNECTED, DISCONNECTED, CommandError, ConnectionEvent, ControlClient, DataClient,
                        MessageClient, MessageEvent, PreviewClient, PreviewFrame, TimeoutError,
                        UnsupportedFormatError, parse_status_text)
from client_api.protocol import JPEG_FOURCC
from client_api.tests.fake_server import FakeServer
from client_api.tests.util import wait_until

MakePreview = Callable[[], PreviewClient]
MakeData = Callable[[int], DataClient]

# Not a decodable image: the API passes the bytes on as they are unless asked to decode them.
FAKE_JPEG = b"\xff\xd8 not really a JPEG \xff\xd9"


def connected_preview(server: FakeServer, make_preview: MakePreview, expected_clients: int = 1) -> PreviewClient:
    """Start a PreviewClient and wait until the server has it, so no published frame can miss it."""

    preview = make_preview().start()

    assert preview.wait_connected(5)
    wait_until(lambda: server.preview_client_count() == expected_clients)

    return preview


def publish(server: FakeServer, count: int, jpeg: bytes = FAKE_JPEG) -> list[int]:
    """Publish ``count`` frames, far enough apart that the client reads each one."""

    seqs: list[int] = []

    for _ in range(count):

        seq = server.publish_preview(jpeg)
        assert seq is not None
        seqs.append(seq)

        time.sleep(0.05)

    return seqs


def started(control: ControlClient) -> None:
    assert control.preview_start().result(5).text == "Preview started"


# --- the commands ---

def test_preview_start_and_stop_reply_then_announce_the_mode(control: ControlClient) -> None:

    assert control.preview_start().result(5).text == "Preview started"
    assert control.wait_for_message(5, lambda m: m.event == MessageEvent.PREVIEW_STARTED).text == "Preview started"
    assert parse_status_text(control.status().result(5).text)["mode"] == "preview"

    # Asking again changes nothing.
    assert control.preview_start().result(5).text == "Preview already running"

    assert control.preview_stop().result(5).text == "Preview stopped"
    assert control.wait_for_message(5, lambda m: m.event == MessageEvent.PREVIEW_STOPPED).text == "Preview stopped"
    assert parse_status_text(control.status().result(5).text)["mode"] == "capture"

    assert control.preview_stop().result(5).text == "Preview not running"


def test_captures_are_refused_while_previewing(control: ControlClient) -> None:
    started(control)

    with pytest.raises(CommandError, match="preview running"):
        control.capture(1).result(5)

    control.preview_stop().result(5)

    assert control.capture(2).result(5).text == "Capture requested"


def test_preview_start_is_refused_while_raw_frames_wait(server: FakeServer, control: ControlClient,
                                                       make_data: MakeData) -> None:

    # No data client, so the frame waits at the server.
    control.capture(1).result(5)

    with pytest.raises(CommandError, match="1 raw frames not yet delivered"):
        control.preview_start().result(5)

    # Once it is delivered, the preview can start.
    data = make_data(4).start()
    assert data.wait_for_frame(timeout=5).image_id == 1
    wait_until(lambda: server.pending_count() == 0)

    started(control)


def test_a_new_message_client_is_told_the_preview_is_running(control: ControlClient,
                                                            connect_listener: Callable[[], MessageClient]) -> None:
    started(control)

    listener = connect_listener()

    first = listener.wait_for_message(5)
    second = listener.wait_for_message(5)

    assert (first.event, second.event) == (MessageEvent.CAMERA_AVAILABLE, MessageEvent.PREVIEW_STARTED)


# --- receiving frames ---

def test_preview_frames_arrive_with_their_header(server: FakeServer, control: ControlClient,
                                                 make_preview: MakePreview) -> None:
    started(control)
    preview = connected_preview(server, make_preview)

    seq = server.publish_preview(FAKE_JPEG, width=640, height=480)
    frame = preview.wait_for_preview(5)

    assert frame.preview_seq == seq
    assert (frame.width, frame.height, frame.pixel_format) == (640, 480, JPEG_FOURCC)
    assert (frame.exposure, frame.gain) == (10000, 2.0)
    assert frame.jpeg == FAKE_JPEG
    assert frame.timestamp > 0


def test_nothing_arrives_in_capture_mode(server: FakeServer, make_preview: MakePreview) -> None:
    preview = connected_preview(server, make_preview)

    assert server.publish_preview(FAKE_JPEG) is None

    with pytest.raises(TimeoutError):
        preview.wait_for_preview(0.3)


def test_long_exposures_are_previewed_shorter_at_a_higher_gain(server: FakeServer, control: ControlClient,
                                                               make_preview: MakePreview) -> None:
    control.set_exposure(100000).result(5)
    control.set_gain(2.0).result(5)
    started(control)

    preview = connected_preview(server, make_preview)
    server.publish_preview(FAKE_JPEG)

    frame = preview.wait_for_preview(5)

    assert (frame.exposure, frame.gain) == (25000, 8.0)


def test_wait_for_preview_gives_the_newest_frame_only(server: FakeServer, control: ControlClient,
                                                      make_preview: MakePreview) -> None:
    started(control)
    preview = connected_preview(server, make_preview)

    seqs = publish(server, 5)
    time.sleep(0.2)

    assert preview.wait_for_preview(5).preview_seq == seqs[-1]

    # The older ones were replaced, not kept.
    with pytest.raises(TimeoutError):
        preview.wait_for_preview(0.3)


def test_a_slow_listener_skips_to_the_newest_frame(server: FakeServer, control: ControlClient,
                                                   make_preview: MakePreview) -> None:
    started(control)

    preview = make_preview()
    received: list[int] = []
    entered = threading.Event()
    release = threading.Event()

    def slow(frame: PreviewFrame) -> None:
        received.append(frame.preview_seq)
        entered.set()
        release.wait(5)

    preview.on_preview(slow)
    preview.start()
    assert preview.wait_connected(5)
    wait_until(lambda: server.preview_client_count() == 1)

    # The listener is busy with the first frame while four more arrive.
    first = publish(server, 1)
    assert entered.wait(5)

    later = publish(server, 4)
    time.sleep(0.2)

    release.set()
    wait_until(lambda: received[-1] == later[-1])

    assert received == first + [later[-1]]


def test_several_preview_clients_each_get_frames(server: FakeServer, control: ControlClient,
                                                 make_preview: MakePreview) -> None:
    started(control)

    first = connected_preview(server, make_preview, expected_clients=1)
    second = connected_preview(server, make_preview, expected_clients=2)

    seq = server.publish_preview(FAKE_JPEG)

    assert first.wait_for_preview(5).preview_seq == seq
    assert second.wait_for_preview(5).preview_seq == seq


def test_wait_for_preview_is_refused_while_a_listener_is_registered(make_preview: MakePreview) -> None:

    preview = make_preview()
    preview.on_preview(lambda frame: None)

    with pytest.raises(RuntimeError):
        preview.wait_for_preview(0.1)


# --- connections ---

def test_reconnects_after_the_connection_drops(server: FakeServer, control: ControlClient,
                                               make_preview: MakePreview) -> None:
    started(control)

    preview = make_preview()
    events: list[ConnectionEvent] = []
    preview.on_connection(events.append)
    preview.start()
    assert preview.wait_connected(5)
    wait_until(lambda: server.preview_client_count() == 1)

    server.drop_previews()

    wait_until(lambda: [event.state for event in events] == [CONNECTED, DISCONNECTED, CONNECTED])
    wait_until(lambda: server.preview_client_count() == 1)

    seq = server.publish_preview(FAKE_JPEG)
    assert preview.wait_for_preview(5).preview_seq == seq


def test_a_stream_out_of_sync_is_dropped_and_reconnected(server: FakeServer, control: ControlClient,
                                                         make_preview: MakePreview) -> None:
    started(control)

    preview = make_preview()
    events: list[ConnectionEvent] = []
    preview.on_connection(events.append)
    preview.start()
    assert preview.wait_connected(5)
    wait_until(lambda: server.preview_client_count() == 1)

    server.send_raw_preview(b"XXXX" * 12)

    wait_until(lambda: any(event.state == DISCONNECTED for event in events))
    assert "out of sync" in next(event.reason for event in events if event.state == DISCONNECTED)

    # Connected again, and frames arrive.
    wait_until(lambda: events[-1].state == CONNECTED and server.preview_client_count() == 1)

    seq = server.publish_preview(FAKE_JPEG)
    assert preview.wait_for_preview(5).preview_seq == seq


# --- decoding ---

def frame_with(jpeg: bytes, width: int, height: int) -> PreviewFrame:
    return PreviewFrame(preview_seq=0, timestamp=0, exposure=0, gain=0.0, width=width, height=height,
                        pixel_format=JPEG_FOURCC, jpeg=jpeg)


def test_to_bgr_and_to_rgb_decode_the_jpeg() -> None:
    cv2 = pytest.importorskip("cv2")

    # Pure red, in OpenCV's BGR order.
    image = np.zeros((8, 16, 3), dtype=np.uint8)
    image[..., 2] = 255

    ok, encoded = cv2.imencode(".jpg", image, [cv2.IMWRITE_JPEG_QUALITY, 100])
    assert ok

    frame = frame_with(encoded.tobytes(), 16, 8)

    bgr = frame.to_bgr()
    rgb = frame.to_rgb()

    assert bgr.shape == (8, 16, 3) and bgr.dtype == np.uint8
    assert abs(int(bgr[..., 2].mean()) - 255) < 4 and bgr[..., 0].mean() < 4
    np.testing.assert_array_equal(rgb, bgr[..., ::-1])


def test_a_bad_jpeg_raises_unsupported_format() -> None:
    pytest.importorskip("cv2")

    with pytest.raises(UnsupportedFormatError):
        frame_with(FAKE_JPEG, 16, 8).to_bgr()


def test_decoding_without_opencv_says_it_is_needed(monkeypatch: pytest.MonkeyPatch) -> None:

    # A None entry makes "import cv2" fail, as if OpenCV weren't installed.
    monkeypatch.setitem(sys.modules, "cv2", None)

    with pytest.raises(ImportError, match="OpenCV"):
        frame_with(FAKE_JPEG, 16, 8).to_rgb()
