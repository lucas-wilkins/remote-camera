#!/usr/bin/env python3
"""Automated Pi checks for the server (docs/execution.md §6). Run on the Raspberry Pi, with the camera
attached and no other copy of the server running.

Stage 4 checks:
  1. The message client is killed mid-session, and the server keeps running.
  2. The server is restarted straight after stopping, and binds (perhaps after a retry).
  3. SIGTERM and SIGINT (Ctrl-C) both shut it down cleanly, and the next run starts normally.

Stage 5 checks (check 4, turning the client machine's network off, needs a second machine and stays manual):
  1. Each of the three sockets is disconnected and reconnected, and each port takes the new client.
  2. A second listener on the message port receives the messages too.
  3. The data client is killed while a frame is being sent; after reconnecting, a capture works.

Stage 6 checks:
  1. 3 frames (or one per buffer, if there are fewer) are captured with the data client disconnected; once
     it connects, all arrive, in order.
  2. The data client is killed part way through a frame; after reconnecting, that frame arrives again, whole.
  3. Captures with no data client go on until refused; after reconnecting, everything arrives and every
     buffer is free again.
  4. 200 captures in a row leave every buffer free: nothing leaks.

Stage 7 checks (the camera stays attached; nothing needs unplugging):
  1. camera_cycle_check opens and closes the real camera 5 times in one process, as the server does when it
     reopens a lost camera: every buffer comes back exactly once, including when stopped with all of them
     queued; nothing comes back after stop(); and nothing is left open or mapped after each close.
  2. Another program (rpicam-hello or libcamera-hello) holds the camera, and the server is started: it stays
     up through several retries; a new message client is told there is no camera without sending STATUS;
     captures are refused with the reason; STATUS says so.
  3. That program is stopped: the server opens the camera by itself, and a capture arrives. Then it shuts
     down cleanly.

On the PC, run against server_sim, passing its options with --server-args, e.g.
  --server server/build-wsl/server_sim --server-args="--sim-frame-bytes 18580480"
  --stage 7 --server server/build-wsl/server_sim --server-args="--sim-fail-opens 10"
(check 7.1 needs the real camera and is skipped; the first 10 opens failing stands in for the held camera. On the
PC stage 7 runs on its own, as its server_sim options differ from the other stages'.)

Speaks today's protocol: commands are a type byte plus raw value bytes, replies arrive as plain text
on the message port, and each frame is a 32-byte header ("<IQIqq") followed by bytesused bytes.
"""

from __future__ import annotations

import argparse
import re
import shutil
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
CAPTURE = b"\x01"
FRAME_HEADER = struct.Struct("<IQIqq")   # image_id, timestamp, bytesused, frame duration, exposure

STARTUP_TIMEOUT = 30.0      # camera setup, plus a bind retry or two
SHUTDOWN_TIMEOUT = 15.0
REPLY_TIMEOUT = 5.0
FRAME_TIMEOUT = 20.0
SETTLE = 0.5                # time for the server to register a new connection

# Extra command-line arguments for the server, from --server-args.
SERVER_ARGS: list[str] = []


@dataclass
class Result:
    name: str
    passed: bool
    detail: str


@dataclass
class FrameHeader:
    image_id: int
    timestamp: int
    bytesused: int
    frame_duration: int
    exposure: int


