"""End-to-end tests of the preview: client_api's PreviewClient and the preview commands against the server.

On the Raspberry Pi these run against the real server and camera (./run_end_to_end_tests.sh); on a PC, against
server_sim in WSL (py -3.13 -m pytest tests). Each test starts its own server.
"""

from __future__ import annotations

import time
from collections.abc import Callable

import pytest

from client_api import (CONNECTED, CommandError, ConnectionConfig, ConnectionEvent, ControlClient, DataClient,
                        MessageEvent, MessageStatus, PreviewClient, PreviewFrame, TimeoutError)
from client_api.protocol import JPEG_FOURCC
from conftest import TIMEOUT, Closeable, Collected, eventually, status

PREVIEW_SIZE = (640, 480)

# The preview's frame period: a longer exposure is previewed at this, with the gain raised to match.
PREVIEW_FRAME_US = 25_000

# How long a settings change may take to show in the preview, which takes no throwaway frames.
SETTINGS_TIMEOUT = 5.0


@pytest.fixture
def new_preview_client(config: ConnectionConfig, to_close: list[Closeable]) -> Callable[[], PreviewClient]:
    """Make and connect a preview client."""

    def make() -> PreviewClient:
        client = PreviewClient(config)
        to_close.append(client)

        client.start()
        assert client.wait_connected(TIMEOUT), "the preview client didn't connect"

        return client

    return make


def start_preview(control: ControlClient) -> None:
    reply = control.preview_start().result(TIMEOUT)

    assert reply.status == MessageStatus.OK and reply.text == "Preview started"


def stop_preview(control: ControlClient) -> None:
    reply = control.preview_stop().result(TIMEOUT)

    assert reply.status == MessageStatus.OK and reply.text == "Preview stopped"


def check_preview_frame(frame: PreviewFrame) -> None:
    """A whole JPEG of the preview's size."""

    assert (frame.width, frame.height) == PREVIEW_SIZE
    assert frame.pixel_format == JPEG_FOURCC
    assert frame.jpeg[:2] == b"\xff\xd8" and frame.jpeg[-2:] == b"\xff\xd9"


def drain(preview: PreviewClient) -> None:
    """Take any frame still waiting from before the preview stopped."""

    while True:
        try:
            preview.wait_for_preview(0.5)
        except TimeoutError:
            return


def test_preview_frames_are_whole_jpegs_and_captures_wait_for_the_preview_to_stop(
        control: ControlClient, data: DataClient, new_preview_client: Callable[[], PreviewClient]) -> None:

    preview = new_preview_client()

    # Nothing is sent in capture mode.
    with pytest.raises(TimeoutError):
        preview.wait_for_preview(1.0)

    start_preview(control)

    values = status(control)
    assert (values["mode"], values["buffers_total"]) == ("preview", "0")

    frame = preview.wait_for_preview(TIMEOUT)
    check_preview_frame(frame)

    # Captures are refused, and none is made.
    with pytest.raises(CommandError, match="preview running"):
        control.capture(1).result(TIMEOUT)

    stop_preview(control)
    assert status(control)["mode"] == "capture"

    drain(preview)

    with pytest.raises(TimeoutError):
        preview.wait_for_preview(1.0)

    # Captures work again.
    reply = control.capture(2).result(TIMEOUT)
    received = data.wait_for_frame(timeout=TIMEOUT)

    assert (received.image_id, received.frame_seq) == (2, reply.frame_seq)


def test_preview_frames_decode_to_images(control: ControlClient,
                                         new_preview_client: Callable[[], PreviewClient]) -> None:
    pytest.importorskip("cv2")

    preview = new_preview_client()
    start_preview(control)

    image = preview.wait_for_preview(TIMEOUT).to_rgb()

    assert image.shape == (PREVIEW_SIZE[1], PREVIEW_SIZE[0], 3)


def test_preview_is_refused_while_raw_frames_wait_then_starts_once_they_arrive(
        control: ControlClient, new_data_client: Callable[[], DataClient],
        new_preview_client: Callable[[], PreviewClient]) -> None:

    # No data client yet, so the frame waits at the server.
    control.capture(1).result(TIMEOUT)

    with pytest.raises(CommandError, match="not yet delivered"):
        control.preview_start().result(TIMEOUT)

    data = new_data_client()
    assert data.wait_for_frame(timeout=TIMEOUT).image_id == 1
    assert eventually(lambda: status(control)["ready"] == "0" and status(control)["in_flight"] == "0")

    preview = new_preview_client()
    start_preview(control)

    check_preview_frame(preview.wait_for_preview(TIMEOUT))


def test_long_exposures_are_previewed_at_the_frame_period_with_the_gain_raised(
        control: ControlClient, new_preview_client: Callable[[], PreviewClient]) -> None:

    control.set_exposure(100_000).result(TIMEOUT)
    control.set_gain(2.0).result(TIMEOUT)

    preview = new_preview_client()
    start_preview(control)

    # As bright as the capture would be: exposure x gain is kept, to within the sensor's rounding.
    def matches(frame: PreviewFrame) -> bool:
        return frame.exposure <= PREVIEW_FRAME_US and abs(frame.exposure * frame.gain - 200_000) < 10_000

    deadline = time.monotonic() + SETTINGS_TIMEOUT
    frame = preview.wait_for_preview(TIMEOUT)

    while not matches(frame):
        assert time.monotonic() < deadline, f"the preview is at {frame.exposure} us, gain {frame.gain:.2f}"
        frame = preview.wait_for_preview(TIMEOUT)

    # A short exposure is previewed as it is.
    control.set_exposure(10_000).result(TIMEOUT)

    deadline = time.monotonic() + SETTINGS_TIMEOUT
    frame = preview.wait_for_preview(TIMEOUT)

    while not (abs(frame.exposure - 10_000) < 500 and abs(frame.gain - 2.0) < 0.1):
        assert time.monotonic() < deadline, f"the preview is at {frame.exposure} us, gain {frame.gain:.2f}"
        frame = preview.wait_for_preview(TIMEOUT)


def test_message_clients_are_told_the_mode_after_each_reply(control: ControlClient, listened: Collected) -> None:

    for command, event in ((control.preview_start, MessageEvent.PREVIEW_STARTED),
                           (control.preview_stop, MessageEvent.PREVIEW_STOPPED)):

        request_id = command().result(TIMEOUT).request_id

        reply = listened.wait_for(f"the reply to request {request_id}",
                                  lambda m: m.client_id == control.client_id and m.request_id == request_id)
        announced = listened.wait_for(event.name, lambda m: m.event == event)

        assert listened.index(reply) < listened.index(announced)


def test_preview_clients_stay_connected_across_switches_and_each_get_frames(
        control: ControlClient, new_preview_client: Callable[[], PreviewClient]) -> None:

    first = new_preview_client()
    second = new_preview_client()

    events: list[ConnectionEvent] = []
    first.on_connection(events.append)

    for _ in range(2):

        start_preview(control)

        check_preview_frame(first.wait_for_preview(TIMEOUT))
        check_preview_frame(second.wait_for_preview(TIMEOUT))

        stop_preview(control)

        drain(first)
        drain(second)

    # Connected once, before the listener was added, and never dropped since.
    assert [event.state for event in events if event.state != CONNECTED] == []
    assert first.connected and second.connected
