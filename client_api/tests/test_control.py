"""ControlClient and MessageClient against the fake server."""

import time
from collections.abc import Callable

import pytest

from client_api import (CLOSED, CONNECTED, RECONNECTING, CommandError, ConnectionEvent, ControlClient,
                        ListenerError, MessageClient, MessageEvent, MessageStatus, NotConnectedError, ProtocolError,
                        ReplacedError, SocketName, parse_status_text)
from client_api.events import Message
from client_api.tests.conftest import Closeable
from client_api.tests.fake_server import FakeServer
from client_api.tests.util import api_threads, wait_until


def test_commands_and_replies(control: ControlClient) -> None:
    reply = control.set_exposure(20000).result(5)
    assert reply.status == MessageStatus.OK
    assert reply.client_id == control.client_id

    control.set_gain(4.0).result(5)

    status = parse_status_text(control.status().result(5).text)
    assert status["exposure_us"] == "20000"
    assert float(status["gain"]) == 4.0


def test_capture_reply_carries_ids(control: ControlClient) -> None:
    handle = control.capture(image_id=0)
    reply = handle.result(5)
    assert handle.image_id == 0
    assert reply.image_id == 0
    assert reply.request_id != 0

    random_handle = control.capture()
    assert random_handle.result(5).image_id == random_handle.image_id


def test_error_reply_raises_command_error(server: FakeServer, control: ControlClient) -> None:
    server.reject_reason = "no camera"

    with pytest.raises(CommandError) as caught:
        control.capture(1).result(5)

    assert caught.value.message.text == "no camera"


def test_replies_for_another_client_are_ignored(server: FakeServer, control: ControlClient) -> None:
    server.suppress_replies = True
    handle = control.status()

    other = control.client_id ^ 1
    control._on_wire_message(Message("not yours", MessageStatus.OK, MessageEvent.NONE, other,
                                     handle.request_id, 0, 0))
    assert not handle.done()

    control._on_wire_message(Message("yours", MessageStatus.OK, MessageEvent.NONE, control.client_id,
                                     handle.request_id, 0, 0))
    assert handle.result(1).text == "yours"


def test_not_connected(server: FakeServer, to_close: list[Closeable]) -> None:
    client = ControlClient(server.config(control_port=1, message_port=1))
    to_close.append(client)
    client.start()

    with pytest.raises(NotConnectedError):
        client.status()


def test_pending_command_fails_when_connection_drops(server: FakeServer, control: ControlClient) -> None:
    events: list[ConnectionEvent] = []
    control.on_connection(events.append)

    server.suppress_replies = True
    handle = control.status()
    server.drop_control()

    with pytest.raises(NotConnectedError):
        handle.result(5)

    # Dropping the control socket takes the message socket down too, and both come back.
    def states(name: SocketName) -> list[str]:
        # The listener may also see the first CONNECTED, if it was still being dispatched.
        found = [e.state for e in events if e.socket == name]
        return found[1:] if found[:1] == ["connected"] else found

    server.suppress_replies = False
    wait_until(lambda: states("control") == states("message") == ["disconnected", "connected"])
    wait_until(lambda: server.message_client_count() == 1)

    control.status().result(5)

    # No bouncing: each socket dropped once and reconnected once. Coming back with the same
    # client_id is not being replaced.
    assert states("control") == ["disconnected", "connected"]
    assert states("message") == ["disconnected", "connected"]
    assert not control.replaced


def test_replaced_client_stops_for_good(server: FakeServer,
                                        connect_control: Callable[[], ControlClient]) -> None:
    first = connect_control()

    events: list[ConnectionEvent] = []
    first.on_connection(events.append)

    # A command still waiting for its reply when the takeover happens.
    server.suppress_replies = True
    waiting = first.status()

    second = connect_control()
    server.suppress_replies = False

    # The first is told, and closes both sockets with the new client named as the reason.
    reason = f"replaced by control client 0x{second.client_id:016X}"

    with pytest.raises(ReplacedError, match=reason):
        waiting.result(5)

    wait_until(lambda: {e.socket for e in events if e.state == CLOSED} == {"control", "message"})

    assert first.replaced
    assert all(e.reason == reason for e in events if e.state == CLOSED)

    with pytest.raises(ReplacedError):
        first.status()

    # It doesn't come back to take the port: the second keeps it.
    time.sleep(2)

    assert second.connected
    assert not second.replaced
    assert [e.state for e in events if e.socket == "control"][-1] == CLOSED

    second.status().result(5)


def test_wrong_server_version_rejected(server: FakeServer, to_close: list[Closeable]) -> None:
    server.hello_version = 2

    events: list[ConnectionEvent] = []
    client = ControlClient(server.config())
    to_close.append(client)
    client.on_connection(events.append)
    client.start()

    wait_until(lambda: any(e.state == RECONNECTING and "version 2" in e.reason for e in events))

    assert not client.connected
    assert not any(e.state == CONNECTED for e in events)
    assert ProtocolError.__name__ in next(e.reason for e in events if e.state == RECONNECTING)


def test_camera_state_sent_first(connect_listener: Callable[[], MessageClient]) -> None:
    listener = connect_listener()

    first = listener.wait_for_message(timeout=5)

    assert first.event == MessageEvent.CAMERA_AVAILABLE


def test_several_message_clients_see_everything_in_order(server: FakeServer,
                                                         connect_listener: Callable[[], MessageClient],
                                                         control: ControlClient) -> None:
    listeners = [connect_listener() for _ in range(3)]
    wait_until(lambda: server.message_client_count() == 4)

    received: list[list[str]] = [[] for _ in range(len(listeners) + 1)]

    def collector(texts: list[str]) -> Callable[[Message], None]:
        def collect(message: Message) -> None:
            # Skip the camera-state message each client got on connecting.
            if message.event == MessageEvent.NONE:
                texts.append(message.text)
        return collect

    for client, texts in zip(listeners, received):
        client.on_message(collector(texts))
    control.on_message(collector(received[-1]))

    for i in range(50):
        server.push_message(f"m{i}")
    control.status().result(5)

    wait_until(lambda: all(len(texts) == 51 for texts in received))

    expected = [f"m{i}" for i in range(50)]
    for texts in received:
        assert texts[:50] == expected


def test_listener_error_is_reported_and_dispatcher_survives(server: FakeServer,
                                                            connect_listener: Callable[[], MessageClient]) -> None:
    listener = connect_listener()
    errors: list[ListenerError] = []
    texts: list[str] = []

    def bad(message: Message) -> None:
        raise RuntimeError("boom")

    listener.on_message(bad)
    listener.on_message(lambda m: texts.append(m.text))
    listener.on_error(errors.append)

    wait_until(lambda: server.message_client_count() == 1)
    server.push_message("one")
    server.push_message("two")

    wait_until(lambda: "two" in texts)
    assert len(errors) >= 2
    assert isinstance(errors[0].exception, RuntimeError)


def test_no_threads_left_after_close(connect_control: Callable[[], ControlClient],
                                     connect_listener: Callable[[], MessageClient]) -> None:
    before = set(api_threads())

    control = connect_control()
    listener = connect_listener()
    control.close()
    listener.close()

    wait_until(lambda: set(api_threads()) <= before, timeout=3)
