"""Shared pytest fixtures: a fake v1 server, and clients connected to it that are closed after each test."""

from collections.abc import Callable, Iterator
from typing import Protocol

import pytest

from client_api import ControlClient, DataClient, Message, MessageClient, PreviewClient
from client_api.tests.fake_server import FakeServer


class Closeable(Protocol):

    def close(self) -> None: ...


@pytest.fixture
def server() -> Iterator[FakeServer]:
    server = FakeServer().start()

    yield server

    server.stop()


@pytest.fixture
def to_close(server: FakeServer) -> Iterator[list[Closeable]]:
    """Clients a test has made. They are closed, newest first, before the server stops."""

    clients: list[Closeable] = []

    yield clients

    for client in reversed(clients):
        client.close()


@pytest.fixture
def connect_control(server: FakeServer, to_close: list[Closeable]) -> Callable[[], ControlClient]:
    """Make a ControlClient, start it and wait until both its sockets are connected."""

    def connect() -> ControlClient:
        client = ControlClient(server.config())
        to_close.append(client)

        client.start()
        assert client.wait_connected(5)

        return client

    return connect


@pytest.fixture
def connect_listener(server: FakeServer, to_close: list[Closeable]) -> Callable[[], MessageClient]:
    """Make a MessageClient, start it and wait until it is connected."""

    def connect() -> MessageClient:
        client = MessageClient(server.config())
        to_close.append(client)

        client.start()
        assert client.wait_connected(5)

        return client

    return connect


@pytest.fixture
def control(connect_control: Callable[[], ControlClient]) -> ControlClient:
    return connect_control()


@pytest.fixture
def make_data(server: FakeServer, to_close: list[Closeable]) -> Callable[[int], DataClient]:
    """Make a DataClient with the given queue size. It isn't started, so listeners can be added first."""

    def make(queue_size: int) -> DataClient:
        client = DataClient(server.config(), queue_size=queue_size)
        to_close.append(client)

        return client

    return make


@pytest.fixture
def make_preview(server: FakeServer, to_close: list[Closeable]) -> Callable[[], PreviewClient]:
    """Make a PreviewClient. It isn't started, so listeners can be added first."""

    def make() -> PreviewClient:
        client = PreviewClient(server.config())
        to_close.append(client)

        return client

    return make


@pytest.fixture
def capture(control: ControlClient) -> Callable[[int], Message]:
    """Capture with the given image_id and return the server's reply."""

    def send(image_id: int) -> Message:
        return control.capture(image_id).result(5)

    return send
