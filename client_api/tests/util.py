import threading
import time
from collections.abc import Callable


def wait_until(predicate: Callable[[], bool], timeout: float = 5.0, interval: float = 0.01) -> None:
    """Poll ``predicate`` until it is true; fail the calling test with AssertionError if it never is."""

    deadline = time.monotonic() + timeout

    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(interval)

    raise AssertionError(f"condition not met within {timeout} s")


def api_threads() -> list[threading.Thread]:
    return [t for t in threading.enumerate() if t.name.startswith("client_api-")]
