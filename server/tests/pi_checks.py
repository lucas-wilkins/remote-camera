#!/usr/bin/env python3
"""Automated Pi checks for the server (docs/execution.md §6). Run on the Raspberry Pi, with the camera
attached and no other copy of the server running.

S1 checks:
  1. The message client is killed mid-session, and the server keeps running.
  2. The server is restarted straight after stopping, and binds (perhaps after a retry).
  3. SIGTERM and SIGINT (Ctrl-C) both shut it down cleanly, and the next run starts normally.

Until S2, the server can only shut down while every port is serving a client, so a client stays
connected on all three ports whenever the server is stopped.

Speaks today's protocol: a STATUS command is the single byte 0, and replies arrive as plain text on
the message port.
"""

from __future__ import annotations

import argparse
import signal
import socket
import struct
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

HOST = "127.0.0.1"
CONTROL_PORT = 10001
MESSAGE_PORT = 10002
DATA_PORT = 10003

STATUS = b"\x00"

STARTUP_TIMEOUT = 30.0      # camera setup, plus a bind retry or two
SHUTDOWN_TIMEOUT = 15.0
REPLY_TIMEOUT = 5.0


@dataclass
class Result:
    name: str
    passed: bool
    detail: str


class Server:
    """A server process, with everything it prints going to a log file."""

    def __init__(self, binary: Path, log_path: Path) -> None:
        self.log_path: Path = log_path
        self._log = open(log_path, "w")
        self.process: subprocess.Popen[bytes] = subprocess.Popen([str(binary)], stdout=self._log,
                                                                  stderr=subprocess.STDOUT)

    def alive(self) -> bool:
        return self.process.poll() is None

    def stop(self, sig: signal.Signals) -> int | None:
        """Send sig and wait for the process to exit. Returns its exit code, or None if it didn't exit in time,
        in which case it is killed."""

        self.process.send_signal(sig)

        try:
            return self.process.wait(SHUTDOWN_TIMEOUT)

        except subprocess.TimeoutExpired:
            self.kill()
            return None

        finally:
            self._log.close()

    def kill(self) -> None:
        if self.alive():
            self.process.kill()
            self.process.wait()

        self._log.close()

    def log_text(self) -> str:
        return self.log_path.read_text(errors="replace")


def connect(port: int, timeout: float) -> socket.socket:
    """Connect to a server port, retrying until it is listening or the timeout runs out."""

    deadline = time.monotonic() + timeout

    while True:
        try:
            return socket.create_connection((HOST, port), timeout=REPLY_TIMEOUT)

        except OSError:
            if time.monotonic() > deadline:
                raise

            time.sleep(0.2)


def port_in_use(port: int) -> bool:
    try:
        socket.create_connection((HOST, port), timeout=1).close()
        return True

    except OSError:
        return False


def close_abruptly(sock: socket.socket) -> None:
    """Close with a reset, as if the client program had been killed."""

    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    sock.close()


class Session:
    """One client on each of the three ports."""

    def __init__(self, server: Server, timeout: float) -> None:
        self.control: socket.socket = connect(CONTROL_PORT, timeout)
        self.message: socket.socket = connect(MESSAGE_PORT, timeout)
        self.data: socket.socket = connect(DATA_PORT, timeout)

        if not server.alive():
            raise RuntimeError("the server exited during startup")

    def status(self) -> str:
        """Send STATUS and return the reply from the message port."""

        self.control.sendall(STATUS)

        return self.message.recv(4096).decode(errors="replace")

    def close(self) -> None:
        for sock in (self.control, self.message, self.data):
            sock.close()


def stop_check(name: str, server: Server, session: Session, sig: signal.Signals, expected_text: str) -> Result:
    """Stop the server with sig while every port has a client, and check it exits cleanly."""

    code = server.stop(sig)
    session.close()

    if code is None:
        return Result(name, False, f"did not exit within {SHUTDOWN_TIMEOUT:.0f} s, so it was killed")

    if code != 0:
        return Result(name, False, f"exit code {code}")

    if expected_text not in server.log_text():
        return Result(name, False, f"exit code 0, but the log has no '{expected_text}' line")

    return Result(name, True, "exit code 0")


