#!/usr/bin/env python3
"""Tests of the whole server against its simulated camera (server_sim), on the PC (docs/execution.md, stage 7).

Each test starts its own server_sim with the options it needs, on ports of its own:
  - no camera at first, then the camera appears; captures refused with the reason meanwhile;
  - frames that fail in the camera are reported and their buffers come back;
  - the camera disconnects mid-run with a frame still in it: that frame is reported lost (libcamera never
    returns it), frames already captured are still delivered, then the camera is reopened;
  - errors are pushed on the message port without any STATUS being sent;
  - a minute of random bytes on all three ports, after which the server still works.

Standard library only; speaks today's protocol (as of stage 6). Run in WSL:
  python3 server/tests/test_sim.py [--server server/build-wsl/server_sim] [--fuzz-seconds 60]
"""

from __future__ import annotations

import argparse
import random
import re
import socket
import struct
import subprocess
import sys
import time
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

HOST = "127.0.0.1"
CONTROL_PORT = 11001
MESSAGE_PORT = 11002
DATA_PORT = 11003

STATUS = b"\x00"
CAPTURE = b"\x01"
SET_EXPOSURE = b"\x02"
FRAME_HEADER = struct.Struct("<IQIqq")   # image_id, timestamp, bytesused, frame duration, exposure

TIMEOUT = 10.0
FRAME_BYTES = 64 * 1024


class Failure(Exception):
    pass


def check(condition: bool, what: str) -> None:
    if not condition:
        raise Failure(what)


@dataclass
class FrameHeader:
    image_id: int
    timestamp: int
    bytesused: int
    frame_duration: int
    exposure: int


class Sim:
    """A server_sim process with one client on each port."""

    def __init__(self, binary: Path, options: list[str], log_path: Path, connect_data: bool = True) -> None:
        ports = ["-c", str(CONTROL_PORT), "-m", str(MESSAGE_PORT), "-d", str(DATA_PORT)]
        self.log_path: Path = log_path
        self._log = open(log_path, "w")
        self.process: subprocess.Popen[bytes] = subprocess.Popen(
            [str(binary), *ports, "--sim-frame-bytes", str(FRAME_BYTES), *options],
            stdout=self._log, stderr=subprocess.STDOUT)

        self.messages: socket.socket = connect(MESSAGE_PORT)
        self.control: socket.socket = connect(CONTROL_PORT)
        self.data: socket.socket | None = connect(DATA_PORT) if connect_data else None
        self.text: str = ""

        time.sleep(0.3)

    def alive(self) -> bool:
        return self.process.poll() is None

    def close(self) -> None:
        for sock in (self.messages, self.control, self.data):
            if sock is not None:
                sock.close()

        if self.alive():
            self.process.terminate()

            try:
                self.process.wait(10)

            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()

        self._log.close()

    # Messages: everything received so far is kept in self.text, as messages aren't delimited.

    def read_messages(self, seconds: float) -> None:
        deadline = time.monotonic() + seconds

        while time.monotonic() < deadline:
            self.messages.settimeout(max(0.05, deadline - time.monotonic()))

            try:
                received = self.messages.recv(65536)

            except socket.timeout:
                return

            if not received:
                raise Failure("the message connection was closed")

            self.text += received.decode(errors="replace")

    def wait_for_text(self, text: str, seconds: float = TIMEOUT, count: int = 1) -> None:
        deadline = time.monotonic() + seconds

        while self.text.count(text) < count:
            if time.monotonic() > deadline:
                raise Failure(f"no {text!r} within {seconds:.0f} s (received {self.text[-500:]!r})")

            self.read_messages(0.2)

    def wait_open(self) -> None:
        """Wait until STATUS says the camera is open. (It usually opens before the test's message client has
        connected, so the "Camera opened" message is missed.)"""

        deadline = time.monotonic() + TIMEOUT

        while "Camera: open" not in self.status():
            if time.monotonic() > deadline:
                raise Failure("the camera did not open")

            time.sleep(0.2)

    def capture(self, image_id: int) -> None:
        self.control.sendall(CAPTURE + struct.pack("<Q", image_id))

    def set_exposure(self, microseconds: int) -> None:
        self.control.sendall(SET_EXPOSURE + struct.pack("<q", microseconds))
        self.wait_for_text("Set exposure time")

    def status(self) -> str:
        """STATUS, and the reply (found by its 'Camera:' line)."""

        before = len(self.text)
        self.control.sendall(STATUS)
        self.wait_for_text("Data client:", count=self.text.count("Data client:") + 1)

        return self.text[before:]

    # Data.

    def connect_data(self) -> None:
        self.data = connect(DATA_PORT)

    def receive_frame(self) -> tuple[FrameHeader, bytes]:
        check(self.data is not None, "no data client")
        assert self.data is not None

        self.data.settimeout(TIMEOUT)
        header = FrameHeader(*FRAME_HEADER.unpack(recv_exact(self.data, FRAME_HEADER.size)))
        body = recv_exact(self.data, header.bytesused)

        return header, body


