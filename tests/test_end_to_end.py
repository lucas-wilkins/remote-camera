"""End-to-end tests: client_api talking to the server, over real sockets.

On the Raspberry Pi these run against the real server and camera (./run_end_to_end_tests.sh); on a PC, against
server_sim in WSL (py -3.13 -m pytest tests). Each test starts its own server.

They check what a user of the API relies on: frames arrive whole, once each, in capture order, with the settings
asked for (the server takes throwaway frames while a new exposure or gain reaches the sensor); replies and events
reach message clients; frames are held, not lost, while no data client is connected; and the clients carry on after
the server restarts.
"""

from __future__ import annotations

import time
from collections.abc import Callable

import numpy as np
import pytest

from client_api import (CLOSED, CommandError, ConnectionEvent, ControlClient, DataClient, Frame, Message,
                        MessageEvent, MessageStatus, RemoteCamera, ReplacedError)
from client_api.transport import ConnectionConfig
from conftest import TIMEOUT, Closeable, Collected, ServerProcess, eventually, status, wait_for_camera

# Long enough that the server's throwaway frames are still in the camera when the next command arrives.
LONG_EXPOSURE_US = 300_000
SETTLING_TIMEOUT = 10.0


def capture(control: ControlClient, image_id: int) -> Message:
    """Capture, and return the server's OK reply."""

    reply = control.capture(image_id).result(TIMEOUT)

    assert reply.status == MessageStatus.OK
    assert reply.image_id == image_id and reply.frame_seq != 0

    return reply


def check_frame(frame: Frame, reply: Message) -> None:
    """The frame is the one this reply was for, and is whole and readable."""

    assert frame.image_id == reply.image_id
    assert frame.frame_seq == reply.frame_seq
    assert len(frame.data) > 0
    assert frame.width > 0 and frame.height > 0 and frame.stride > 0

    array = frame.to_array()
    bit_depth = frame.bit_depth

    assert array.shape == (frame.height, frame.width)
    assert bit_depth is not None and int(array.max()) < 2 ** bit_depth


def buffers_total(control: ControlClient) -> int:
    return int(status(control)["buffers_total"])


def all_buffers_free(control: ControlClient) -> bool:
    values = status(control)

    return values["buffers_free"] == values["buffers_total"]


def settling(control: ControlClient) -> int:
    """How many buffers are lent for throwaway frames, from STATUS."""

    return int(status(control)["settling"])


