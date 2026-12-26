#!/usr/bin/env python3
"""Tests of the whole server against its simulated camera (server_sim), on the PC.

Each test starts its own server_sim with the options it needs, on ports of its own:
  - no camera at first, then the camera appears; captures refused with the reason meanwhile;
  - frames that fail in the camera are reported, sent as headers with their failure, and their buffers come back;
  - the camera disconnects mid-run with a frame still in it: that frame is failed (libcamera never returns it),
    frames already captured are still delivered, then the camera is reopened;
  - each frame's events come after its capture's reply, and every message client sees the same messages;
  - protocol errors: an acknowledgement with no frame waiting, an extra acknowledgement, the wrong version;
  - two commands in one send, and one command sent a byte at a time;
  - a minute of random bytes and random commands on all three ports, after which the server still works.

Standard library only; speaks protocol v1 through wire.py. Run in WSL:
  python3 server/tests/test_sim.py [--server server/build-wsl/server_sim] [--fuzz-seconds 60]
"""

from __future__ import annotations

import argparse
import random
import socket
import struct
import subprocess
import sys
import time
from collections.abc import Callable
from pathlib import Path

from wire import (ACK, HELLO, VERSION, Command, Event, FrameStatus, ImageHeader, Message, MessageListener, Role,
                  Session, Status, WireError, capture_payload, closed_by_server, connect_raw, encode_command,
                  encode_hello, exposure_payload, gain_payload, recv_exact)

HOST = "127.0.0.1"
CONTROL_PORT = 11001
MESSAGE_PORT = 11002
DATA_PORT = 11003

FRAME_BYTES = 64 * 1024


class Failure(Exception):
    pass


def check(condition: bool, what: str) -> None:
    if not condition:
        raise Failure(what)


class Sim:
    """A server_sim process, and a session (control, message and data clients) on it."""

    def __init__(self, binary: Path, options: list[str], log_path: Path, connect_data: bool = True) -> None:
        ports = ["-c", str(CONTROL_PORT), "-m", str(MESSAGE_PORT), "-d", str(DATA_PORT)]

        self.log_path: Path = log_path
        self._log = open(log_path, "w")
        self.process: subprocess.Popen[bytes] = subprocess.Popen(
            [str(binary), *ports, "--sim-frame-bytes", str(FRAME_BYTES), *options],
            stdout=self._log, stderr=subprocess.STDOUT)

        self.session: Session = Session(HOST, CONTROL_PORT, MESSAGE_PORT, DATA_PORT, connect_data=connect_data)

    @property
    def messages(self) -> MessageListener:
        return self.session.messages

    def alive(self) -> bool:
        return self.process.poll() is None

    def close(self) -> None:
        try:
            self.session.close()

        except OSError:
            pass

        if self.alive():
            self.process.terminate()

            try:
                self.process.wait(10)

            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()

        self._log.close()


def check_pattern(header: ImageHeader, body: bytes, image_id: int) -> None:
    """The simulated camera's frame: the image_id as 8 bytes, then byte i is (i & 0xff)."""

    check(header.status == FrameStatus.OK, f"frame for image ID {header.image_id} has status {header.status.name}")
    check(header.image_id == image_id, f"frame for image ID {header.image_id}, expected {image_id}")
    check(header.bytesused == FRAME_BYTES, f"frame of {header.bytesused} bytes, expected {FRAME_BYTES}")
    check(struct.unpack_from("<Q", body)[0] == image_id, "the frame's pattern doesn't carry its image ID")
    check(all(body[i] == i & 0xff for i in range(8, len(body), 4093)), "the frame's pattern is wrong")


def check_ok(reply: Message, what: str) -> None:
    check(reply.status == Status.OK, f"{what}: {reply.status.name} {reply.text!r}")


def is_camera_error(message: Message) -> bool:
    return message.status == Status.ERROR and message.event == Event.CAMERA_UNAVAILABLE


# Tests


