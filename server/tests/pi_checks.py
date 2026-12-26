#!/usr/bin/env python3
"""Automated Pi checks for the server (docs/execution.md §6). Run on the Raspberry Pi, with the camera
attached and no other copy of the server running.

The checks come in groups; --group runs one of them (default: all).

lifecycle:
  1. The message client is killed mid-session, and the server keeps running.
  2. The server is restarted straight after stopping, and binds (perhaps after a retry).
  3. SIGTERM and SIGINT (Ctrl-C) both shut it down cleanly, and the next run starts normally.

connections (turning the client machine's network off needs a second machine, and is done by hand):
  1. Each of the three sockets is disconnected and reconnected, and each port takes the new client.
  2. A second listener on the message port receives the messages too.
  3. The data client is killed while a frame is being sent; after reconnecting, a capture works.

buffers:
  1. 3 frames (or one per buffer, if there are fewer) are captured with the data client disconnected; once
     it connects, all arrive, in order.
  2. The data client is killed part way through a frame; after reconnecting, that frame arrives again, whole.
  3. Captures with no data client go on until refused; after reconnecting, everything arrives and every
     buffer is free again.
  4. 200 captures in a row leave every buffer free: nothing leaks.

camera (the camera stays attached; nothing needs unplugging):
  1. camera_cycle_check opens and closes the real camera 6 times in one process, alternating capture and preview
     mode, as the server does when it reopens a lost camera or switches mode: every buffer comes back exactly once, including when stopped with all of them
     queued; nothing comes back after stop(); and nothing is left open or mapped after each close.
  2. Another program (rpicam-hello or libcamera-hello) holds the camera, and the server is started: it stays
     up through several retries; a new message client is told there is no camera without sending STATUS;
     captures are refused with the reason; STATUS says so.
  3. That program is stopped: the server opens the camera by itself, and a capture arrives. Then it shuts
     down cleanly.

protocol:
  1. A frame's buffer stays in use until the frame is acknowledged, and is freed by the acknowledgement,
     which is reported as FRAME_DELIVERED.
  2. A frame received in full but not acknowledged is sent again, whole, after the data client reconnects,
     with the same frame_seq and its attempt count one higher.
  3. Each frame's header describes the image: its size, stride and pixel format (printed, to confirm the
     camera's format), and the exposure and gain it was taken with: the new values, on the first frame
     captured after setting them.

settling (a new exposure or gain takes 2 frames to reach the sensor; the server takes 2 throwaway frames first):
  1. A capture straight after each of several settings changes has the new exposure and gain.
  2. A capture sent while the throwaway frames hold the only free buffer is accepted, not refused, and has
     the new settings.
  3. With every buffer holding a frame for the client, a settings change waits: nothing is lent, and
     captures are refused as before. Once the frames are delivered, the next capture has the new settings.
  4. Setting a value to what it already is takes no throwaway frames; a different value does.

preview:
  1. With a raw frame not yet acknowledged, PREVIEW_START is refused, and the frame is still delivered.
  2. PREVIEW_START: the reply, then PREVIEW_STARTED; whole 640x480 JPEGs at 36 fps or more, as received and as
     STATUS reports; STATUS says preview mode with no raw buffers; captures are refused.
  3. In preview mode, 100 ms at gain 2 is taken at about 25 ms and gain 8; 20 ms at gain 2 as it is.
  4. PREVIEW_STOP: the reply, then PREVIEW_STOPPED; preview frames stop; a capture works, with its settings.
  5. Switching to the preview and back 5 times, with a preview frame and a capture each time, leaves every raw
     buffer free.

drain (losing nothing across two machines is tests/pi_loss_test.py, run by hand):
  1. Ctrl-C with frames outstanding and a data client connected: the server says it is waiting, delivers them
     all, then exits cleanly.

On the PC, run against server_sim, passing its options with --server-args, e.g.
  --server server/build-wsl/server_sim --server-args="--sim-frame-bytes 18580480"
  --group camera --server server/build-wsl/server_sim --server-args="--sim-fail-opens 10"
(camera check 1 needs the real camera and is skipped; the first 10 opens failing stands in for the held camera.
On the PC the camera group runs on its own, as its server_sim options differ from the other groups'.)

Speaks protocol v1 (docs/protocol.md) through wire.py, on raw sockets with the standard library only.
"""

from __future__ import annotations

import argparse
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

from wire import (ACK, JPEG_FOURCC, Command, Event, FrameStatus, ImageHeader, Message, MessageListener, PreviewHeader,
                  Role, Session, Status, WireError, connect, jpeg_size, read_image_header, read_preview, recv_exact)

HOST = "127.0.0.1"
CONTROL_PORT = 10001
MESSAGE_PORT = 10002
DATA_PORT = 10003
PREVIEW_PORT = 10004

STARTUP_TIMEOUT = 30.0      # camera setup, plus a bind retry or two
SHUTDOWN_TIMEOUT = 15.0
REPLY_TIMEOUT = 5.0
FRAME_TIMEOUT = 20.0

SETTLE = 0.5                # time for the server to register a new connection

# Extra command-line arguments for the server, from --server-args.
SERVER_ARGS: list[str] = []

# Errors that mean a check failed, rather than a fault in this script.
CHECK_ERRORS = (OSError, WireError, struct.error, ValueError)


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


def new_session(timeout: float = REPLY_TIMEOUT, connect_data: bool = True) -> Session:
    return Session(HOST, CONTROL_PORT, MESSAGE_PORT, DATA_PORT, connect_data=connect_data, connect_timeout=timeout)


def data_socket(session: Session) -> socket.socket:
    if session.data is None:
        raise WireError("no data client")

    session.data.settimeout(FRAME_TIMEOUT)

    return session.data


def receive_image(session: Session, image_id: int) -> ImageHeader:
    """Receive and acknowledge frames until the one with this image_id arrives, and return its header."""

    while True:
        header, _ = session.receive_frame()

        if header.image_id == image_id:
            return header


