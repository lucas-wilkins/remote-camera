"""A data client program: receives frames with the client package's DataClient, and prints one JSON line per frame.

The integration tests run it as a separate process, so nothing quietly depends on the data client and the control
client sharing a process. It runs until its standard input is closed, then closes the data client and exits.

Each line: {"image_id", "frame_seq", "attempt", "status", "length", "sha256"}, with status "OK" or the name of the
frame's failure status, and length and sha256 of the frame's data (0 and "" for a failed frame).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
import threading
import time
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[1]

if str(REPOSITORY) not in sys.path:
    sys.path.insert(0, str(REPOSITORY))

from client import ConnectionConfig, DataClient, Frame, FrameFailed  # noqa: E402


def main() -> None:

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True, help="the data port")
    parser.add_argument("--queue-size", type=int, default=4, help="DataClient's queue_size")
    parser.add_argument("--delay", type=float, default=0.0, help="seconds spent on each frame, to be slow")
    arguments = parser.parse_args()

    config = ConnectionConfig(host=arguments.host, data_port=arguments.port, backoff=(0.2, 1.0))
    output = threading.Lock()

    def emit(record: dict[str, object]) -> None:
        with output:
            sys.stdout.write(json.dumps(record) + "\n")
            sys.stdout.flush()

    def on_frame(frame: Frame) -> None:
        emit({"image_id": frame.image_id, "frame_seq": frame.frame_seq, "attempt": frame.attempt, "status": "OK",
              "length": len(frame.data), "sha256": hashlib.sha256(frame.data).hexdigest()})

        if arguments.delay:
            time.sleep(arguments.delay)

    def on_failed(failed: FrameFailed) -> None:
        emit({"image_id": failed.image_id, "frame_seq": failed.frame_seq, "attempt": failed.attempt,
              "status": failed.status.name, "length": 0, "sha256": ""})

    client = DataClient(config, queue_size=arguments.queue_size)
    client.on_frame(on_frame)
    client.on_frame_failed(on_failed)
    client.start()

    # Until the test closes our standard input.
    sys.stdin.read()

    client.close()


if __name__ == "__main__":
    main()
