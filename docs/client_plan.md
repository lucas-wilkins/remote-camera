# Client API Plan

The goal is a clean Python API for the remote camera. It should listen for data and messages, raise events when they arrive, and send control commands. It must not depend on any GUI.

The API is new code in a **`client_api/` folder** alongside the old `client/` and `server/`. Nothing in the old `client/` is changed. The API borrows ideas and code from it by copying and fixing it, never by importing from it.

> **Since done:** the old client has been removed, and `client_api/` renamed `client/`. Below, `client/` names the API's folder, except in §1, where it means the old client (`simple_gui.py`, `read_raw.py`, `settings.py` and so on).

The API talks only to the **v1 server**: the protocol specified in [protocol.md](protocol.md) and planned in [improvements.md](improvements.md) §3.4. It does not support today's protocol.

It follows the server's principles in [server_design.md](server_design.md).

## 1. What existed in the old `client/`, to copy from

These are reference material only.

| Existing | Worth copying | Problem to fix in the copy |
|---|---|---|
| `recv_exact` (`read_from_remote.py`) | Exact reads into a preallocated buffer | — |
| `convert_raw` (`read_raw.py`) | Unpacking 12-bit packed raw data into numpy | Width, height and padding are hard-coded. Stride is wrong when a row's byte width is a multiple of 32. In v1, the geometry comes from the frame header instead |
| `ControlClient` (`simple_gui.py`) | Sending commands | Tied to the window. Errors are swallowed and the socket is closed silently. `struct.pack('f')` uses native byte order, not `'<f'` |
| Message and data loops (`simple_gui.py`) | Reading on a background thread | Qt widgets are updated from background threads, which Qt doesn't allow. No reconnect |

## 2. Design principles for the API

1. **Three independent clients, matching the server's principle 5.** Any of them can be used without the others, in different processes or on different machines:
   - `MessageClient` only listens on the message socket. Several can be connected at once (protocol.md §3.3), for loggers, monitors and the like.
   - `ControlClient` sends commands on the control socket. It also opens its own message connection, with the same `client_id`, because that is where replies arrive.
   - `DataClient` receives frames on the data socket.

   A small `RemoteCamera` wrapper combines `ControlClient` and `DataClient` for the common case where one program does both.
2. **No GUI and no plotting in the API.** Only the standard library and numpy. Qt support is a separate module (`qt.py`) that is only imported when used.
3. **Events are pushed to listeners**, and blocking calls are offered alongside them for scripts. A program can register callbacks, or simply call `wait_for_frame()`.
4. **Connections look after themselves.** The API detects disconnects, reconnects with backoff, and reports each change as an event. Callers don't have to manage sockets.
5. **No silent failures.** Every failure either raises an exception from the call that caused it, or produces an event. Nothing is caught and only printed.
6. **The protocol lives in one module.** Byte layouts, `struct` formats and constants are all in `protocol.py`.
7. **No data lost on the client side** (server principle 1). Each frame is acknowledged once it is in the API's own queue, and the queue is bounded. If a program can't keep up, the API stops reading, the server holds the frames and refuses new captures, and nothing is dropped.
8. **Threads, not asyncio.** Each client runs a socket reader thread and a dispatcher thread for listeners.

## 3. Layout

```
client/
  __init__.py        # public exports only
  protocol.py        # constants, struct formats, encode/decode (protocol.md v1)
  transport.py       # connect, recv_exact, keepalive, reconnect loop with backoff
  events.py          # event dataclasses, listener registry, dispatcher thread
  messages.py        # MessageClient
  control.py         # ControlClient (uses a MessageClient internally for replies)
  data.py            # DataClient
  frame.py           # Frame, raw unpacking (based on the old client's read_raw.py, fixed)
  camera.py          # RemoteCamera = ControlClient + DataClient
  qt.py              # QObject with Qt signals, for GUIs; the only module that imports PySide6
  tests/
    fake_server.py   # a fake v1 server built on protocol.py, for the tests
    conftest.py      # pytest fixtures: the fake server and connected clients
    test_*.py        # pytest
```

The API has its own `ConnectionConfig` (below) and doesn't use the old client's `settings.py`.

## 4. API sketch

### Configuration

```python
@dataclass
class ConnectionConfig:
    host: str = "192.168.1.9"
    control_port: int = 10001
    message_port: int = 10002
    data_port: int = 10003
    reconnect: bool = True
    backoff: tuple[float, float] = (0.5, 10.0)   # first and maximum retry delay, in seconds
    connect_timeout: float = 5.0
```

### Messages

```python
msgs = MessageClient(config)
msgs.on_message(lambda m: print(m.status, m.event, m.text))   # every message the server sends
msgs.on_connection(lambda e: print(e.state))
msgs.start()

m = msgs.wait_for_message(timeout=5)              # alternative for scripts: blocking pull
msgs.close()
```