def test_no_camera_then_camera_appears(binary: Path, logs: Path) -> None:
    """The first 3 opens fail. Meanwhile the error is pushed once (not on every retry), and captures are refused
    with the reason; then the camera opens, that is pushed, and captures work. No STATUS is sent until the end."""

    sim = Sim(binary, ["--sim-fail-opens", "3"], logs / "test_sim_no_camera.log")

    try:
        # The greeting, or the push if it came after, says there's no camera.
        sim.messages.wait_for("no-camera message", is_camera_error)

        refused = sim.session.capture(1)
        check(refused.status == Status.ERROR and "no camera" in refused.text, f"capture not refused: {refused.text!r}")
        check(refused.frame_seq == 0, "a refused capture has a frame_seq")

        # Opens fail at about 0, 3 and 6 s, then succeed at 9 s.
        sim.messages.wait_for_event(Event.CAMERA_AVAILABLE, seconds=15)

        # Pushed once, plus once in the greeting.
        pushes = sim.messages.count(is_camera_error)
        check(pushes <= 2, f"the same open failure was pushed {pushes} times")

        reply = sim.session.capture(2)
        check_ok(reply, "capture 2")

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 2)
        check(header.frame_seq == reply.frame_seq, "the frame's frame_seq doesn't match the capture's reply")

        check(sim.session.status().get("camera") == "available", "STATUS doesn't say the camera is available")

    finally:
        sim.close()


def test_frame_failures_reported(binary: Path, logs: Path) -> None:
    """Every 2nd frame fails in the camera: those are reported, and sent as headers with no image; the rest
    arrive whole; no buffer is lost."""

    sim = Sim(binary, ["--sim-fail-every", "2"], logs / "test_sim_frame_failures.log")

    try:
        sim.session.wait_open()

        # frame_seq -> image_id
        seqs: dict[int, int] = {}
        received: list[ImageHeader] = []

        # Two buffers: capture two, receive two, and so on.
        for first in range(10, 16, 2):
            for image_id in (first, first + 1):
                reply = sim.session.capture(image_id)
                check_ok(reply, f"capture {image_id}")
                seqs[reply.frame_seq] = image_id

            for _ in range(2):
                header, body = sim.session.receive_frame()
                received.append(header)

                if header.status == FrameStatus.OK:
                    check_pattern(header, body, header.image_id)

                else:
                    check(header.status == FrameStatus.CAMERA_ERROR, f"failed frame has status {header.status.name}")
                    check(header.bytesused == 0 and body == b"", "a failed frame was sent with an image")

        check(sorted(h.frame_seq for h in received) == sorted(seqs), "not every capture was sent to the data client")

        failed = [h.frame_seq for h in received if h.status != FrameStatus.OK]
        check(len(failed) == 3, f"{len(failed)} frames failed, expected 3")

        for frame_seq in failed:
            event = sim.messages.wait_for_event(Event.FRAME_FAILED, frame_seq)
            check(event.status == Status.ERROR and event.image_id == seqs[frame_seq], "wrong FRAME_FAILED message")

        check(sim.session.buffers_free(), "not every buffer is free afterwards")

    finally:
        sim.close()


def test_disconnect_mid_run(binary: Path, logs: Path) -> None:
    """With no data client, frame 21 is captured, then the camera disconnects while frame 22 is still in it.
    As with libcamera, 22 never comes back: it is failed rather than waited for, and sent as CANCELLED. 21 is
    still delivered once a data client connects; then the camera is released and reopened, and works."""

    sim = Sim(binary, ["--sim-startup-frames", "0", "--sim-disconnect-after", "5"], logs / "test_sim_disconnect.log",
              connect_data=False)

    try:
        # Warm-up uses frames 1 and 2 (one per buffer); the new exposure's 2 throwaway frames are 3 and 4;
        # capture 21 is frame 5, after which the camera disconnects. A long exposure keeps 22 queued behind
        # 21, so it is in the camera at that moment.
        sim.session.wait_open()
        check_ok(sim.session.set_exposure(300_000), "set exposure")

        reply_21 = sim.session.capture(21)
        reply_22 = sim.session.capture(22)
        check_ok(reply_21, "capture 21")
        check_ok(reply_22, "capture 22")

        sim.messages.wait_for_text("Camera lost")

        lost = sim.messages.wait_for_event(Event.FRAME_FAILED, reply_22.frame_seq)
        check("lost with the camera" in lost.text, f"unexpected FRAME_FAILED text {lost.text!r}")
        check(sim.messages.count(lambda m: m.event == Event.FRAME_FAILED and m.frame_seq == reply_21.frame_seq) == 0,
              "frame 21, already captured, was reported failed")

        refused = sim.session.capture(23)
        check(refused.status == Status.ERROR and "camera was lost" in refused.text, f"capture 23: {refused.text!r}")

        sim.session.open_data()

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 21)

        header, body = sim.session.receive_frame()
        check(header.image_id == 22 and header.status == FrameStatus.CANCELLED and body == b"",
              f"frame 22 arrived as {header.status.name} with {len(body)} bytes")

        # Released, then reopened.
        released = sim.messages.wait_for_text("Camera released")
        start = sim.messages.messages.index(released)

        sim.messages.wait_for("camera reopened",
                              lambda m: m.event == Event.CAMERA_AVAILABLE and sim.messages.messages.index(m) > start)

        check_ok(sim.session.set_exposure(10_000), "set exposure")
        check_ok(sim.session.capture(24), "capture 24")

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 24)

        check(sim.session.buffers_free(), "a buffer was not free after the reopen and capture")

    finally:
        sim.close()