def connect(port: int) -> socket.socket:
    deadline = time.monotonic() + TIMEOUT

    while True:
        try:
            return socket.create_connection((HOST, port), timeout=TIMEOUT)

        except OSError:
            if time.monotonic() > deadline:
                raise

            time.sleep(0.1)


def recv_exact(sock: socket.socket, count: int) -> bytes:
    data = bytearray(count)
    view = memoryview(data)
    position = 0

    while position < count:
        received = sock.recv_into(view[position:])

        if received == 0:
            raise Failure("data connection closed by the server")

        position += received

    return bytes(data)


def check_pattern(header: FrameHeader, body: bytes, image_id: int) -> None:
    """The simulated camera's frame: the image_id as 8 bytes, then byte i is (i & 0xff)."""

    check(header.image_id == image_id, f"frame for image ID {header.image_id}, expected {image_id}")
    check(struct.unpack_from("<Q", body)[0] == image_id, "the frame's pattern doesn't carry its image ID")
    check(all(body[i] == i & 0xff for i in range(8, len(body), 4093)), "the frame's pattern is wrong")


BUFFERS = re.compile(r"Buffers: \d+ capturing, \d+ ready, \d+ in flight, (\d+) free \(of (\d+)\)")


def buffers_free(sim: Sim) -> bool:
    """Whether STATUS says every buffer is free."""

    match = BUFFERS.search(sim.status())

    return match is not None and match.group(1) == match.group(2)


# Tests


def test_no_camera_then_camera_appears(binary: Path, logs: Path) -> None:
    """The first 3 opens fail. Meanwhile the error is pushed once (not on every retry), captures are refused
    with the reason; then the camera is opened, said so, and captures work. No STATUS is sent until the end."""

    sim = Sim(binary, ["--sim-fail-opens", "3"], logs / "test_sim_no_camera.log")

    try:
        sim.wait_for_text("No camera")

        sim.capture(1)
        sim.wait_for_text("Capture refused: no camera")

        # Opens fail at about 0, 3 and 6 s, then succeed at 9 s.
        sim.wait_for_text("Camera opened", seconds=15)

        # Pushed once, plus perhaps once more in the greeting if the client connected after the first push.
        pushes = sim.text.count("ERROR: No camera")
        check(pushes <= 2, f"the same open failure was pushed {pushes} times")

        sim.capture(2)
        header, body = sim.receive_frame()
        check_pattern(header, body, 2)

        check("Camera: open" in sim.status(), "STATUS doesn't say the camera is open")

    finally:
        sim.close()


def test_frame_failures_reported(binary: Path, logs: Path) -> None:
    """Every 2nd frame fails in the camera: those are reported and not sent; the rest arrive; no buffer is lost."""

    sim = Sim(binary, ["--sim-fail-every", "2"], logs / "test_sim_frame_failures.log")

    try:
        sim.wait_open()

        received: list[int] = []

        for image_id in range(10, 16):
            sim.capture(image_id)
            time.sleep(0.1)

        for _ in range(3):
            header, body = sim.receive_frame()
            check_pattern(header, body, header.image_id)
            received.append(header.image_id)

        sim.wait_for_text("failed in the camera", count=3)

        failed = [image_id for image_id in range(10, 16) if f"image ID {image_id} failed" in sim.text]

        check(sorted(received + failed) == list(range(10, 16)), f"received {received}, failed {failed}")
        check(buffers_free(sim), "not every buffer is free afterwards")

    finally:
        sim.close()


