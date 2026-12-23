"""A TCP proxy between a client and one server port, whose connections a test can cut at any moment.

Cutting closes both sides of every connection passing through, so the client and the server each see their
connection end, wherever the bytes on it had got to: in the middle of a frame, between a frame and its
acknowledgement, or between a command and its reply. The client then reconnects through the proxy as usual.
"""

from __future__ import annotations

import socket
import threading

BUFFER_BYTES = 256 * 1024


def close_quietly(sock: socket.socket) -> None:

    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass

    try:
        sock.close()
    except OSError:
        pass


class Proxy:
    """Listens on ``listen_port`` and forwards each connection to ``target_host``:``target_port``."""

    def __init__(self, listen_port: int, target_host: str, target_port: int) -> None:

        self.listen_port: int = listen_port
        self.target: tuple[str, int] = (target_host, target_port)
        self.cuts: int = 0

        self._listener = socket.create_server(("127.0.0.1", listen_port))
        self._listener.settimeout(0.2)

        # Every socket of every connection passing through, so cut() can close them all.
        self._lock = threading.Lock()
        self._sockets: set[socket.socket] = set()
        self._running = True

        self._thread = threading.Thread(target=self._accept_loop, name=f"proxy-{listen_port}", daemon=True)
        self._thread.start()

    def cut(self) -> None:
        """End every connection passing through now. New connections are accepted as before."""

        with self._lock:
            sockets = list(self._sockets)
            self._sockets.clear()
            self.cuts += 1

        for sock in sockets:
            close_quietly(sock)

    def close(self) -> None:
        self._running = False
        self.cut()

        close_quietly(self._listener)
        self._thread.join(5)

    def _accept_loop(self) -> None:

        while self._running:

            try:
                client, _ = self._listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return

            try:
                upstream = socket.create_connection(self.target, timeout=5)
            except OSError:
                close_quietly(client)
                continue

            client.settimeout(None)
            upstream.settimeout(None)

            with self._lock:
                self._sockets.update((client, upstream))

            for source, destination in ((client, upstream), (upstream, client)):
                threading.Thread(target=self._pump, args=(source, destination), daemon=True).start()

    def _pump(self, source: socket.socket, destination: socket.socket) -> None:
        """Copy one direction until either side ends, then end both."""

        try:
            while True:

                data = source.recv(BUFFER_BYTES)

                if not data:
                    break

                destination.sendall(data)

        except OSError:
            pass

        with self._lock:
            self._sockets.discard(source)
            self._sockets.discard(destination)

        close_quietly(source)
        close_quietly(destination)
