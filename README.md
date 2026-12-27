# remote-camera

A server that runs on a Raspberry Pi with a camera (developed with the HQ camera, imx477), and a Python client API and Qt GUI for controlling it over the network. It takes full-resolution raw captures, delivered without loss, and also gives a low-resolution live preview for pointing and focusing.

## How it works

The server opens four TCP ports. Each does one job, and a program connects only to the ones it needs:

| Port | Name | What it carries | Clients |
|---|---|---|---|
| 10001 | control | commands: capture, set exposure, set gain, status, start and stop the preview | one |
| 10002 | message | replies to commands, and news: frames captured and delivered, camera lost or found, preview started or stopped | up to 8 |
| 10003 | data | raw frames, each acknowledged by the client | one |
| 10004 | preview | JPEG preview frames, newest first | up to 4 |

So the parts can run on different machines. For example, a laptop can send commands, a workstation with lots of disk can receive the raw frames, and someone at the camera can watch the preview on a third machine. All of them can also run in one program.

- **Raw frames aren't lost.** Each frame stays in the camera's buffer until the data client acknowledges it. If the data connection drops, even partway through a frame, the frame is sent again from the start when a data client reconnects. While no data client is connected, frames wait at the server. When every buffer is waiting, further captures are refused with an error, so nothing is ever dropped.
- **Clients reconnect on their own.** The server and the clients notice dead connections, and each port recovers independently: losing the control client doesn't affect the data port, and the other way round.
- **Exposure and gain** apply to the captures after them. The server takes throwaway frames until the camera confirms the new settings are in use, and each frame reports the exposure and gain it was actually taken with.
- **Preview mode** runs the camera continuously at about 40 fps (640×480 JPEG, same field of view as a capture). Captures are refused while it runs. Exposures longer than 25 ms are previewed at 25 ms with the gain raised to match, so the preview is as bright as a capture would be.

The wire protocol is specified in [docs/protocol.md](docs/protocol.md), and the reasons behind the design are in [docs/server_design.md](docs/server_design.md).

| Folder | What it is |
|---|---|
| `server/` | the C++ server (libcamera) |
| `client/` | the Python client API |
| `gui/` | Qt windows built on the API |
| `tests/` | end-to-end tests of the API against the server |
| `docs/` | the protocol, design notes and plans |

## 1. Starting the server on the Pi

Install the build tools and libraries (Raspberry Pi OS):

```
sudo apt install cmake g++ pkg-config libcamera-dev libturbojpeg0-dev
```

Clone the repository to `~/remote-camera`, then from there:

```
bash remote_update.sh
```

This pulls the latest code, builds the server in `server/build`, and starts it. To build and start it by hand instead:

```
cmake -S server -B server/build
cmake --build server/build --target server
server/build/server
```

The server listens on ports 10001–10004. To use others: `server/build/server -c 10001 -m 10002 -d 10003 -p 10004`.

- If the camera is missing or in use by another program, the server still starts, reports "no camera", and tries again every 3 s.
- **Ctrl-C** (or SIGTERM) waits until every frame already captured has been delivered, then exits. Press Ctrl-C again to exit straight away; the server lists the frames it is leaving behind.

## 2. A quick preview with the GUI

On any machine that can reach the Pi, with Python 3.11 or later and PySide6 and numpy installed (`pip install PySide6 numpy`), from the repository root:

```
python -m gui --host <pi-address>
```

This opens three windows:

- **Camera Control:** sends commands, and shows every message from the server.
- **Camera Data:** shows the raw frames received.
- **Camera Preview:** the live view.

Click **Connect** in each window, then **Start preview** in the control window. The preview window shows the live view, with the frame rate and the exposure and gain in use. Set exposure and Set gain change the preview too. When you're done, click **Stop preview**; **Capture** then takes a raw frame, which appears in the data window.

Each window also runs on its own, on whichever machine needs it:

```
python -m gui.control_window --host <pi-address>
python -m gui.data_window --host <pi-address>
python -m gui.preview_window --host <pi-address>
```

## 3. Using the API

The API is the `client` package. It needs Python 3.11 or later and numpy. Run your program from the repository root, or put the repository root on `PYTHONPATH`, so that `import client` finds it.

There is one class per port: `ControlClient`, `MessageClient`, `DataClient` and `PreviewClient`. `RemoteCamera` is a `ControlClient` and a `DataClient` together, for a program that both captures and receives. Every client connects in the background, reconnects by itself, and is closed with `close()` or by leaving a `with` block.

**Capture a frame and receive it:**

```python
from client import ConnectionConfig, RemoteCamera

config = ConnectionConfig(host="192.168.1.9")

with RemoteCamera(config) as cam:
    cam.wait_connected(10)

    cam.control.set_exposure(20_000).result(10)   # microseconds
    cam.control.set_gain(2.0).result(10)

    cam.control.capture(image_id=1).result(10)    # the OK reply: the capture was accepted
    frame = cam.data.wait_for_frame(image_id=1, timeout=30)

    pixels = frame.to_array()                     # (height, width) uint16 raw Bayer values
    print(frame.exposure, frame.gain, frame.bayer_order, pixels.mean())
```

- Commands return a handle at once; `.result(timeout)` waits for the server's reply. An error reply, such as a refused capture, raises `CommandError` with the server's text.
- `image_id` is your own label for a capture. The server only passes it back with the frame and its messages.

**Receive frames as they arrive,** for example on the machine that stores them:

```python
from client import ConnectionConfig, DataClient

data = DataClient(ConnectionConfig(host="192.168.1.9"))
data.on_frame(lambda frame: frame.to_array().tofile(f"frame_{frame.image_id}.raw"))
data.start()
```

A frame is acknowledged only once the API has it, and a slow listener makes the server hold later frames back rather than drop them.

**Listen to messages,** without sending commands:

```python
from client import ConnectionConfig, MessageClient

messages = MessageClient(ConnectionConfig(host="192.168.1.9"))
messages.on_message(lambda message: print(message.status.name, message.event.name, message.text))
messages.start()
```

A `ControlClient` receives the same messages, through `cam.control.on_message(...)`.

**Watch the preview:**

```python
from client import ConnectionConfig, ControlClient, PreviewClient

config = ConnectionConfig(host="192.168.1.9")

with ControlClient(config) as control, PreviewClient(config) as preview:
    control.wait_connected(10)
    control.preview_start().result(10)

    frame = preview.wait_for_preview(timeout=10)   # the newest frame
    image = frame.to_bgr()                         # needs OpenCV: pip install opencv-python

    control.preview_stop().result(30)
```

Only the newest preview frame is ever kept, so a slow program skips frames rather than falling behind. `frame.jpeg` holds the JPEG bytes, if you'd rather decode them some other way.

**In a Qt program,** `client.qt` relays each client's events as Qt signals on the GUI thread: `MessageSignals`, `DataSignals`, `PreviewSignals` and `CameraSignals`. The windows in `gui/` show how to use them.