def start_check(name: str, binary: Path, log_path: Path) -> tuple[Result, Server, Session | None]:
    """Start the server and check all three ports accept clients and a STATUS gets a reply."""

    server = Server(binary, log_path)
    started = time.monotonic()

    try:
        session = Session(server, STARTUP_TIMEOUT)
        reply = session.status()

    except (OSError, RuntimeError) as error:
        return Result(name, False, f"not serving: {error}"), server, None

    seconds = time.monotonic() - started

    if not reply:
        return Result(name, False, "no reply to STATUS"), server, session

    retried = "retrying" in server.log_text()
    detail = f"serving after {seconds:.1f} s" + (", after a bind retry" if retried else "")

    return Result(name, True, detail), server, session


def message_client_killed_check(server: Server, session: Session) -> Result:
    """Kill the message client mid-session, then make the server write replies to the dead connection."""

    name = "1. message client killed mid-session; server keeps running"

    close_abruptly(session.message)

    # Each STATUS reply is written to the dead connection. Before S1 this raised SIGPIPE.
    try:
        for _ in range(5):
            session.control.sendall(STATUS)
            time.sleep(0.2)

    except OSError:
        pass  # the server has gone; reported below

    time.sleep(1.0)

    if not server.alive():
        return Result(name, False, f"server exited with code {server.process.returncode}")

    # Reconnecting may not be served until S2. Either way, keep a client on the message port for shutdown.
    session.message = connect(MESSAGE_PORT, REPLY_TIMEOUT)
    session.message.settimeout(2.0)

    try:
        served = bool(session.status())

    except OSError:
        served = False

    session.message.settimeout(REPLY_TIMEOUT)
    reconnect = "a reconnected message client is served" if served else \
        "a reconnected message client is not served yet (expected until S2)"

    return Result(name, True, f"still running; {reconnect}")


def run_checks(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []
    server: Server | None = None

    try:
        # First run: the message client is killed mid-session, then stop with SIGTERM.
        started, server, session = start_check("first start", binary, log_dir / "pi_check_run1.log")
        results.append(started)

        if session is None:
            return results

        results.append(message_client_killed_check(server, session))
        results.append(stop_check("3a. SIGTERM gives a clean shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        # Second run, straight away: the port's last connections are still closing.
        started, server, session = start_check("2. restart straight after stopping binds", binary,
                                               log_dir / "pi_check_run2.log")
        results.append(started)

        if session is None:
            return results

        results.append(stop_check("3b. SIGINT (Ctrl-C) gives a clean shutdown", server, session, signal.SIGINT,
                                  "SIGINT"))

        # Third run: after a Ctrl-C shutdown, the camera and ports are free again.
        started, server, session = start_check("3c. next run after Ctrl-C starts normally", binary,
                                               log_dir / "pi_check_run3.log")
        results.append(started)

        if session is not None:
            results.append(stop_check("final SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except OSError as error:
        # A connection failing outside a check, most likely because the server has gone.
        results.append(Result("unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--server", type=Path, default=Path("server/build/server"), help="the server binary")
    parser.add_argument("--logs", type=Path, default=Path("/tmp"), help="folder for the server's log files")
    args = parser.parse_args()

    if not args.server.is_file():
        print(f"No server binary at {args.server}. Build it first.")
        return 2

    busy = [port for port in (CONTROL_PORT, MESSAGE_PORT, DATA_PORT) if port_in_use(port)]
    if busy:
        print(f"Something is already listening on port(s) {busy}. Stop any running server first.")
        return 2

    results = run_checks(args.server, args.logs)

    print()
    for result in results:
        print(f"{'PASS' if result.passed else 'FAIL'}  {result.name}: {result.detail}")

    failed = sum(not result.passed for result in results)
    print(f"\n{len(results) - failed} passed, {failed} failed. Server logs: {args.logs}/pi_check_run*.log")

    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