def test_event_order_and_listeners(binary: Path, logs: Path) -> None:
    """Each capture's reply comes before its frame's CAPTURED event, which comes before DELIVERED (sent once the
    frame is acknowledged). A second message client, which only listens, receives the same messages."""

    sim = Sim(binary, ["--sim-startup-frames", "0"], logs / "test_sim_event_order.log")
    listener = MessageListener(HOST, MESSAGE_PORT, 0x115E7E4)

    try:
        sim.session.wait_open()
        check_ok(sim.session.set_exposure(100), "set exposure")

        for image_id in range(30, 50):
            reply = sim.session.capture(image_id)
            check_ok(reply, f"capture {image_id}")

            header, _ = sim.session.receive_frame()
            check(header.frame_seq == reply.frame_seq, "frames out of order")

            delivered = sim.messages.wait_for_event(Event.FRAME_DELIVERED, reply.frame_seq)
            captured = sim.messages.wait_for_event(Event.FRAME_CAPTURED, reply.frame_seq)

            order = sim.messages.messages
            check(order.index(reply) < order.index(captured) < order.index(delivered),
                  f"capture {image_id}: reply, CAPTURED and DELIVERED out of order")

        # The listener sees the same stream from when it connected: the greeting, then the session's messages.
        last = sim.messages.messages[-1]
        listener.wait_for("the session's last message", lambda m: m == last)

        start = sim.messages.messages.index(listener.messages[1])
        check(listener.messages[1:] == sim.messages.messages[start:], "the listener's messages differ")

    finally:
        listener.close()
        sim.close()


def test_protocol_errors(binary: Path, logs: Path) -> None:
    """An acknowledgement with no frame waiting, or an extra one, ends the data connection, and is reported; the
    wrong version is answered with the server's Hello, then closed. Frames are never lost along the way."""

    sim = Sim(binary, ["--sim-startup-frames", "0"], logs / "test_sim_protocol_errors.log")

    try:
        sim.session.wait_open()

        # An acknowledgement with nothing sent.
        assert sim.session.data is not None
        sim.session.data.sendall(ACK)

        check(closed_by_server(sim.session.data), "an acknowledgement with no frame didn't end the connection")
        sim.messages.wait_for("protocol error report", lambda m: m.status == Status.ERROR and "protocol error" in m.text)

        # An extra acknowledgement: the frame was delivered, then the connection ends.
        sim.session.open_data()
        reply = sim.session.capture(60)
        check_ok(reply, "capture 60")

        header, body = sim.session.receive_frame(acknowledge=False)
        check_pattern(header, body, 60)

        assert sim.session.data is not None
        sim.session.data.sendall(ACK + ACK)

        check(closed_by_server(sim.session.data), "an extra acknowledgement didn't end the connection")
        sim.messages.wait_for_event(Event.FRAME_DELIVERED, reply.frame_seq)

        # The next data client still gets the next frame.
        sim.session.open_data()
        check_ok(sim.session.capture(61), "capture 61")

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 61)

        # A client speaking another version: told the server's version, then closed, and the current data
        # client is left alone.
        other = connect_raw(HOST, DATA_PORT)
        other.sendall(encode_hello(Role.DATA, 7, version=VERSION + 1))

        _, version, _, _ = HELLO.unpack(recv_exact(other, HELLO.size))
        check(version == VERSION, f"the server answered with version {version}")
        check(closed_by_server(other), "the server didn't close a connection with the wrong version")
        other.close()

        check_ok(sim.session.capture(62), "capture 62")

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 62)

    finally:
        sim.close()