class Server:
    """A server process, with everything it prints going to a log file."""

    def __init__(self, binary: Path, log_path: Path) -> None:
        self.log_path: Path = log_path
        self._log = open(log_path, "w")
        self.process: subprocess.Popen[bytes] = subprocess.Popen([str(binary), *SERVER_ARGS], stdout=self._log,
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


def recv_exact(sock: socket.socket, count: int) -> bytes:
    data = bytearray(count)
    view = memoryview(data)
    position = 0

    while position < count:
        received = sock.recv_into(view[position:])

        if received == 0:
            raise ConnectionError("connection closed by the server")

        position += received

    return bytes(data)


def drain(sock: socket.socket) -> None:
    """Discard anything already waiting on a socket."""

    sock.settimeout(0.2)

    try:
        while sock.recv(65536):
            pass

    except (socket.timeout, BlockingIOError):
        pass

    finally:
        sock.settimeout(REPLY_TIMEOUT)


def reply_arrives(sock: socket.socket, timeout: float) -> bool:
    sock.settimeout(timeout)

    try:
        return bool(sock.recv(4096))

    except socket.timeout:
        return False

    finally:
        sock.settimeout(REPLY_TIMEOUT)


class Session:
    """One client on each of the three ports."""

    def __init__(self, server: Server, timeout: float) -> None:
        self.control: socket.socket = connect(CONTROL_PORT, timeout)
        self.message: socket.socket = connect(MESSAGE_PORT, timeout)
        self.data: socket.socket = connect(DATA_PORT, timeout)

        time.sleep(SETTLE)

        if not server.alive():
            raise RuntimeError("the server exited during startup")

    def status(self) -> str:
        """Send STATUS and return the reply from the message port. Retried a few times: a reply sent
        before the server has registered a new message client isn't kept for it."""

        for _ in range(5):
            drain(self.message)
            self.control.sendall(STATUS)

            self.message.settimeout(1.0)

            try:
                reply = self.message.recv(4096)

                if reply:
                    return reply.decode(errors="replace")

            except socket.timeout:
                pass

            finally:
                self.message.settimeout(REPLY_TIMEOUT)

        return ""

    def capture(self, cookie: int) -> None:
        self.control.sendall(CAPTURE + struct.pack("<Q", cookie))

    def receive_frame(self, cookie: int) -> FrameHeader:
        """Receive frames until the one with this cookie arrives, and return its header."""

        self.data.settimeout(FRAME_TIMEOUT)

        try:
            while True:
                header = FrameHeader(*FRAME_HEADER.unpack(recv_exact(self.data, FRAME_HEADER.size)))
                recv_exact(self.data, header.bytesused)

                if header.image_id == cookie:
                    return header

        finally:
            self.data.settimeout(REPLY_TIMEOUT)

    def close(self) -> None:
        for sock in (self.control, self.message, self.data):
            sock.close()


def stop_check(name: str, server: Server, session: Session, sig: signal.Signals, expected_text: str) -> Result:
    """Stop the server with sig and check it exits cleanly."""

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


# Stage 4


def message_client_killed_check(server: Server, session: Session) -> Result:
    """Kill the message client mid-session, then make the server write replies to the dead connection."""

    name = "4.1 message client killed mid-session; server keeps running"

    close_abruptly(session.message)

    # Each STATUS reply is written to the dead connection. Before stage 4 this raised SIGPIPE.
    try:
        for _ in range(5):
            session.control.sendall(STATUS)
            time.sleep(0.2)

    except OSError:
        pass  # the server has gone; reported below

    time.sleep(1.0)

    if not server.alive():
        return Result(name, False, f"server exited with code {server.process.returncode}")

    # Keep a client on the message port for the rest of the run. It is served from stage 5 on.
    session.message = connect(MESSAGE_PORT, REPLY_TIMEOUT)
    time.sleep(SETTLE)

    served = bool(session.status())
    reconnect = "a reconnected message client is served" if served else \
        "a reconnected message client is not served (expected before stage 5)"

    return Result(name, True, f"still running; {reconnect}")


def run_stage4(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []
    server: Server | None = None

    try:
        # First run: the message client is killed mid-session, then stop with SIGTERM.
        started, server, session = start_check("4 first start", binary, log_dir / "pi_check_stage4_run1.log")
        results.append(started)

        if session is None:
            return results

        results.append(message_client_killed_check(server, session))
        results.append(stop_check("4.3a SIGTERM gives a clean shutdown", server, session, signal.SIGTERM,
                                  "SIGTERM"))

        # Second run, straight away: the port's last connections are still closing.
        started, server, session = start_check("4.2 restart straight after stopping binds", binary,
                                               log_dir / "pi_check_stage4_run2.log")
        results.append(started)

        if session is None:
            return results

        results.append(stop_check("4.3b SIGINT (Ctrl-C) gives a clean shutdown", server, session, signal.SIGINT,
                                  "SIGINT"))

        # Third run: after a Ctrl-C shutdown, the camera and ports are free again.
        started, server, session = start_check("4.3c next run after Ctrl-C starts normally", binary,
                                               log_dir / "pi_check_stage4_run3.log")
        results.append(started)

        if session is not None:
            results.append(stop_check("4 final SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except OSError as error:
        # A connection failing outside a check, most likely because the server has gone.
        results.append(Result("4 unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()


# Stage 5


def reconnect_each_port_check(session: Session) -> Result:
    """Close each client in turn, reconnect it, and check the port serves the new one."""

    name = "5.1 each port takes a new client after a disconnect"

    session.control.close()
    session.control = connect(CONTROL_PORT, REPLY_TIMEOUT)
    time.sleep(SETTLE)

    if not session.status():
        return Result(name, False, "control port: no reply after reconnecting")

    session.message.close()
    session.message = connect(MESSAGE_PORT, REPLY_TIMEOUT)
    time.sleep(SETTLE)

    if not session.status():
        return Result(name, False, "message port: no reply on the reconnected socket")

    session.data.close()
    session.data = connect(DATA_PORT, REPLY_TIMEOUT)
    time.sleep(SETTLE)

    session.capture(201)
    header = session.receive_frame(201)

    return Result(name, True, f"control, message and data all served; frame of {header.bytesused} bytes received")


def second_listener_check(session: Session) -> Result:
    """Connect a second message client and check both receive a reply."""

    name = "5.2 a second message listener receives messages too"

    second = connect(MESSAGE_PORT, REPLY_TIMEOUT)
    time.sleep(SETTLE)

    try:
        drain(session.message)
        drain(second)

        session.control.sendall(STATUS)

        first_got = reply_arrives(session.message, REPLY_TIMEOUT)
        second_got = reply_arrives(second, REPLY_TIMEOUT)

    finally:
        second.close()

    if first_got and second_got:
        return Result(name, True, "both listeners received the reply")

    return Result(name, False, f"first listener: {'yes' if first_got else 'no'}, "
                               f"second listener: {'yes' if second_got else 'no'}")


def killed_mid_frame_check(session: Session) -> Result:
    """Kill the data client part way through a frame, reconnect, and capture again."""

    name = "5.3 data client killed mid-frame; capture works after reconnecting"

    session.capture(301)

    session.data.settimeout(FRAME_TIMEOUT)
    header = FrameHeader(*FRAME_HEADER.unpack(recv_exact(session.data, FRAME_HEADER.size)))
    recv_exact(session.data, min(1024 * 1024, header.bytesused // 2))

    close_abruptly(session.data)

    session.data = connect(DATA_PORT, REPLY_TIMEOUT)
    time.sleep(SETTLE)

    session.capture(302)
    received = session.receive_frame(302)

    return Result(name, True, f"frame {received.image_id} received in full ({received.bytesused} bytes)")


# Stage 6


BUFFERS = re.compile(r"Buffers: (\d+) capturing, (\d+) ready, (\d+) in flight, (\d+) free \(of (\d+)\)")


@dataclass
class BufferCounts:
    capturing: int
    ready: int
    in_flight: int
    free: int
    total: int


def buffer_counts(session: Session) -> BufferCounts:
    """Ask for STATUS and read the buffer counts from it."""

    for _ in range(5):
        match = BUFFERS.search(session.status())

        if match:
            return BufferCounts(*(int(group) for group in match.groups()))

    raise ConnectionError("no STATUS reply with buffer counts")


def capture_reply(session: Session, cookie: int) -> str:
    """Capture, and return the server's reply to it."""

    drain(session.message)
    session.capture(cookie)

    text = ""
    deadline = time.monotonic() + REPLY_TIMEOUT

    while "capture" not in text.lower() and time.monotonic() < deadline:
        session.message.settimeout(max(0.1, deadline - time.monotonic()))

        try:
            text += session.message.recv(4096).decode(errors="replace")

        except socket.timeout:
            break

        finally:
            session.message.settimeout(REPLY_TIMEOUT)

    return text


def receive_in_order(session: Session, cookies: list[int]) -> list[int]:
    """Receive one whole frame per cookie, and return the image IDs in the order they arrived."""

    session.data.settimeout(FRAME_TIMEOUT)

    try:
        received: list[int] = []

        for _ in cookies:
            header = FrameHeader(*FRAME_HEADER.unpack(recv_exact(session.data, FRAME_HEADER.size)))
            recv_exact(session.data, header.bytesused)

            received.append(header.image_id)

        return received

    finally:
        session.data.settimeout(REPLY_TIMEOUT)


def held_until_connected_check(session: Session) -> Result:
    """Capture with no data client, then connect one."""

    name = "6.1 frames captured with no data client arrive, in order, once it connects"

    # No more than the server has buffers for: the next one would be refused, which is check 6.3.
    total = buffer_counts(session).total
    cookies = [601, 602, 603][:total]

    session.data.close()
    time.sleep(SETTLE)

    for cookie in cookies:
        reply = capture_reply(session, cookie)

        if "refused" in reply.lower():
            return Result(name, False, f"capture {cookie} refused: {reply.strip()}")

    session.data = connect(DATA_PORT, REPLY_TIMEOUT)
    received = receive_in_order(session, cookies)

    if received != cookies:
        return Result(name, False, f"expected {cookies}, received {received}")

    return Result(name, True, f"received {received}")


def resent_after_kill_check(session: Session) -> Result:
    """Kill the data client part way through a frame, reconnect, and check that frame comes again first."""

    name = "6.2 a frame cut off by a killed data client arrives again, whole"

    session.capture(611)

    session.data.settimeout(FRAME_TIMEOUT)
    header = FrameHeader(*FRAME_HEADER.unpack(recv_exact(session.data, FRAME_HEADER.size)))
    recv_exact(session.data, min(1024 * 1024, header.bytesused // 2))

    close_abruptly(session.data)

    session.data = connect(DATA_PORT, REPLY_TIMEOUT)
    received = receive_in_order(session, [611])

    if received != [611]:
        return Result(name, False, f"expected frame 611 first, received {received}")

    return Result(name, True, f"frame 611 received in full ({header.bytesused} bytes)")


def refused_when_full_check(session: Session) -> Result:
    """Capture with no data client until refused, then reconnect and collect everything."""

    name = "6.3 captures refused once every buffer is full; all delivered after reconnecting"

    session.data.close()
    time.sleep(SETTLE)

    accepted: list[int] = []
    refusal = ""

    for cookie in range(620, 660):
        reply = capture_reply(session, cookie)

        if "refused" in reply.lower():
            refusal = reply.strip()
            break

        accepted.append(cookie)

    if not refusal:
        return Result(name, False, f"{len(accepted)} captures accepted and none refused")

    if not accepted:
        return Result(name, False, f"the first capture was refused: '{refusal}'")

    full = buffer_counts(session)

    session.data = connect(DATA_PORT, REPLY_TIMEOUT)
    received = receive_in_order(session, accepted)

    time.sleep(SETTLE)
    after = buffer_counts(session)

    if received != accepted:
        return Result(name, False, f"expected {accepted}, received {received}")

    if full.free != 0 or after.free != after.total:
        return Result(name, False, f"when refused: {full.free} free; after delivery: {after.free} of {after.total} free")

    return Result(name, True, f"refused after {len(accepted)} ('{refusal}'); all received; {after.free} of "
                              f"{after.total} buffers free again")


def no_leak_check(session: Session) -> Result:
    """200 captures, each received before the next, then check every buffer is free."""

    name = "6.4 200 captures in a row leave every buffer free"

    for cookie in range(1000, 1200):
        session.capture(cookie)
        session.receive_frame(cookie)

    time.sleep(SETTLE)
    counts = buffer_counts(session)

    if counts.free != counts.total:
        return Result(name, False, f"{counts.free} of {counts.total} buffers free ({counts})")

    return Result(name, True, f"all {counts.total} buffers free")


def recover(session: Session) -> None:
    """After a check, put the session back in a known state, even if the check failed part way: every held
    frame received and thrown away, so every buffer is free, and a fresh data connection."""

    if session.data.fileno() == -1:
        session.data = connect(DATA_PORT, REPLY_TIMEOUT)
        time.sleep(SETTLE)

    deadline = time.monotonic() + FRAME_TIMEOUT
    session.data.settimeout(1.0)

    try:
        while time.monotonic() < deadline:
            counts = buffer_counts(session)

            # Everything sent. Bytes may still be unread, so start the next check on a fresh connection.
            if counts.free == counts.total:
                session.data.close()
                session.data = connect(DATA_PORT, REPLY_TIMEOUT)
                time.sleep(SETTLE)
                return

            try:
                session.data.recv(4 * 1024 * 1024)

            except socket.timeout:
                pass

    finally:
        session.data.settimeout(REPLY_TIMEOUT)


def run_stage6(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []
    server: Server | None = None

    try:
        started, server, session = start_check("6 start", binary, log_dir / "pi_check_stage6.log")
        results.append(started)

        if session is None:
            return results

        for check in (held_until_connected_check, resent_after_kill_check, refused_when_full_check, no_leak_check):
            try:
                results.append(check(session))

            except (OSError, ConnectionError, struct.error) as error:
                results.append(Result(f"6 {check.__name__}", False, f"{type(error).__name__}: {error}"))

            # A failed check mustn't leave frames held or the data socket closed for the next one.
            try:
                recover(session)

            except (OSError, ConnectionError) as error:
                results.append(Result(f"6 recovery after {check.__name__}", False, f"{type(error).__name__}: {error}"))

        results.append(stop_check("6 SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except OSError as error:
        results.append(Result("6 unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()


# Stage 7


NO_CAMERA_RUN = 10.0        # long enough for several open retries
CYCLES = 5
CYCLE_TIMEOUT = 180.0
HOLDER_SETTLE = 5.0         # time for the other program to open the camera
CAMERA_OPEN_TIMEOUT = 30.0  # a retry, then the warm-up

# Programs that hold the camera until stopped, and how to run them that way: no preview, no time limit.
CAMERA_HOLDERS = (["rpicam-hello", "--nopreview", "--timeout", "0"],
                  ["libcamera-hello", "--nopreview", "--timeout", "0"])


def read_for(sock: socket.socket, seconds: float) -> str:
    """Everything that arrives on a socket within the given time."""

    text = ""
    deadline = time.monotonic() + seconds

    try:
        while time.monotonic() < deadline:
            sock.settimeout(max(0.1, deadline - time.monotonic()))

            try:
                received = sock.recv(4096)

            except socket.timeout:
                break

            if not received:
                break

            text += received.decode(errors="replace")

    finally:
        sock.settimeout(REPLY_TIMEOUT)

    return text


def is_sim(binary: Path) -> bool:
    return binary.name == "server_sim"


def cycle_check(binary: Path, log_dir: Path) -> Result:
    """Run camera_cycle_check, built next to the server, and keep its output."""

    name = f"7.1 the real camera opens and closes {CYCLES} times, and every buffer comes back"
    cycler = binary.parent / "camera_cycle_check"

    if not cycler.is_file():
        return Result(name, False, f"no {cycler}: build the camera_cycle_check target first")

    try:
        done = subprocess.run([str(cycler), str(CYCLES)], capture_output=True, text=True, timeout=CYCLE_TIMEOUT)

    except subprocess.TimeoutExpired:
        return Result(name, False, f"did not finish within {CYCLE_TIMEOUT:.0f} s")

    (log_dir / "pi_check_stage7_cycles.log").write_text(done.stdout + done.stderr)

    lines = [line for line in done.stdout.splitlines() if line.strip()]
    failures = [line for line in lines if line.startswith("FAIL")]

    if done.returncode != 0:
        detail = "; ".join(failures) if failures else f"exit code {done.returncode}: {done.stderr.strip()[-300:]!r}"
        return Result(name, False, detail)

    passes = [line for line in lines if line.startswith("PASS")]
    last = passes[-1].removeprefix("PASS").strip() if passes else ""

    return Result(name, True, f"{lines[-1] if lines else ''}; last: {last}")


def start_holder(log_path: Path) -> subprocess.Popen[bytes] | str:
    """Start another program that holds the camera. Returns it, or why it couldn't be started."""

    command = next((command for command in CAMERA_HOLDERS if shutil.which(command[0])), None)

    if command is None:
        names = " nor ".join(command[0] for command in CAMERA_HOLDERS)
        return f"neither {names} was found, so nothing can hold the camera"

    with open(log_path, "w") as log:
        holder = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)

    time.sleep(HOLDER_SETTLE)

    if holder.poll() is not None:
        return f"{command[0]} exited (code {holder.returncode}) instead of holding the camera; see {log_path}"

    return holder


def stop_holder(holder: subprocess.Popen[bytes]) -> None:
    if holder.poll() is None:
        holder.send_signal(signal.SIGINT)

        try:
            holder.wait(SHUTDOWN_TIMEOUT)

        except subprocess.TimeoutExpired:
            holder.kill()
            holder.wait()


def no_camera_check(server: Server, session: Session) -> Result:
    """The server keeps running with no camera, says so unprompted, and refuses captures with a reason."""

    name = "7.2 with the camera held elsewhere the server stays up, says so unprompted, and refuses captures"

    time.sleep(NO_CAMERA_RUN)

    if not server.alive():
        return Result(name, False, f"the server exited (code {server.process.returncode})")

    # A new message client is told, with no command sent.
    listener = connect(MESSAGE_PORT, REPLY_TIMEOUT)

    try:
        greeting = read_for(listener, REPLY_TIMEOUT)

    finally:
        listener.close()

    if "no camera" not in greeting.lower():
        return Result(name, False, f"a new message client was not told there is no camera (got {greeting!r})")

    reply = capture_reply(session, 701)

    if "refused" not in reply.lower() or "no camera" not in reply.lower():
        return Result(name, False, f"capture not refused with the reason (got {reply!r})")

    status = session.status()

    if "Camera: none" not in status:
        return Result(name, False, f"STATUS doesn't say there is no camera (got {status!r})")

    return Result(name, True, f"up after {NO_CAMERA_RUN:.0f} s; told: {greeting.strip()!r}; capture: {reply.strip()!r}")


def camera_returns_check(session: Session) -> Result:
    """Once the camera is free, the server opens it by itself, and a capture arrives."""

    name = "7.3 once the camera is free the server opens it by itself, and a capture arrives"

    started = time.monotonic()
    status = ""

    while "Camera: open" not in status:
        if time.monotonic() - started > CAMERA_OPEN_TIMEOUT:
            return Result(name, False, f"not open within {CAMERA_OPEN_TIMEOUT:.0f} s (STATUS: {status!r})")

        time.sleep(1.0)
        status = session.status()

    seconds = time.monotonic() - started

    reply = capture_reply(session, 702)

    if "refused" in reply.lower() or "error" in reply.lower():
        return Result(name, False, f"capture refused after the camera opened (got {reply!r})")

    header = session.receive_frame(702)

    return Result(name, True, f"open after {seconds:.0f} s; frame of {header.bytesused} bytes received")


def run_stage7(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []

    # 7.1: the real camera on its own, before anything else has it.
    if is_sim(binary):
        print("Skipping 7.1: it needs the real camera")
    else:
        results.append(cycle_check(binary, log_dir))

    # 7.2 and 7.3: on the Pi another program holds the camera; server_sim's --sim-fail-opens stands in for it.
    holder: subprocess.Popen[bytes] | None = None
    server: Server | None = None

    if not is_sim(binary):
        started_holder = start_holder(log_dir / "pi_check_stage7_holder.log")

        if isinstance(started_holder, str):
            results.append(Result("7.2 camera held by another program", False, started_holder))
            return results

        holder = started_holder

    try:
        started, server, session = start_check("7 start while the camera is held elsewhere", binary,
                                               log_dir / "pi_check_stage7.log")
        results.append(started)

        if session is None:
            return results

        try:
            results.append(no_camera_check(server, session))

            if holder is not None:
                stop_holder(holder)

            results.append(camera_returns_check(session))

        except (OSError, ConnectionError, struct.error) as error:
            results.append(Result("7 camera checks", False, f"{type(error).__name__}: {error}"))

        results.append(stop_check("7 SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except OSError as error:
        results.append(Result("7 unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()

        if holder is not None:
            stop_holder(holder)


def run_stage5(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []
    server: Server | None = None

    try:
        started, server, session = start_check("5 start", binary, log_dir / "pi_check_stage5.log")
        results.append(started)

        if session is None:
            return results

        for check in (reconnect_each_port_check, second_listener_check, killed_mid_frame_check):
            try:
                results.append(check(session))

            except (OSError, ConnectionError, struct.error) as error:
                results.append(Result(f"5 {check.__name__}", False, f"{type(error).__name__}: {error}"))

        results.append(stop_check("5 SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except OSError as error:
        results.append(Result("5 unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--server", type=Path, default=Path("server/build/server"), help="the server binary")
    parser.add_argument("--logs", type=Path, default=Path("/tmp"), help="folder for the server's log files")
    parser.add_argument("--stage", choices=["4", "5", "6", "7", "all"], default="all",
                        help="which stage's checks to run (default: all of them)")
    parser.add_argument("--server-args", default="", help="extra arguments for the server, e.g. server_sim's options")
    args = parser.parse_args()

    SERVER_ARGS.extend(args.server_args.split())

    if not args.server.is_file():
        print(f"No server binary at {args.server}. Build it first.")
        return 2

    busy = [port for port in (CONTROL_PORT, MESSAGE_PORT, DATA_PORT) if port_in_use(port)]
    if busy:
        print(f"Something is already listening on port(s) {busy}. Stop any running server first.")
        return 2

    results: list[Result] = []

    if args.stage in ("4", "all"):
        results += run_stage4(args.server, args.logs)

    if args.stage in ("5", "all"):
        results += run_stage5(args.server, args.logs)

    if args.stage in ("6", "all"):
        results += run_stage6(args.server, args.logs)

    if args.stage in ("7", "all"):
        results += run_stage7(args.server, args.logs)

    print()
    for result in results:
        print(f"{'PASS' if result.passed else 'FAIL'}  {result.name}: {result.detail}")

    failed = sum(not result.passed for result in results)
    print(f"\n{len(results) - failed} passed, {failed} failed. Server logs: {args.logs}/pi_check_*.log")

    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
