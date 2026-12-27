"""The loss test against the real server: every frame captured arrives exactly once, whatever happens to the
connections. For the control client and the data client on different machines, with the server on the Pi.

Three parts, each a separate command:

  1. On the data machine (start it first; leave it running):
       python tests/pi_loss_test.py receive --host <pi> --out received.jsonl
     Receives frames with the client package's DataClient and records each one. Every so often it drops its own data
     connection, so frames are cut off and resent. Stop it with Ctrl-C once the capture side has finished and
     it has gone quiet.

  2. On the control machine:
       python tests/pi_loss_test.py capture --host <pi> --count 1000 --out accepted.jsonl
     Captures until the server has accepted --count frames, dropping its own control and message connections
     at random points, and records every capture the server accepted, and every one whose reply was lost.
     To also test the network going away, turn off Wi-Fi or pull a cable on either machine while it runs.

  3. Anywhere, with both files:
       python tests/pi_loss_test.py check accepted.jsonl received.jsonl
     Passes if every accepted frame was received exactly once, whole; a frame nobody was told about may only
     come from a capture whose reply was lost.

Dropping connections uses the client package's internals on purpose (a test-only shortcut); applications never need to.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import random
import sys
import threading
import time
from collections.abc import Callable
from pathlib import Path
from typing import TextIO

REPOSITORY = Path(__file__).resolve().parents[1]

if str(REPOSITORY) not in sys.path:
    sys.path.insert(0, str(REPOSITORY))

from client import (CommandError, ConnectionConfig, ControlClient, DataClient, Frame, FrameFailed,  # noqa: E402
                        NotConnectedError, parse_status_text)

REPLY_TIMEOUT = 20.0


def write_line(out: TextIO, lock: threading.Lock, record: dict[str, object]) -> None:
    with lock:
        out.write(json.dumps(record) + "\n")
        out.flush()


# A connection's name, and what drops it.
DropAction = tuple[str, Callable[[], object]]


def drop_now_and_then(actions: list[DropAction], stop: threading.Event, every: tuple[float, float],
                      seed: int) -> None:
    """Call one of ``actions`` at random intervals until stop is set."""

    rng = random.Random(seed)

    while not stop.wait(rng.uniform(*every)):
        name, action = rng.choice(actions)
        print(f"dropping the {name} connection", flush=True)
        action()


def receive(arguments: argparse.Namespace) -> int:

    config = ConnectionConfig(host=arguments.host, data_port=arguments.data_port)
    lock = threading.Lock()
    count = 0

    with open(arguments.out, "a") as out:

        def on_frame(frame: Frame) -> None:
            nonlocal count
            count += 1

            write_line(out, lock, {"image_id": frame.image_id, "frame_seq": frame.frame_seq, "attempt": frame.attempt,
                                   "status": "OK", "length": len(frame.data),
                                   "expected_length": frame.stride * frame.height,
                                   "sha256": hashlib.sha256(frame.data).hexdigest()})

            if count % 50 == 0:
                print(f"{count} frames received", flush=True)

        def on_failed(failed: FrameFailed) -> None:
            write_line(out, lock, {"image_id": failed.image_id, "frame_seq": failed.frame_seq,
                                   "attempt": failed.attempt, "status": failed.status.name, "length": 0,
                                   "expected_length": 0, "sha256": ""})

        client = DataClient(config)
        client.on_frame(on_frame)
        client.on_frame_failed(on_failed)
        client.on_connection(lambda event: print(f"data {event.state}: {event.reason}", flush=True))
        client.start()

        stop = threading.Event()
        dropper = threading.Thread(
            target=drop_now_and_then,
            args=([("data", client._link.drop)], stop, (arguments.min_gap, arguments.max_gap), 2),
            daemon=True)

        if not arguments.no_drops:
            dropper.start()

        print("Receiving; press Ctrl-C to stop.")

        try:
            while True:
                time.sleep(1)

        except KeyboardInterrupt:
            pass

        stop.set()
        client.close()

    print(f"{count} frames received this run; records in {arguments.out}")

    return 0


def capture(arguments: argparse.Namespace) -> int:

    config = ConnectionConfig(host=arguments.host, control_port=arguments.control_port,
                              message_port=arguments.message_port)
    lock = threading.Lock()

    client = ControlClient(config)
    client.on_connection(lambda event: print(f"{event.socket} {event.state}: {event.reason}"))
    client.start()

    if not client.wait_connected(60):
        print("Couldn't connect to the server.")
        return 2

    stop = threading.Event()
    dropper = threading.Thread(
        target=drop_now_and_then,
        args=([("control", client._control.drop), ("message", client._messages._link.drop)], stop,
              (arguments.min_gap, arguments.max_gap), 1),
        daemon=True)

    if not arguments.no_drops:
        dropper.start()

    accepted = 0
    image_id = arguments.first_image_id

    with open(arguments.out, "a") as out:

        try:
            while accepted < arguments.count:

                image_id += 1

                if not client.wait_connected(REPLY_TIMEOUT * 3):
                    print("The control client didn't reconnect; stopping.")
                    return 1

                try:
                    reply = client.capture(image_id).result(REPLY_TIMEOUT)

                except CommandError as error:
                    # Every buffer held: the data side is behind. Nothing was captured.
                    if "buffers in use" not in str(error):
                        print(f"capture {image_id} refused: {error}")
                    time.sleep(0.1)
                    continue

                except (NotConnectedError, TimeoutError):
                    write_line(out, lock, {"kind": "unanswered", "image_id": image_id})
                    continue

                accepted += 1
                write_line(out, lock, {"kind": "accepted", "image_id": image_id, "frame_seq": reply.frame_seq})

                if accepted % 50 == 0:
                    print(f"{accepted} of {arguments.count} captures accepted")

        finally:
            stop.set()

    # Wait for the data side to take everything, so the server is left with nothing outstanding.
    print("All captures made; waiting for the data client to receive the rest.")

    deadline = time.monotonic() + 600

    while time.monotonic() < deadline:
        try:
            if client.wait_connected(REPLY_TIMEOUT):
                values = parse_status_text(client.status().result(REPLY_TIMEOUT).text)
                if values["buffers_free"] == values["buffers_total"]:
                    print("Nothing outstanding on the server. Stop the receiver, then run the check.")
                    break

        except (CommandError, NotConnectedError, TimeoutError):
            pass

        time.sleep(1)

    else:
        print("Frames are still outstanding on the server after 10 minutes.")

    client.close()

    return 0


def read_lines(path: Path) -> list[dict[str, object]]:
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def check(arguments: argparse.Namespace) -> int:

    captures = read_lines(arguments.accepted)
    frames = read_lines(arguments.received)

    accepted = {int(str(record["frame_seq"])): int(str(record["image_id"]))
                for record in captures if record["kind"] == "accepted"}
    unanswered = {int(str(record["image_id"])) for record in captures if record["kind"] == "unanswered"}

    seen: dict[int, int] = {}
    problems: list[str] = []

    for record in frames:
        seq = int(str(record["frame_seq"]))
        seen[seq] = seen.get(seq, 0) + 1

        if record["status"] != "OK":
            problems.append(f"frame {seq} (image ID {record['image_id']}) failed: {record['status']}")

        elif record["length"] != record["expected_length"]:
            problems.append(f"frame {seq} has {record['length']} bytes, expected {record['expected_length']}")

        if seq not in accepted and int(str(record["image_id"])) not in unanswered:
            problems.append(f"frame {seq} (image ID {record['image_id']}) arrived, but was never captured")

    missing = sorted(seq for seq in accepted if seq not in seen)
    duplicated = sorted(seq for seq, count in seen.items() if count > 1)

    problems += [f"frame {seq} (image ID {accepted[seq]}) never arrived" for seq in missing]
    problems += [f"frame {seq} arrived {seen[seq]} times" for seq in duplicated]

    print(f"{len(accepted)} captures accepted, {len(unanswered)} replies lost, {len(frames)} frames received")

    if problems:
        print(f"FAIL: {len(problems)} problem(s):")
        for problem in problems[:50]:
            print(f"  {problem}")
        return 1

    print("PASS: every accepted frame arrived exactly once, whole")

    return 0


def main() -> int:

    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parts = parser.add_subparsers(dest="part", required=True)

    for name in ("receive", "capture"):
        part = parts.add_parser(name)
        part.add_argument("--host", required=True, help="the Pi's address")
        part.add_argument("--out", type=Path, required=True, help="where to write the records (appended to)")
        part.add_argument("--min-gap", type=float, default=2.0, help="shortest time between dropped connections, s")
        part.add_argument("--max-gap", type=float, default=10.0, help="longest time between dropped connections, s")
        part.add_argument("--no-drops", action="store_true", help="don't drop connections on purpose")

        if name == "receive":
            part.add_argument("--data-port", type=int, default=10003)
        else:
            part.add_argument("--control-port", type=int, default=10001)
            part.add_argument("--message-port", type=int, default=10002)
            part.add_argument("--count", type=int, default=1000, help="captures to have accepted")
            part.add_argument("--first-image-id", type=int, default=int(time.time()) * 10000,
                              help="image IDs count up from here (default: from the clock, so runs don't overlap)")

    part = parts.add_parser("check")
    part.add_argument("accepted", type=Path)
    part.add_argument("received", type=Path)

    arguments = parser.parse_args()

    return {"receive": receive, "capture": capture, "check": check}[arguments.part](arguments)


if __name__ == "__main__":
    sys.exit(main())