def has_settings(frame: Frame, exposure_us: int, gain: float) -> bool:
    """The frame was taken with these settings. The sensor rounds the exposure to whole lines and the gain to its
    own steps."""

    return abs(frame.exposure - exposure_us) <= max(200, exposure_us // 50) and abs(frame.gain - gain) <= 0.1


def set_settings(control: ControlClient, exposure_us: int, gain: float) -> None:
    assert control.set_exposure(exposure_us).result(TIMEOUT).status == MessageStatus.OK
    assert control.set_gain(gain).result(TIMEOUT).status == MessageStatus.OK


def test_status_reports_the_camera_and_buffers(control: ControlClient, data: DataClient) -> None:
    values = status(control)

    assert values["camera"] == "available"
    assert int(values["buffers_total"]) >= 1
    assert values["buffers_free"] == values["buffers_total"]
    assert values["data_client"] == "connected"


def test_remote_camera_captures_and_receives_frames(config: ConnectionConfig) -> None:
    # The only control client: a second one would take the control port from it (newest wins).
    with RemoteCamera(config) as camera:
        assert camera.wait_connected(TIMEOUT)
        wait_for_camera(camera.control)

        for image_id in range(100, 110):
            reply = capture(camera.control, image_id)
            frame = camera.data.wait_for_frame(timeout=TIMEOUT)

            check_frame(frame, reply)
            assert frame.attempt == 0


def test_a_capture_straight_after_a_settings_change_has_the_new_settings(control: ControlClient,
                                                                         data: DataClient) -> None:
    for image_id, (exposure_us, gain) in enumerate(((5_000, 1.0), (20_000, 2.5), (8_000, 4.0)), start=1):
        set_settings(control, exposure_us, gain)

        reply = capture(control, image_id)
        frame = data.wait_for_frame(timeout=TIMEOUT)

        check_frame(frame, reply)
        assert has_settings(frame, exposure_us, gain), \
            f"asked for {exposure_us} us at gain {gain}, taken with {frame.exposure} us at gain {frame.gain:.2f}"


def test_a_capture_while_settling_holds_the_only_free_buffer_is_accepted(
        control: ControlClient, new_data_client: Callable[[], DataClient]) -> None:

    # The sensor at a long exposure, so the throwaway frames below take a while.
    set_settings(control, LONG_EXPOSURE_US, 2.0)
    assert eventually(lambda: settling(control) == 0, SETTLING_TIMEOUT)

    # Every buffer but one holds a frame no data client has taken.
    total = buffers_total(control)
    replies = [capture(control, image_id) for image_id in range(600, 600 + total - 1)]

    # The throwaway frames start at once, on the one free buffer; a capture sent meanwhile waits, and isn't refused.
    set_settings(control, 5_000, 2.0)
    assert settling(control) == 1

    replies.append(capture(control, 699))

    data = new_data_client()
    frames = [data.wait_for_frame(timeout=TIMEOUT) for _ in replies]

    for frame, reply in zip(frames, replies):
        check_frame(frame, reply)

    assert has_settings(frames[-1], 5_000, 2.0)
    assert eventually(lambda: all_buffers_free(control))


def test_with_every_buffer_held_settling_waits_for_a_delivery(control: ControlClient,
                                                               new_data_client: Callable[[], DataClient]) -> None:
    total = buffers_total(control)
    replies = [capture(control, image_id) for image_id in range(700, 700 + total)]

    # No buffer can be lent, so settling waits, and captures are still refused for want of buffers.
    set_settings(control, 7_000, 2.0)
    assert settling(control) == 0

    with pytest.raises(CommandError, match="buffers in use"):
        control.capture(798).result(TIMEOUT)

    # The held frames keep the settings they were captured with; the next capture has the new ones.
    data = new_data_client()

    for reply in replies:
        frame = data.wait_for_frame(timeout=TIMEOUT)

        check_frame(frame, reply)
        assert has_settings(frame, 10_000, 2.0)

    reply = capture(control, 799)
    frame = data.wait_for_frame(timeout=TIMEOUT)

    check_frame(frame, reply)
    assert has_settings(frame, 7_000, 2.0)


def test_setting_a_value_it_already_has_takes_no_throwaway_frames(control: ControlClient) -> None:
    set_settings(control, LONG_EXPOSURE_US, 2.0)
    assert eventually(lambda: settling(control) == 0, SETTLING_TIMEOUT)

    # The same value: nothing to settle. A new one: throwaway frames, still running at the long exposure.
    assert control.set_exposure(LONG_EXPOSURE_US).result(TIMEOUT).status == MessageStatus.OK
    assert settling(control) == 0

    assert control.set_exposure(LONG_EXPOSURE_US - 50_000).result(TIMEOUT).status == MessageStatus.OK
    assert settling(control) > 0


def test_bad_settings_are_refused_before_they_are_sent(control: ControlClient) -> None:
    with pytest.raises(ValueError):
        control.set_exposure(0)

    with pytest.raises(ValueError):
        control.set_gain(-1.0)

    # The connection is still usable.
    assert status(control)["camera"] == "available"


def test_message_client_sees_each_reply_then_its_frame_events(control: ControlClient, data: DataClient,
                                                              listened: Collected) -> None:
    for image_id in range(200, 205):
        reply = capture(control, image_id)
        check_frame(data.wait_for_frame(timeout=TIMEOUT), reply)

        def is_reply(message: Message) -> bool:
            return message.client_id == control.client_id and message.request_id == reply.request_id

        def is_event(event: MessageEvent) -> Callable[[Message], bool]:
            return lambda message: message.event == event and message.frame_seq == reply.frame_seq

        seen = listened.wait_for("the reply", is_reply)
        captured = listened.wait_for("FRAME_CAPTURED", is_event(MessageEvent.FRAME_CAPTURED))
        delivered = listened.wait_for("FRAME_DELIVERED", is_event(MessageEvent.FRAME_DELIVERED))

        assert seen.status == MessageStatus.OK
        assert captured.image_id == image_id and delivered.image_id == image_id
        assert listened.index(seen) < listened.index(captured) < listened.index(delivered)


def test_frames_are_held_until_a_data_client_connects(control: ControlClient,
                                                      new_data_client: Callable[[], DataClient]) -> None:
    replies = [capture(control, image_id) for image_id in range(300, 300 + buffers_total(control))]

    data = new_data_client()

    for reply in replies:
        check_frame(data.wait_for_frame(timeout=TIMEOUT), reply)

    assert eventually(lambda: all_buffers_free(control))


def test_captures_are_refused_when_every_buffer_is_held_then_all_arrive(
        control: ControlClient, new_data_client: Callable[[], DataClient]) -> None:

    total = buffers_total(control)
    replies = [capture(control, image_id) for image_id in range(400, 400 + total)]

    # Every buffer holds a frame no data client has taken.
    with pytest.raises(CommandError, match="buffers in use"):
        control.capture(499).result(TIMEOUT)

    assert status(control)["buffers_free"] == "0"

    data = new_data_client()

    for reply in replies:
        check_frame(data.wait_for_frame(timeout=TIMEOUT), reply)

    assert eventually(lambda: all_buffers_free(control))


def test_the_same_image_id_twice_gives_two_frames(control: ControlClient, data: DataClient) -> None:
    first = capture(control, 7)
    second = capture(control, 7)

    assert first.frame_seq != second.frame_seq

    check_frame(data.wait_for_frame(timeout=TIMEOUT), first)
    check_frame(data.wait_for_frame(timeout=TIMEOUT), second)


def test_many_captures_lose_nothing(control: ControlClient, data: DataClient) -> None:
    seqs: list[int] = []
    received: list[int] = []

    for image_id in range(1000, 1050):
        seqs.append(capture(control, image_id).frame_seq)
        received.append(data.wait_for_frame(timeout=TIMEOUT).frame_seq)

    assert received == seqs
    assert eventually(lambda: all_buffers_free(control))


def test_clients_carry_on_after_the_server_restarts(server: ServerProcess, control: ControlClient,
                                                   data: DataClient) -> None:
    reply = capture(control, 500)
    check_frame(data.wait_for_frame(timeout=TIMEOUT), reply)

    assert server.stop() == 0
    assert eventually(lambda: not control.connected and not data.connected)

    # The clients reconnect by themselves once the server is back.
    server.start()

    assert control.wait_connected(TIMEOUT) and data.wait_connected(TIMEOUT)
    wait_for_camera(control)

    reply = capture(control, 501)
    frame = data.wait_for_frame(timeout=TIMEOUT)

    check_frame(frame, reply)
    assert isinstance(frame.to_array(), np.ndarray)


def test_a_second_control_program_takes_over_and_the_first_stops(control: ControlClient, config: ConnectionConfig,
                                                                   to_close: list[Closeable]) -> None:
    closed: list[ConnectionEvent] = []
    control.on_connection(lambda event: closed.append(event) if event.state == CLOSED else None)

    second = ControlClient(config)
    to_close.append(second)
    second.start()
    assert second.wait_connected(TIMEOUT), "the second control client didn't connect"

    # The first is told who replaced it, and closes both of its sockets for good.
    assert eventually(lambda: control.replaced), "the first control client was never told it was replaced"
    assert eventually(lambda: {event.socket for event in closed} == {"control", "message"})

    with pytest.raises(ReplacedError):
        control.status()

    # It doesn't come back: the second keeps the port, and its commands keep working.
    time.sleep(3)

    assert second.connected
    assert not second.replaced
    assert status(second)["camera"] == "available"


def test_a_second_data_program_takes_over_and_the_first_stops(control: ControlClient,
                                                                new_data_client: Callable[[], DataClient]) -> None:
    first = new_data_client()
    closed: list[ConnectionEvent] = []
    first.on_connection(lambda event: closed.append(event) if event.state == CLOSED else None)

    reply = capture(control, 1101)
    assert first.wait_for_frame(timeout=TIMEOUT).frame_seq == reply.frame_seq

    # A second data program connects: the first is told who replaced it, and stops for good.
    second = new_data_client()
    reason = f"replaced by data client 0x{second.client_id:016X}"

    assert eventually(lambda: first.replaced), "the first data client was never told it was replaced"

    with pytest.raises(ReplacedError, match=reason):
        first.wait_for_frame(timeout=TIMEOUT)

    assert [event.reason for event in closed] == [reason]

    # It doesn't come back: the next frame goes to the second.
    time.sleep(3)

    later = capture(control, 1102)
    assert second.wait_for_frame(timeout=TIMEOUT).frame_seq == later.frame_seq
    assert second.connected and not second.replaced