- Read-only: it sends nothing after the handshake.
- It sees everything sent on the message port: replies to every control client, frame events and camera events. Each `Message` carries `client_id` and `request_id`, so a subscriber can tell replies apart if it wants to.
- No backlog: messages sent while it is disconnected are gone. After each (re)connect the server sends the current camera state first.

### Control

```python
ctrl = ControlClient(config)
ctrl.on_message(lambda m: print(m.text))          # every message on its message connection, as for MessageClient
ctrl.on_connection(lambda e: print(e.state))      # connected / disconnected / reconnecting
ctrl.start()                                      # returns at once; connects and reconnects in the background

ctrl.set_exposure(10_000)                         # microseconds; checked before sending
ctrl.set_gain(2.0)
handle = ctrl.capture(image_id=None)              # image_id is your own label; random 64-bit if not given
reply = ctrl.status().result(timeout=2)           # waits for the matching reply

ctrl.close()                                      # or: with ControlClient(config) as ctrl: ...
```

- `ControlClient` owns a control connection and a message connection, which it connects and reconnects together, with one `client_id`. It matches replies by `client_id` and `request_id`, ignoring replies meant for other control clients, and passes every message to its own `on_message` listeners.
- Commands raise `NotConnectedError` if either of its sockets is down. They are not queued silently.
- Every command returns a `CommandHandle`, which behaves like a `concurrent.futures.Future`. It completes with the server's reply, matched by `request_id`. An `ERROR` reply sets a `CommandError`.
- `capture()` is a command like the others: its `CommandHandle` completes with the server's reply, and `handle.image_id` gives the label that was sent. The API does not track what happens to captures afterwards. The server's frame events (`FRAME_CAPTURED`, `FRAME_DELIVERED`, `FRAME_FAILED`, protocol.md §5) reach the program through `on_message` with their `event`, `image_id` and `frame_seq` decoded, so a program that wants to follow its captures can subscribe to them. The API only passes them on.
- Commands are never resent automatically. If the connection drops before a reply arrives, the handle fails with `NotConnectedError` and the program decides what to do.

### Data

```python
data = DataClient(config, queue_size=4)
data.on_frame(handle_frame)                       # called with a Frame, in capture order
data.on_frame_failed(lambda f: log(f.image_id))   # the camera reported this frame as failed
data.start()

frame = data.wait_for_frame(timeout=10)           # alternative for scripts: blocking pull
frame = data.wait_for_frame(image_id=handle.image_id, timeout=10)   # first frame with this label
```

- A **`Frame`** holds the header fields (`image_id`, `frame_seq`, `timestamp`, `exposure`, `gain`, `frame_duration`, `width`, `height`, `stride`, `pixel_format`, `attempt`) and the raw bytes. `frame.to_array()` unpacks it to a `uint16` numpy array the first time it's called, using the geometry from the header.
- **Order of work for each frame:** receive the whole frame, skip it if it's a duplicate (same `frame_seq`), put it on the API's queue, *then* acknowledge it, then hand it to listeners. The acknowledgement therefore never waits for user code (improvements.md §4). Duplicates are still acknowledged.
- `queue_size` limits how many frames can wait for listeners. When the queue is full, the reader stops before acknowledging, which pushes back on the server instead of dropping frames.

### Both together

```python
with RemoteCamera(config) as cam:                 # starts both clients
    h = cam.control.capture()
    frame = cam.data.wait_for_frame(image_id=h.image_id, timeout=10)
```

### Events

Events are small frozen dataclasses: `ConnectionEvent(socket, state, reason)`, `Message(text, status, event, client_id, request_id, image_id, frame_seq)`, `Frame`, `FrameFailed`. Listeners are registered with `on_*()`, which returns a handle that can be used to remove them.

**Which thread runs listeners.** Each client has one dispatcher thread that calls listeners in order. A slow listener therefore delays later events but never the socket reader. A listener that raises is logged and reported as an event, and never stops the dispatcher. GUIs use `qt.py` instead, which turns each event into a Qt signal so the handler runs on the GUI thread.

### Errors

`RemoteCameraError` is the base class, with `NotConnectedError`, `CommandError` (the server sent an ERROR reply), `ProtocolError` (bad header, magic or version; the connection is dropped and reconnected) and `TimeoutError`. Invalid arguments raise `ValueError` before anything is sent.

## 5. Phases

1. **Core API.** `protocol.py`, `transport.py` (keepalive, `TCP_NODELAY`, reconnect), `events.py`, `frame.py`, `MessageClient`, `ControlClient`, `DataClient` and `RemoteCamera`, all speaking v1. `tests/fake_server.py` speaks v1, including holding frames until acknowledged and resending them.
2. **Qt adapter.** `qt.py`.

The API is tested against the fake server until the server reaches v1 ([execution.md](execution.md) stage 8). After that, it is tested against the real server as well.