def test_disconnect_mid_run(binary: Path, logs: Path) -> None:
    """With no data client, frame 21 is captured, then the camera disconnects while frame 22 is still in it.
    As with libcamera, 22 never comes back: it must be reported lost rather than waited for. 21 is still
    delivered once a data client connects; then the camera is released and reopened, and works."""

    sim = Sim(binary, ["--sim-startup-frames", "0", "--sim-disconnect-after", "3"], logs / "test_sim_disconnect.log",
              connect_data=False)

    try:
        # Warm-up uses frames 1 and 2 (one per buffer); capture 21 is frame 3, after which the camera
        # disconnects. A long exposure keeps 22 queued behind 21, so it is in the camera at that moment.
        sim.wait_open()
        sim.set_exposure(300_000)

        # Today's protocol has no framing, so two commands sent together would be read as one (stage 8).
        sim.capture(21)
        time.sleep(0.1)
        sim.capture(22)

        sim.wait_for_text("Camera lost")
        sim.wait_for_text("image ID 22 was lost with the camera")
        check("image ID 21 was lost" not in sim.text, "frame 21, already captured, was reported lost")

        sim.capture(23)
        sim.wait_for_text("Capture refused: the camera was lost")

        sim.connect_data()

        header, body = sim.receive_frame()
        check_pattern(header, body, 21)

        # Reopened after the release (the first "Camera opened", at startup, may have been missed).
        sim.wait_for_text("Camera released")
        released = sim.text.index("Camera released")

        deadline = time.monotonic() + TIMEOUT

        while "Camera opened" not in sim.text[released:]:
            check(time.monotonic() < deadline, "the camera was not reopened")
            sim.read_messages(0.2)

        sim.capture(24)
        header, body = sim.receive_frame()
        check_pattern(header, body, 24)

        check(buffers_free(sim), "a buffer was not free after the reopen and capture")

    finally:
        sim.close()


def test_random_bytes(binary: Path, logs: Path, seconds: float) -> None:
    """Random bytes, and random connects and disconnects, on all three ports; then the server still works."""

    sim = Sim(binary, [], logs / "test_sim_random_bytes.log")
    generator = random.Random(1234)

    try:
        sim.wait_open()

        deadline = time.monotonic() + seconds

        while time.monotonic() < deadline:
            port = generator.choice([CONTROL_PORT, MESSAGE_PORT, DATA_PORT])

            try:
                sock = socket.create_connection((HOST, port), timeout=1)

                for _ in range(generator.randint(1, 20)):
                    sock.sendall(generator.randbytes(generator.randint(1, 2000)))

                sock.close()

            except OSError:
                pass

            check(sim.alive(), "the server exited")

        # The fuzzing connections replaced the session's control and data clients; start again.
        sim.messages.close()
        sim.control.close()

        if sim.data is not None:
            sim.data.close()

        time.sleep(0.5)
        check(sim.alive(), "the server exited")

        sim.messages = connect(MESSAGE_PORT)
        sim.control = connect(CONTROL_PORT)
        sim.data = connect(DATA_PORT)
        sim.text = ""
        time.sleep(0.5)

        # Frames captured by random CAPTURE bytes are delivered first; skip them.
        sim.capture(99)

        while True:
            header, body = sim.receive_frame()

            if header.image_id == 99:
                check_pattern(header, body, 99)
                break

    finally:
        sim.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--server", type=Path, default=Path("server/build-wsl/server_sim"))
    parser.add_argument("--logs", type=Path, default=Path("/tmp"))
    parser.add_argument("--fuzz-seconds", type=float, default=60.0)
    args = parser.parse_args()

    tests: list[tuple[str, Callable[[], None]]] = [
        ("no camera, then the camera appears", lambda: test_no_camera_then_camera_appears(args.server, args.logs)),
        ("frame failures reported", lambda: test_frame_failures_reported(args.server, args.logs)),
        ("disconnect mid-run", lambda: test_disconnect_mid_run(args.server, args.logs)),
        (f"{args.fuzz_seconds:.0f} s of random bytes", lambda: test_random_bytes(args.server, args.logs, args.fuzz_seconds)),
    ]

    failed = 0

    for name, test in tests:
        try:
            test()
            print(f"PASS  {name}")

        except (Failure, OSError, struct.error) as error:
            failed += 1
            print(f"FAIL  {name}: {type(error).__name__}: {error}")

    print(f"\n{len(tests) - failed} passed, {failed} failed. Server logs: {args.logs}/test_sim_*.log")

    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