def receive_in_order(session: Session, count: int) -> list[ImageHeader]:
    """Receive and acknowledge this many frames, and return their headers in the order they arrived."""

    data_socket(session)

    return [session.receive_frame()[0] for _ in range(count)]


def receive_part_of_frame(session: Session) -> ImageHeader:
    """Read a frame's header and part of its body, and nothing more."""

    sock = data_socket(session)

    header = read_image_header(sock)
    recv_exact(sock, min(1024 * 1024, header.bytesused // 2))

    return header


@dataclass
class BufferCounts:
    capturing: int
    ready: int
    in_flight: int
    free: int
    total: int


def buffer_counts(session: Session) -> BufferCounts:
    status = session.status()

    return BufferCounts(int(status["capturing"]), int(status["ready"]), int(status["in_flight"]),
                        int(status["buffers_free"]), int(status["buffers_total"]))


def stop_check(name: str, server: Server, session: Session, sig: signal.Signals, expected_text: str) -> Result:
    """Stop the server with sig and check it exits cleanly."""

    code = server.stop(sig)

    try:
        session.close()

    except OSError:
        pass

    if code is None:
        return Result(name, False, f"did not exit within {SHUTDOWN_TIMEOUT:.0f} s, so it was killed")

    if code != 0:
        return Result(name, False, f"exit code {code}")

    if expected_text not in server.log_text():
        return Result(name, False, f"exit code 0, but the log has no '{expected_text}' line")

    return Result(name, True, "exit code 0")


def start_check(name: str, binary: Path, log_path: Path) -> tuple[Result, Server, Session | None]:
    """Start the server and check all three ports accept clients (handshakes included) and STATUS gets a reply."""

    server = Server(binary, log_path)
    started = time.monotonic()

    try:
        session = new_session(STARTUP_TIMEOUT)
        session.status()

    except CHECK_ERRORS as error:
        return Result(name, False, f"not serving: {type(error).__name__}: {error}"), server, None

    if not server.alive():
        return Result(name, False, "the server exited during startup"), server, None

    seconds = time.monotonic() - started

    retried = "retrying" in server.log_text()
    detail = f"serving after {seconds:.1f} s" + (", after a bind retry" if retried else "")

    return Result(name, True, detail), server, session


def run_checks(prefix: str, session: Session, checks: list[Callable[[Session], Result]],
               after_each: Callable[[Session], None] | None = None) -> list[Result]:
    """Run checks in turn. A check that raises fails, and the rest still run."""

    results: list[Result] = []

    for check in checks:
        try:
            results.append(check(session))

        except CHECK_ERRORS as error:
            results.append(Result(f"{prefix} {check.__name__}", False, f"{type(error).__name__}: {error}"))

        if after_each is None:
            continue

        # A failed check mustn't leave frames held or the data socket closed for the next one.
        try:
            after_each(session)

        except CHECK_ERRORS as error:
            results.append(Result(f"{prefix} recovery after {check.__name__}", False, f"{type(error).__name__}: {error}"))

    return results


def run_one_server(prefix: str, binary: Path, log_path: Path, checks: list[Callable[[Session], Result]],
                   after_each: Callable[[Session], None] | None = None) -> list[Result]:
    """Start a server, run the checks on one session, and stop it with SIGTERM."""

    results: list[Result] = []
    server: Server | None = None

    try:
        started, server, session = start_check(f"{prefix} start", binary, log_path)
        results.append(started)

        if session is None:
            return results

        results += run_checks(prefix, session, checks, after_each)
        results.append(stop_check(f"{prefix} SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except CHECK_ERRORS as error:
        results.append(Result(f"{prefix} unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()


# Lifecycle: start, signals, restart


def message_client_killed_check(server: Server, session: Session) -> Result:
    """Kill the message client mid-session, then make the server write replies to the dead connection."""

    name = "lifecycle 1 message client killed mid-session; server keeps running"

    close_abruptly(session.messages.sock)

    # Each STATUS reply is written to the dead connection, which must not raise SIGPIPE.
    try:
        for _ in range(5):
            session.send_command(Command.STATUS)
            time.sleep(0.2)

    except OSError:
        pass  # the server has gone; reported below

    time.sleep(1.0)

    if not server.alive():
        return Result(name, False, f"server exited with code {server.process.returncode}")

    # A reconnected message client is served.
    session.messages = MessageListener(HOST, MESSAGE_PORT, session.client_id)
    session.status()

    return Result(name, True, "still running; a reconnected message client is served")


def run_lifecycle(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []
    server: Server | None = None

    try:
        # First run: the message client is killed mid-session, then stop with SIGTERM.
        started, server, session = start_check("lifecycle first start", binary, log_dir / "pi_check_lifecycle_run1.log")
        results.append(started)

        if session is None:
            return results

        try:
            results.append(message_client_killed_check(server, session))

        except CHECK_ERRORS as error:
            results.append(Result("lifecycle 1 message client killed mid-session", False, f"{type(error).__name__}: {error}"))

        results.append(stop_check("lifecycle 3a SIGTERM gives a clean shutdown", server, session, signal.SIGTERM,
                                  "SIGTERM"))

        # Second run, straight away: the port's last connections are still closing.
        started, server, session = start_check("lifecycle 2 restart straight after stopping binds", binary,
                                               log_dir / "pi_check_lifecycle_run2.log")
        results.append(started)

        if session is None:
            return results

        results.append(stop_check("lifecycle 3b SIGINT (Ctrl-C) gives a clean shutdown", server, session, signal.SIGINT,
                                  "SIGINT"))

        # Third run: after a Ctrl-C shutdown, the camera and ports are free again.
        started, server, session = start_check("lifecycle 3c next run after Ctrl-C starts normally", binary,
                                               log_dir / "pi_check_lifecycle_run3.log")
        results.append(started)

        if session is not None:
            results.append(stop_check("lifecycle final SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except CHECK_ERRORS as error:
        # A connection failing outside a check, most likely because the server has gone.
        results.append(Result("lifecycle unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()


# Connections: reconnecting and several listeners


def reconnect_each_port_check(session: Session) -> Result:
    """Close each client in turn, reconnect it, and check the port serves the new one."""

    name = "connections 1 each port takes a new client after a disconnect"

    session.reconnect_control()
    session.status()

    session.reconnect_messages()
    session.status()

    session.close_data()
    session.open_data()

    reply = session.capture(201)

    if reply.status != Status.OK:
        return Result(name, False, f"capture refused after reconnecting: {reply.text!r}")

    header = receive_image(session, 201)

    return Result(name, True, f"control, message and data all served; frame of {header.bytesused} bytes received")


def second_listener_check(session: Session) -> Result:
    """Connect a second message client and check both receive the same reply."""

    name = "connections 2 a second message listener receives messages too"

    second = MessageListener(HOST, MESSAGE_PORT, 0x5ECD)

    try:
        request_id = session.send_command(Command.STATUS)

        def is_reply(message: Message) -> bool:
            return message.client_id == session.client_id and message.request_id == request_id

        first = session.messages.wait_for("the reply", is_reply, REPLY_TIMEOUT)
        copy = second.wait_for("the reply", is_reply, REPLY_TIMEOUT)

    finally:
        second.close()

    if first != copy:
        return Result(name, False, "the two listeners received different replies")

    return Result(name, True, "both listeners received the reply")


def killed_mid_frame_check(session: Session) -> Result:
    """Kill the data client part way through a frame, reconnect, and capture again."""

    name = "connections 3 data client killed mid-frame; capture works after reconnecting"

    session.capture(301)
    receive_part_of_frame(session)

    assert session.data is not None
    close_abruptly(session.data)
    session.data = None

    session.open_data()
    session.capture(302)

    received = receive_image(session, 302)

    return Result(name, True, f"frame {received.image_id} received in full ({received.bytesused} bytes)")


def run_connections(binary: Path, log_dir: Path) -> list[Result]:
    return run_one_server("connections", binary, log_dir / "pi_check_connections.log",
                          [reconnect_each_port_check, second_listener_check, killed_mid_frame_check])


# Buffers: holding, resending and freeing frames


def held_until_connected_check(session: Session) -> Result:
    """Capture with no data client, then connect one."""

    name = "buffers 1 frames captured with no data client arrive, in order, once it connects"

    # No more than the server has buffers for: the next one would be refused, which is check 3.
    total = buffer_counts(session).total
    image_ids = [601, 602, 603][:total]

    session.close_data()
    time.sleep(SETTLE)

    for image_id in image_ids:
        reply = session.capture(image_id)

        if reply.status != Status.OK:
            return Result(name, False, f"capture {image_id} refused: {reply.text}")

    session.open_data()
    received = [header.image_id for header in receive_in_order(session, len(image_ids))]

    if received != image_ids:
        return Result(name, False, f"expected {image_ids}, received {received}")

    return Result(name, True, f"received {received}")


def resent_after_kill_check(session: Session) -> Result:
    """Kill the data client part way through a frame, reconnect, and check that frame comes again first."""

    name = "buffers 2 a frame cut off by a killed data client arrives again, whole"

    session.capture(611)
    cut = receive_part_of_frame(session)

    assert session.data is not None
    close_abruptly(session.data)
    session.data = None

    session.open_data()
    header, body = session.receive_frame()

    if header.image_id != 611 or header.frame_seq != cut.frame_seq:
        return Result(name, False, f"expected frame 611 first, received image ID {header.image_id}")

    if len(body) != cut.bytesused:
        return Result(name, False, f"frame 611 arrived with {len(body)} of {cut.bytesused} bytes")

    return Result(name, True, f"frame 611 received in full ({header.bytesused} bytes, attempt {header.attempt})")


def refused_when_full_check(session: Session) -> Result:
    """Capture with no data client until refused, then reconnect and collect everything."""

    name = "buffers 3 captures refused once every buffer is full; all delivered after reconnecting"

    session.close_data()
    time.sleep(SETTLE)

    accepted: list[int] = []
    refusal = ""

    for image_id in range(620, 660):
        reply = session.capture(image_id)

        if reply.status != Status.OK:
            refusal = reply.text
            break

        accepted.append(image_id)

    if not refusal:
        return Result(name, False, f"{len(accepted)} captures accepted and none refused")

    if not accepted:
        return Result(name, False, f"the first capture was refused: '{refusal}'")

    full = buffer_counts(session)

    session.open_data()
    received = [header.image_id for header in receive_in_order(session, len(accepted))]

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

    name = "buffers 4 200 captures in a row leave every buffer free"

    for image_id in range(1000, 1200):
        reply = session.capture(image_id)

        if reply.status != Status.OK:
            return Result(name, False, f"capture {image_id} refused: {reply.text}")

        receive_image(session, image_id)

    time.sleep(SETTLE)
    counts = buffer_counts(session)

    if counts.free != counts.total:
        return Result(name, False, f"{counts.free} of {counts.total} buffers free ({counts})")

    return Result(name, True, f"all {counts.total} buffers free")


def recover(session: Session) -> None:
    """After a check, put the session back in a known state, even if the check failed part way: a fresh data
    connection (a frame cut off on the old one is sent again from its start), and every held frame received and
    acknowledged, so every buffer is free."""

    session.close_data()
    session.open_data()
    session.drain_frames(FRAME_TIMEOUT)


def run_buffers(binary: Path, log_dir: Path) -> list[Result]:
    return run_one_server("buffers", binary, log_dir / "pi_check_buffers.log",
                          [held_until_connected_check, resent_after_kill_check, refused_when_full_check,
                           no_leak_check], recover)


# Camera: reopening, and a camera held elsewhere


NO_CAMERA_RUN = 10.0        # long enough for several open retries
CYCLES = 6
CYCLE_TIMEOUT = 180.0
HOLDER_SETTLE = 5.0         # time for the other program to open the camera
CAMERA_OPEN_TIMEOUT = 30.0  # a retry, then the warm-up

# Programs that hold the camera until stopped, and how to run them that way: no preview, no time limit.
CAMERA_HOLDERS = (["rpicam-hello", "--nopreview", "--timeout", "0"],
                  ["libcamera-hello", "--nopreview", "--timeout", "0"])


def is_sim(binary: Path) -> bool:
    return binary.name == "server_sim"


def cycle_check(binary: Path, log_dir: Path) -> Result:
    """Run camera_cycle_check, built next to the server, and keep its output."""

    name = f"camera 1 the real camera opens and closes {CYCLES} times, in both modes, and every buffer comes back"
    cycler = binary.parent / "camera_cycle_check"

    if not cycler.is_file():
        return Result(name, False, f"no {cycler}: build the camera_cycle_check target first")

    try:
        done = subprocess.run([str(cycler), str(CYCLES)], capture_output=True, text=True, timeout=CYCLE_TIMEOUT)

    except subprocess.TimeoutExpired:
        return Result(name, False, f"did not finish within {CYCLE_TIMEOUT:.0f} s")

    (log_dir / "pi_check_camera_cycles.log").write_text(done.stdout + done.stderr)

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

    name = "camera 2 with the camera held elsewhere the server stays up, says so unprompted, and refuses captures"

    time.sleep(NO_CAMERA_RUN)

    if not server.alive():
        return Result(name, False, f"the server exited (code {server.process.returncode})")

    # A new message client is told, with no command sent: its first message is the camera's state.
    listener = MessageListener(HOST, MESSAGE_PORT, 0x7E57)

    try:
        listener.read_for(REPLY_TIMEOUT)

    finally:
        listener.close()

    greeting = listener.messages[0] if listener.messages else None

    if greeting is None or greeting.event != Event.CAMERA_UNAVAILABLE or "no camera" not in greeting.text.lower():
        return Result(name, False, f"a new message client was not told there is no camera (got {greeting})")

    reply = session.capture(701)

    if reply.status != Status.ERROR or "no camera" not in reply.text.lower():
        return Result(name, False, f"capture not refused with the reason (got {reply.text!r})")

    status = session.status()

    if status.get("camera") != "unavailable":
        return Result(name, False, f"STATUS doesn't say there is no camera (got {status})")

    return Result(name, True, f"up after {NO_CAMERA_RUN:.0f} s; told: {greeting.text!r}; capture: {reply.text!r}")


def latest_camera_news(server: Server, session: Session) -> str:
    """What the server last said about the camera: the last camera message pushed to the session, and the last
    camera line in its log (which has every retry, including the repeats that aren't pushed)."""

    session.messages.read_for(0.5)

    camera_events = (Event.CAMERA_AVAILABLE, Event.CAMERA_UNAVAILABLE)
    pushed = [message.text for message in session.messages.messages if message.event in camera_events]

    logged = [line.strip() for line in server.log_text().splitlines()
              if line.startswith(("ERROR:", "INFO:")) and "camera" in line.lower()]

    return (f"last camera message: {pushed[-1] if pushed else 'none'!r}; "
            f"last camera line in the log: {logged[-1] if logged else 'none'!r}")


def camera_returns_check(server: Server, session: Session) -> Result:
    """Once the camera is free, the server opens it by itself, and a capture arrives."""

    name = "camera 3 once the camera is free the server opens it by itself, and a capture arrives"

    started = time.monotonic()

    while session.status().get("camera") != "available":
        if time.monotonic() - started > CAMERA_OPEN_TIMEOUT:
            return Result(name, False, f"not open within {CAMERA_OPEN_TIMEOUT:.0f} s; "
                                       f"{latest_camera_news(server, session)}")

        time.sleep(1.0)

    seconds = time.monotonic() - started

    reply = session.capture(702)

    if reply.status != Status.OK:
        return Result(name, False, f"capture refused after the camera opened (got {reply.text!r}); "
                                   f"{latest_camera_news(server, session)}")

    header = receive_image(session, 702)

    return Result(name, True, f"open after {seconds:.0f} s; frame of {header.bytesused} bytes received")


def run_camera(binary: Path, log_dir: Path) -> list[Result]:
    results: list[Result] = []

    # 7.1: the real camera on its own, before anything else has it.
    if is_sim(binary):
        print("Skipping 7.1: it needs the real camera")
    else:
        results.append(cycle_check(binary, log_dir))

    # Checks 2 and 3: on the Pi another program holds the camera; server_sim's --sim-fail-opens stands in for it.
    holder: subprocess.Popen[bytes] | None = None
    server: Server | None = None

    if not is_sim(binary):
        started_holder = start_holder(log_dir / "pi_check_camera_holder.log")

        if isinstance(started_holder, str):
            results.append(Result("camera 2 camera held by another program", False, started_holder))
            return results

        holder = started_holder

    try:
        started, server, session = start_check("camera start while the camera is held elsewhere", binary,
                                               log_dir / "pi_check_camera.log")
        results.append(started)

        if session is None:
            return results

        try:
            results.append(no_camera_check(server, session))

            if holder is not None:
                stop_holder(holder)

            results.append(camera_returns_check(server, session))

        except CHECK_ERRORS as error:
            results.append(Result("camera checks", False, f"{type(error).__name__}: {error}"))

        results.append(stop_check("camera SIGTERM shutdown", server, session, signal.SIGTERM, "SIGTERM"))

        return results

    except CHECK_ERRORS as error:
        results.append(Result("camera unexpected network error", False, str(error)))
        return results

    finally:
        if server is not None:
            server.kill()

        if holder is not None:
            stop_holder(holder)


# Protocol: acknowledgements, resends and frame headers


def ack_releases_buffer_check(session: Session) -> Result:
    """A frame's buffer is held until its acknowledgement, and freed by it."""

    name = "protocol 1 a buffer stays in use until its frame is acknowledged, and is freed by the acknowledgement"

    reply = session.capture(801)

    if reply.status != Status.OK:
        return Result(name, False, f"capture refused: {reply.text}")

    header, _ = session.receive_frame(acknowledge=False)

    # Received in full, not acknowledged: still in flight, however long it waits.
    time.sleep(2.0)
    waiting = buffer_counts(session)

    if waiting.in_flight != 1 or waiting.free != waiting.total - 1:
        return Result(name, False, f"before the acknowledgement: {waiting}")

    data_socket(session).sendall(ACK)

    delivered = session.messages.wait_for_event(Event.FRAME_DELIVERED, header.frame_seq, REPLY_TIMEOUT)
    after = buffer_counts(session)

    if after.free != after.total:
        return Result(name, False, f"after the acknowledgement: {after}")

    return Result(name, True, f"in flight for 2 s until acknowledged, then freed; told: {delivered.text!r}")


def unacknowledged_resent_check(session: Session) -> Result:
    """A frame received but not acknowledged is sent again after the data client reconnects."""

    name = "protocol 2 a frame received but not acknowledged is sent again, whole, after reconnecting"

    session.capture(811)
    first, first_body = session.receive_frame(acknowledge=False)

    # A clean close, after the whole frame: only the acknowledgement is missing.
    session.close_data()
    session.open_data()

    again, again_body = session.receive_frame()

    if again.frame_seq != first.frame_seq or again.image_id != 811:
        return Result(name, False, f"expected frame_seq {first.frame_seq} again, got {again.frame_seq}")

    if again.attempt != first.attempt + 1:
        return Result(name, False, f"attempt {first.attempt}, then {again.attempt}")

    if again_body != first_body:
        return Result(name, False, "the resent frame's bytes differ")

    return Result(name, True, f"frame {again.frame_seq} sent again (attempt {first.attempt} then {again.attempt}), "
                              f"{len(again_body)} bytes, identical")


def fourcc_text(value: int) -> str:
    text = value.to_bytes(4, "little").decode("ascii", errors="replace")

    return text if text.isprintable() else f"0x{value:08X}"


def has_settings(header: ImageHeader, exposure_us: int, gain: float) -> bool:
    """The frame was taken with these settings, allowing for rounding: the camera sets the exposure in whole
    lines, and the gain in its own steps."""

    return abs(header.exposure - exposure_us) <= max(200, exposure_us // 50) and abs(header.analogue_gain - gain) <= 0.1


def header_describes_frame_check(session: Session) -> Result:
    """The frame header carries the image's layout and the settings it was taken with."""

    name = "protocol 3 each frame's header describes the image and the settings it was taken with"

    session.set_exposure(12_345)
    session.set_gain(1.5)

    session.capture(821)
    header = receive_image(session, 821)

    session.set_exposure(10_000)
    session.set_gain(2.0)

    layout = (f"{header.width}x{header.height}, stride {header.stride}, {fourcc_text(header.pixel_format)}, "
              f"modifier 0x{header.format_modifier:016X}")

    if header.status != FrameStatus.OK:
        return Result(name, False, f"frame status {header.status.name}")

    if header.width == 0 or header.height == 0 or header.stride == 0 or header.pixel_format == 0:
        return Result(name, False, f"layout missing: {layout}")

    if header.bytesused > header.stride * header.height:
        return Result(name, False, f"{header.bytesused} bytes is more than stride x height ({layout})")

    if not has_settings(header, 12_345, 1.5):
        return Result(name, False, f"asked for 12345 us / 1.50, but the frame was taken with "
                                   f"{header.exposure} us / {header.analogue_gain:.2f}")

    return Result(name, True, f"{layout}; {header.bytesused} bytes; exposure {header.exposure} us, "
                              f"gain {header.analogue_gain:.2f}")


def run_protocol(binary: Path, log_dir: Path) -> list[Result]:
    return run_one_server("protocol", binary, log_dir / "pi_check_protocol.log",
                          [ack_releases_buffer_check, unacknowledged_resent_check, header_describes_frame_check],
                          recover)


# Settling: throwaway frames after a settings change


SETTLING_TIMEOUT = 10.0
LONG_EXPOSURE = 300_000     # long enough that throwaway frames are still running when the next command arrives


def settling_count(session: Session) -> int:
    return int(session.status()["settling"])


def wait_settled(session: Session) -> None:
    """Wait until no throwaway frame is in the camera."""

    deadline = time.monotonic() + SETTLING_TIMEOUT

    while settling_count(session) != 0:
        if time.monotonic() > deadline:
            raise WireError(f"still settling after {SETTLING_TIMEOUT:.0f} s")

        time.sleep(0.1)


def restore_settings(session: Session) -> None:
    session.set_exposure(10_000)
    session.set_gain(2.0)
    wait_settled(session)


def straight_after_change_check(session: Session) -> Result:
    """Several settings changes, each followed at once by a capture."""

    name = "settling 1 a capture straight after each settings change has the new exposure and gain"
    changes = ((5_000, 1.0), (20_000, 2.5), (8_000, 4.0), (10_000, 2.0))
    seen: list[str] = []

    for image_id, (exposure_us, gain) in enumerate(changes, start=1001):
        session.set_exposure(exposure_us)
        session.set_gain(gain)

        session.capture(image_id)
        header = receive_image(session, image_id)

        seen.append(f"{header.exposure} us / {header.analogue_gain:.2f}")

        if not has_settings(header, exposure_us, gain):
            return Result(name, False, f"asked for {exposure_us} us / {gain:.2f}, got {seen[-1]}")

    return Result(name, True, f"{len(changes)} changes, each frame as asked: {', '.join(seen)}")


def capture_while_settling_check(session: Session) -> Result:
    """Hold every buffer but one, change a setting, and capture while the throwaway frames use that one."""

    name = "settling 2 a capture while settling holds the only free buffer is accepted, with the new settings"

    session.set_exposure(LONG_EXPOSURE)
    wait_settled(session)

    session.close_data()
    time.sleep(SETTLE)

    total = buffer_counts(session).total
    held = [1100 + i for i in range(total - 1)]

    for image_id in held:
        if (reply := session.capture(image_id)).status != Status.OK:
            return Result(name, False, f"capture {image_id} refused: {reply.text}")

    # The throwaway frames start at once, on the one free buffer, and the sensor is still at the long exposure.
    session.set_exposure(5_000)
    lent = settling_count(session)

    reply = session.capture(1199)

    if reply.status != Status.OK:
        return Result(name, False, f"refused while settling ({lent} buffer lent): {reply.text}")

    session.open_data()
    received = receive_in_order(session, total)

    restore_settings(session)

    if [header.image_id for header in received] != [*held, 1199]:
        return Result(name, False, f"received {[header.image_id for header in received]}")

    if lent != 1:
        return Result(name, False, f"STATUS showed {lent} buffers settling straight after the change, not 1")

    last = received[-1]

    if not has_settings(last, 5_000, 2.0):
        return Result(name, False, f"the capture was taken with {last.exposure} us / {last.analogue_gain:.2f}")

    return Result(name, True, f"accepted with {total - 1} of {total} buffers held and 1 settling; "
                              f"taken with {last.exposure} us")


def held_buffers_settle_later_check(session: Session) -> Result:
    """Every buffer held, then a settings change: settling waits for the first buffer to be delivered."""

    name = "settling 3 with every buffer held a settings change waits; the next capture after delivery has it"

    session.close_data()
    time.sleep(SETTLE)

    total = buffer_counts(session).total
    held = [1200 + i for i in range(total)]

    for image_id in held:
        if (reply := session.capture(image_id)).status != Status.OK:
            return Result(name, False, f"capture {image_id} refused: {reply.text}")

    session.set_exposure(7_000)
    lent = settling_count(session)
    refused = session.capture(1298)

    session.open_data()
    received = receive_in_order(session, total)

    session.capture(1299)
    after = receive_image(session, 1299)

    restore_settings(session)

    if lent != 0:
        return Result(name, False, f"{lent} buffers lent while every buffer was held")

    if refused.status == Status.OK:
        return Result(name, False, "a capture was accepted while every buffer was held")

    if not all(has_settings(header, 10_000, 2.0) for header in received):
        return Result(name, False, "a held frame doesn't have the settings it was captured with: "
                                   + ", ".join(f"{header.exposure} us" for header in received))

    if not has_settings(after, 7_000, 2.0):
        return Result(name, False, f"the capture after delivery was taken with {after.exposure} us")

    return Result(name, True, f"nothing lent and '{refused.text}'; {total} held frames at 10000 us, "
                              f"then {after.exposure} us")


def same_value_check(session: Session) -> Result:
    """Setting the exposure it already has starts no throwaway frames; a new value does."""

    name = "settling 4 setting a value to what it already is takes no throwaway frames; a new value does"

    session.set_exposure(LONG_EXPOSURE)
    wait_settled(session)

    session.set_exposure(LONG_EXPOSURE)
    same = settling_count(session)

    session.set_exposure(LONG_EXPOSURE - 50_000)
    different = settling_count(session)

    restore_settings(session)

    if same != 0:
        return Result(name, False, f"{same} buffers settling after setting the same exposure")

    if different == 0:
        return Result(name, False, "no buffer settling after setting a new exposure")

    return Result(name, True, f"same value: 0 settling; new value: {different} settling")


def recover_settings(session: Session) -> None:
    """recover(), and the default exposure and gain back, so a failed check can't leave its settings behind."""

    recover(session)
    restore_settings(session)


def run_settling(binary: Path, log_dir: Path) -> list[Result]:
    return run_one_server("settling", binary, log_dir / "pi_check_settling.log",
                          [straight_after_change_check, capture_while_settling_check, held_buffers_settle_later_check,
                           same_value_check], recover_settings)


# Drain: Ctrl-C with frames outstanding


def drain_on_ctrl_c_check(binary: Path, log_dir: Path) -> list[Result]:
    """Ctrl-C while frames are held: the server waits for the data client to take them all, then exits."""

    name = "drain 1 Ctrl-C with frames outstanding: the server delivers them all, then exits cleanly"
    results: list[Result] = []

    started, server, session = start_check("drain start", binary, log_dir / "pi_check_drain.log")
    results.append(started)

    try:
        if session is None:
            return results

        # One frame per buffer, none acknowledged yet: the first is in flight, the rest wait behind it.
        total = buffer_counts(session).total
        seqs: list[int] = []

        for image_id in range(901, 901 + total):
            reply = session.capture(image_id)

            if reply.status != Status.OK:
                results.append(Result(name, False, f"capture {image_id} refused: {reply.text}"))
                return results

            seqs.append(reply.frame_seq)

        first, _ = session.receive_frame(acknowledge=False)

        server.process.send_signal(signal.SIGINT)
        time.sleep(1.0)

        if not server.alive():
            results.append(Result(name, False, "the server exited without delivering the frames it held"))
            return results

        # Now take them all.
        data_socket(session).sendall(ACK)
        received = [first.frame_seq]

        for _ in range(total - 1):
            header, _ = session.receive_frame()
            received.append(header.frame_seq)

        try:
            code: int | None = server.process.wait(SHUTDOWN_TIMEOUT)
        except subprocess.TimeoutExpired:
            code = None

        log = server.log_text()

        if received != seqs:
            results.append(Result(name, False, f"received frames {received}, expected {seqs}"))
        elif code != 0:
            results.append(Result(name, False, f"exit code {code}" if code is not None else "didn't exit"))
        elif "Waiting for" not in log or "All frames delivered" not in log:
            results.append(Result(name, False, "exit code 0, but the log doesn't show it waiting, then delivering"))
        else:
            results.append(Result(name, True, f"waited, delivered all {total}, exit code 0"))

        return results

    except CHECK_ERRORS as error:
        results.append(Result(name, False, f"{type(error).__name__}: {error}"))
        return results

    finally:
        if session is not None:
            try:
                session.close()
            except OSError:
                pass

        server.kill()


def run_drain(binary: Path, log_dir: Path) -> list[Result]:
    return drain_on_ctrl_c_check(binary, log_dir)


# Preview: switching modes, and the preview's frames


PREVIEW_MIN_FPS = 36.0      # the camera runs the preview at 40 fps
PREVIEW_SWITCHES = 5


def open_viewer(client_id: int = 0x9E71E) -> socket.socket:
    sock = connect(HOST, PREVIEW_PORT, Role.PREVIEW, client_id, REPLY_TIMEOUT)
    sock.settimeout(FRAME_TIMEOUT)

    return sock


def preview_problem(header: PreviewHeader, jpeg: bytes) -> str:
    """What is wrong with a preview frame, or an empty string."""

    if header.pixel_format != JPEG_FOURCC or (header.width, header.height) != (640, 480):
        return f"a {header.width}x{header.height} frame in {fourcc_text(header.pixel_format)}, not 640x480 JPEG"

    try:
        size = jpeg_size(jpeg)

    except WireError as error:
        return str(error)

    if size != (640, 480):
        return f"the JPEG is {size[0]}x{size[1]}"

    return ""


def preview_with(viewer: socket.socket, exposure_us: int, gain: float, seconds: float) -> PreviewHeader | None:
    """Read preview frames until one is taken with about these settings (allowing for rounding), or the time is up.
    Frames already waiting in the connection come first."""

    deadline = time.monotonic() + seconds

    while time.monotonic() < deadline:
        header, _ = read_preview(viewer)

        if abs(header.exposure - exposure_us) <= max(400, exposure_us // 50) and abs(header.analogue_gain - gain) <= 0.1:
            return header

    return None


def preview_mode(session: Session) -> str:
    return session.status().get("mode", "")


def refused_while_held_check(session: Session) -> Result:
    """With a raw frame not yet acknowledged, PREVIEW_START is refused, and the frame is still delivered."""

    name = "preview 1 the preview is refused while a raw frame is held, and the frame still arrives"

    reply = session.capture(901)

    if reply.status != Status.OK:
        return Result(name, False, f"capture refused: {reply.text}")

    header, _ = session.receive_frame(acknowledge=False)
    refused = session.preview_start()

    data_socket(session).sendall(ACK)
    session.messages.wait_for_event(Event.FRAME_DELIVERED, header.frame_seq, REPLY_TIMEOUT)

    if refused.status != Status.ERROR or "not yet delivered" not in refused.text:
        return Result(name, False, f"PREVIEW_START with a frame held: {refused.status.name} {refused.text!r}")

    if preview_mode(session) != "capture":
        return Result(name, False, "the mode changed on a refused PREVIEW_START")

    return Result(name, True, f"refused: {refused.text!r}; frame {header.frame_seq} delivered afterwards")


def preview_runs_check(session: Session) -> Result:
    """PREVIEW_START: the reply, then PREVIEW_STARTED; whole 640x480 JPEGs at the camera's rate; STATUS says so;
    captures refused."""

    name = "preview 2 the preview starts, and sends whole 640x480 JPEGs at 40 fps"

    viewer = open_viewer()

    try:
        started = time.monotonic()
        reply = session.preview_start()
        switch = time.monotonic() - started

        if reply.status != Status.OK:
            return Result(name, False, f"PREVIEW_START: {reply.text!r}")

        session.messages.wait_for_event(Event.PREVIEW_STARTED, seconds=REPLY_TIMEOUT)

        # A second of frames first, so nothing left waiting in the connection is counted.
        settle_end = time.monotonic() + 1.0

        while time.monotonic() < settle_end:
            read_preview(viewer)

        count = 0
        sizes: list[int] = []
        seqs: list[int] = []
        window_end = time.monotonic() + 3.0

        while time.monotonic() < window_end:
            header, jpeg = read_preview(viewer)
            problem = preview_problem(header, jpeg)

            if problem:
                return Result(name, False, problem)

            count += 1
            sizes.append(len(jpeg))
            seqs.append(header.preview_seq)

        received_fps = count / 3.0

        if any(a >= b for a, b in zip(seqs, seqs[1:])):
            return Result(name, False, "preview_seq doesn't only go up")

        status = session.status()
        camera_fps = float(status.get("preview_fps", "0"))

        if status.get("mode") != "preview" or status.get("buffers_total") != "0":
            return Result(name, False, f"STATUS mode {status.get('mode')!r}, buffers_total {status.get('buffers_total')!r}")

        if status.get("preview_clients") != "1":
            return Result(name, False, f"STATUS preview_clients {status.get('preview_clients')!r}")

        refused = session.capture(902)

        if refused.status != Status.ERROR or refused.text != "Capture refused: preview running":
            return Result(name, False, f"capture while previewing: {refused.status.name} {refused.text!r}")

        detail = (f"switched in {switch:.2f} s; camera {camera_fps:.1f} fps, received {received_fps:.1f} fps; "
                  f"JPEG {min(sizes) / 1024:.1f} to {max(sizes) / 1024:.1f} KB")

        if camera_fps < PREVIEW_MIN_FPS or received_fps < PREVIEW_MIN_FPS:
            return Result(name, False, f"below {PREVIEW_MIN_FPS:.0f} fps: {detail}")

        return Result(name, True, detail)

    finally:
        viewer.close()


def preview_settings_check(session: Session) -> Result:
    """In preview mode, 100 ms at gain 2 is taken at the preview's longest exposure and a gain about 4 times higher;
    20 ms at gain 2 as it is."""

    name = "preview 3 the preview takes long exposures at its frame period, with the gain raised to make up"

    if preview_mode(session) != "preview":
        reply = session.preview_start()

        if reply.status != Status.OK:
            return Result(name, False, f"PREVIEW_START: {reply.text!r}")

    viewer = open_viewer()

    try:
        session.set_exposure(100_000)
        session.set_gain(2.0)

        cut = preview_with(viewer, 25_000, 8.0, 5.0)

        session.set_exposure(20_000)
        session.set_gain(2.0)

        plain = preview_with(viewer, 20_000, 2.0, 5.0)

        if cut is None:
            return Result(name, False, "no preview frame at about 25000 us, gain 8 within 5 s of asking for 100 ms, gain 2")

        if plain is None:
            return Result(name, False, "no preview frame at about 20000 us, gain 2 within 5 s of asking for it")

        return Result(name, True, f"100 ms x 2 taken at {cut.exposure} us x {cut.analogue_gain:.2f}; "
                                  f"20 ms x 2 at {plain.exposure} us x {plain.analogue_gain:.2f}")

    finally:
        restore_settings(session)
        viewer.close()


def preview_stops_check(session: Session) -> Result:
    """PREVIEW_STOP: the reply, then PREVIEW_STOPPED; no more preview frames; a capture works, with its settings."""

    name = "preview 4 the preview stops, frames stop, and captures work again with their settings"

    if preview_mode(session) != "preview":
        reply = session.preview_start()

        if reply.status != Status.OK:
            return Result(name, False, f"PREVIEW_START: {reply.text!r}")

    viewer = open_viewer()

    try:
        session.set_exposure(12_345)
        session.set_gain(1.5)

        started = time.monotonic()
        reply = session.preview_stop()
        switch = time.monotonic() - started

        if reply.status != Status.OK:
            return Result(name, False, f"PREVIEW_STOP: {reply.text!r}")

        session.messages.wait_for_event(Event.PREVIEW_STOPPED, seconds=REPLY_TIMEOUT)

        # Whatever was already on its way, then nothing.
        viewer.settimeout(1.0)

        try:
            while True:
                read_preview(viewer)

        except socket.timeout:
            pass

        viewer.settimeout(2.0)

        try:
            read_preview(viewer)
            return Result(name, False, "preview frames still arrive after PREVIEW_STOP")

        except socket.timeout:
            pass

        capture = session.capture(903)

        if capture.status != Status.OK:
            return Result(name, False, f"capture after stopping: {capture.text!r}")

        header = receive_image(session, 903)

        if header.status != FrameStatus.OK or not has_settings(header, 12_345, 1.5):
            return Result(name, False, f"capture after stopping: status {header.status.name}, taken with "
                                       f"{header.exposure} us / {header.analogue_gain:.2f}, not 12345 us / 1.50")

        return Result(name, True, f"switched back in {switch:.2f} s; capture taken with {header.exposure} us / "
                                  f"{header.analogue_gain:.2f}")

    finally:
        restore_settings(session)
        viewer.close()


def preview_switches_check(session: Session) -> Result:
    """Switch to the preview and back several times, with a preview frame and a capture each time: every switch
    works, and every raw buffer is free at the end."""

    name = f"preview 5 switching to the preview and back {PREVIEW_SWITCHES} times leaves everything working"

    viewer = open_viewer()

    try:
        for switch in range(1, PREVIEW_SWITCHES + 1):
            reply = session.preview_start()

            if reply.status != Status.OK:
                return Result(name, False, f"switch {switch}: PREVIEW_START: {reply.text!r}")

            header, jpeg = read_preview(viewer)
            problem = preview_problem(header, jpeg)

            if problem:
                return Result(name, False, f"switch {switch}: {problem}")

            reply = session.preview_stop()

            if reply.status != Status.OK:
                return Result(name, False, f"switch {switch}: PREVIEW_STOP: {reply.text!r}")

            capture = session.capture(910 + switch)

            if capture.status != Status.OK:
                return Result(name, False, f"switch {switch}: capture refused: {capture.text!r}")

            if receive_image(session, 910 + switch).status != FrameStatus.OK:
                return Result(name, False, f"switch {switch}: the capture failed")

        counts = buffer_counts(session)

        if counts.free != counts.total or counts.total == 0:
            return Result(name, False, f"buffers afterwards: {counts}")

        return Result(name, True, f"{PREVIEW_SWITCHES} switches each way; all {counts.total} buffers free")

    finally:
        viewer.close()


def recover_preview(session: Session) -> None:
    """Back to capture mode, with nothing held, after a check that may have failed part way."""

    if preview_mode(session) == "preview":
        session.preview_stop()

    recover(session)


def run_preview(binary: Path, log_dir: Path) -> list[Result]:
    return run_one_server("preview", binary, log_dir / "pi_check_preview.log",
                          [refused_while_held_check, preview_runs_check, preview_settings_check, preview_stops_check,
                           preview_switches_check],
                          recover_preview)



# Every group of checks, in the order "all" runs them.
GROUPS: dict[str, Callable[[Path, Path], list[Result]]] = {
    "lifecycle": run_lifecycle, "connections": run_connections, "buffers": run_buffers, "camera": run_camera,
    "protocol": run_protocol, "settling": run_settling, "preview": run_preview, "drain": run_drain,
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--server", type=Path, default=Path("server/build/server"), help="the server binary")
    parser.add_argument("--logs", type=Path, default=Path("/tmp"), help="folder for the server's log files")
    parser.add_argument("--group", choices=[*GROUPS, "all"], default="all",
                        help="which group of checks to run (default: all of them)")
    parser.add_argument("--server-args", default="", help="extra arguments for the server, e.g. server_sim's options")
    args = parser.parse_args()

    SERVER_ARGS.extend(args.server_args.split())

    if not args.server.is_file():
        print(f"No server binary at {args.server}. Build it first.")
        return 2

    busy = [port for port in (CONTROL_PORT, MESSAGE_PORT, DATA_PORT, PREVIEW_PORT) if port_in_use(port)]
    if busy:
        print(f"Something is already listening on port(s) {busy}. Stop any running server first.")
        return 2

    results: list[Result] = []

    for group, run in GROUPS.items():
        if args.group in (group, "all"):
            results += run(args.server, args.logs)

    print()
    for result in results:
        print(f"{'PASS' if result.passed else 'FAIL'}  {result.name}: {result.detail}")

    failed = sum(not result.passed for result in results)
    print(f"\n{len(results) - failed} passed, {failed} failed. Server logs: {args.logs}/pi_check_*.log")

    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