def test_command_framing(binary: Path, logs: Path) -> None:
    """Two commands in one send are both answered, in order; one command sent a byte at a time is answered once."""

    sim = Sim(binary, [], logs / "test_sim_command_framing.log")

    try:
        sim.session.wait_open()

        # Two in one send.
        sim.session.control.sendall(encode_command(Command.SET_GAIN, 101, gain_payload(3.0))
                                    + encode_command(Command.SET_EXPOSURE, 102, exposure_payload(20_000)))

        first = sim.session.reply(101)
        second = sim.session.reply(102)
        check_ok(first, "SET_GAIN")
        check_ok(second, "SET_EXPOSURE")
        check(sim.messages.messages.index(first) < sim.messages.messages.index(second), "replies out of order")

        status = sim.session.status()
        check(status.get("gain") == "3.0" and status.get("exposure_us") == "20000", f"settings not applied: {status}")

        # A byte at a time.
        command = encode_command(Command.CAPTURE, 103, capture_payload(70))

        for i in range(len(command)):
            sim.session.control.sendall(command[i:i + 1])
            time.sleep(0.02)

        reply = sim.session.reply(103)
        check_ok(reply, "CAPTURE sent byte by byte")

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 70)

        check(sim.messages.count(lambda m: m.request_id == 103) == 1, "the command was answered more than once")

    finally:
        sim.close()


def fuzz_bytes(generator: random.Random, port: int) -> bytes:
    """Random bytes, or a valid Hello for the port's role followed by random commands or bytes."""

    role = {CONTROL_PORT: Role.CONTROL, MESSAGE_PORT: Role.MESSAGE, DATA_PORT: Role.DATA}[port]

    if generator.random() < 0.3:
        return generator.randbytes(generator.randint(1, 2000))

    sent = encode_hello(role, generator.getrandbits(64))

    for _ in range(generator.randint(1, 10)):
        if port == CONTROL_PORT and generator.random() < 0.8:

            # A command: any type, a payload of the right length or not. Exposures stay short.
            command = generator.randint(0, 5)
            payload = generator.randbytes(generator.choice([0, 4, 8, generator.randint(0, 64)]))

            if command == Command.SET_EXPOSURE and len(payload) == 8:
                payload = exposure_payload(generator.randint(-10, 50_000))

            sent += encode_command(command, generator.getrandbits(32), payload)

        else:
            sent += generator.randbytes(generator.randint(1, 200))

    return sent


def test_random_bytes(binary: Path, logs: Path, seconds: float) -> None:
    """Random bytes, random commands, and random connects and disconnects, on all three ports; then the server
    still works."""

    sim = Sim(binary, ["--sim-startup-frames", "0"], logs / "test_sim_random_bytes.log")
    generator = random.Random(1234)

    try:
        sim.session.wait_open()

        deadline = time.monotonic() + seconds

        while time.monotonic() < deadline:
            port = generator.choice([CONTROL_PORT, MESSAGE_PORT, DATA_PORT])

            try:
                sock = socket.create_connection((HOST, port), timeout=1)
                sock.sendall(fuzz_bytes(generator, port))
                time.sleep(generator.choice([0, 0, 0.01, 0.05]))
                sock.close()

            except OSError:
                pass

            check(sim.alive(), "the server exited")

        # The fuzzing connections replaced the session's control and data clients; start again.
        sim.session.close()
        time.sleep(0.5)
        check(sim.alive(), "the server exited")

        sim.session = Session(HOST, CONTROL_PORT, MESSAGE_PORT, DATA_PORT)

        # Frames captured by random CAPTURE commands are delivered first.
        check_ok(sim.session.set_exposure(10_000), "set exposure")
        sim.session.drain_frames(seconds=30)

        reply = sim.session.capture(99)
        check_ok(reply, "capture 99")

        header, body = sim.session.receive_frame()
        check_pattern(header, body, 99)
        check(header.frame_seq == reply.frame_seq, "the frame's frame_seq doesn't match the capture's reply")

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
        ("event order, and a second listener", lambda: test_event_order_and_listeners(args.server, args.logs)),
        ("protocol errors", lambda: test_protocol_errors(args.server, args.logs)),
        ("command framing", lambda: test_command_framing(args.server, args.logs)),
        (f"{args.fuzz_seconds:.0f} s of random bytes", lambda: test_random_bytes(args.server, args.logs, args.fuzz_seconds)),
    ]

    failed = 0

    for name, test in tests:

        try:
            test()
            print(f"PASS  {name}")

        except (Failure, WireError, OSError, struct.error, ValueError) as error:
            failed += 1
            print(f"FAIL  {name}: {type(error).__name__}: {error}")

    print(f"\n{len(tests) - failed} passed, {failed} failed. Server logs: {args.logs}/test_sim_*.log")

    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
