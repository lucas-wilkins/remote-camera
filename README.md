# remote-camera

Get full-resolution raw images from a Raspberry Pi, remotely, over a network. It is designed for integration and automation, for getting physically useful values for scientific use, and for distributing over multiple machines in complex setups.

You use it from Python, with the `client` API, and there is a simple Qt system for debugging in `gui/`.

Developed with the Raspberry Pi HQ camera (imx477) on a Raspberry Pi 3B+.

## What it does

- **Raw images with the values you need to use them:** each capture is the sensor's own 12-bit values (4056×3040, Bayer), with no processing, delivered as a numpy array. With it come the exposure time and analogue gain the camera actually used (which can differ slightly from what was asked for), the frame duration, and a timestamp.
- **Settings you can trust:** after a change of exposure or gain, the next capture is taken with the new settings. The server waits until the camera confirms they are in use.
- **No lost frames:** a frame stays on the Pi until the receiving computer confirms it has it, and is sent again if the connection drops. If frames can't be sent fast enough, further captures are refused with an error, never dropped.
- **Built for automation:** every command gets a reply, success or the reason it failed, and everything that happens to a frame is reported as a message your program can act on. Connections that drop are noticed and restored by themselves, on both sides.
- **Spread over several machines:** commands, raw frames, messages and the preview each have their own network connection, so each can be handled by a different computer. For example, an experiment controller sends commands, a storage machine receives the frames, and any number of programs log the messages. One program can also do all of it.
- **A live preview, for setting up:** about 40 frames a second at 640×480 JPEG, with the same field of view as a capture, for pointing and focusing the camera. Raw captures are paused while it runs.

## Running the server on the Pi

The server is a program in this repository that has to be built on the Pi first (see [Building the server](#building-the-server)). Once built, start it from the repository's folder:

```
server/build/server
```

It listens on ports 10001 to 10004 (see [Ports](#ports)). To use other ports: `server/build/server -c 10001 -m 10002 -d 10003 -p 10004`.

To stop it, press **Ctrl-C**. It first finishes sending any frames already taken, then exits. Press Ctrl-C a second time to exit straight away; it lists any frames left unsent.

If the camera isn't connected, or another program is using it, the server still starts, reports that it has no camera, and keeps trying to open it every 3 s.

### Starting the server when the Pi boots

To have the server start by itself whenever the Pi boots, build it, then run this once from the repository's folder, as the user the server should run as:

```
bash install_service.sh
```

It installs a systemd service called `remote-camera` and starts it. Any arguments are passed on to the server, for example other ports: `bash install_service.sh -c 11001 -m 11002 -d 11003 -p 11004`. To change them, run it again with the new ones. The service also restarts the server if it ever exits with an error. Control it with `sudo systemctl stop remote-camera`, `start`, `restart` (after rebuilding) and `disable` (to stop it starting at boot), and follow its output with `journalctl -u remote-camera -f`.

While the service is running, stop it before running the server by hand, or `remote_update.sh`: only one server can use the ports and the camera at a time.

### Building the server

On Raspberry Pi OS, install the tools and libraries once:

```
sudo apt install git cmake g++ pkg-config libcamera-dev libturbojpeg0-dev
```

Then get the code into `~/remote-camera` and build it:

```
git clone <repository-url> ~/remote-camera
cd ~/remote-camera
cmake -S server -B server/build
cmake --build server/build --target server
```

After the first clone, `remote_update.sh` does the rest in one go: it pulls the latest code, builds it, and starts the server. Run it from the repository's folder:

```
cd ~/remote-camera
bash remote_update.sh
```

## Using the Python API

The API is the `client` package in this repository. It needs Python 3.11 or later and numpy. Run your program from the repository's folder, or add that folder to `PYTHONPATH`, so that `import client` finds it.

There is one client for each connection, so each part of a setup can run wherever it is needed:

| Client | What it does |
|---|---|
| `ControlClient` | sends commands, and gets their replies and every message |
| `DataClient` | receives raw frames |
| `MessageClient` | listens to messages only |
| `PreviewClient` | receives preview frames |
| `RemoteCamera` | a `ControlClient` and a `DataClient` together, for one program that does both |

Each one connects in the background, reconnects by itself, and is closed with `close()` or at the end of a `with` block.

### Take an image

```python
from client import ConnectionConfig, RemoteCamera

config = ConnectionConfig(host="<pi-address>")

with RemoteCamera(config) as cam:
    cam.wait_connected(10)

    cam.control.set_exposure(20_000).result(10)   # microseconds
    cam.control.set_gain(2.0).result(10)

    cam.control.capture(image_id=1).result(10)
    frame = cam.data.wait_for_frame(image_id=1, timeout=30)

pixels = frame.to_array()                         # (3040, 4056) uint16, raw Bayer values
print(frame.exposure, frame.gain, frame.timestamp, frame.bayer_order)
```

- Each command returns straight away. `.result(timeout)` waits for the server's reply, and raises `CommandError` with the server's reason if it refused, for example because every buffer is still waiting to be sent.
- `image_id` is your own label for the capture, such as a step number in an experiment. It comes back with the frame and with every message about it, so you can match them up.
- `frame.exposure` (µs) and `frame.gain` are the values the camera actually used; `frame.timestamp` is when the frame was taken, in ns since the Unix epoch.

### Receive frames on another machine

The program that sends commands and the one that receives frames don't have to be the same, or on the same computer. A receiver on its own:

```python
from client import ConnectionConfig, DataClient

def save(frame):
    frame.to_array().tofile(f"image_{frame.image_id}.raw")

data = DataClient(ConnectionConfig(host="<pi-address>"))
data.on_frame(save)
data.start()
```

`save` is called for every frame, in the order they were taken. If it is slow, the server holds the next frames back until it catches up; none are dropped.

### Follow what happens

```python
from client import ConnectionConfig, MessageClient

messages = MessageClient(ConnectionConfig(host="<pi-address>"))
messages.on_message(lambda message: print(message.status.name, message.event.name, message.text))
messages.start()
```

This gets the replies to every client's commands, and events such as a frame captured or delivered, the camera lost or found, and the preview started or stopped. `message.event` says which, so a program can act on it, for example by starting the next step once `FRAME_DELIVERED` arrives. A `ControlClient`, such as `cam.control`, gets the same messages with `on_message`.

### Use the preview to set up

```python
from client import ConnectionConfig, ControlClient, PreviewClient

config = ConnectionConfig(host="<pi-address>")

with ControlClient(config) as control, PreviewClient(config) as preview:
    control.wait_connected(10)
    control.preview_start().result(10)

    frame = preview.wait_for_preview(timeout=10)  # the newest frame
    image = frame.to_bgr()                        # (480, 640, 3); needs OpenCV: pip install opencv-python

    control.preview_stop().result(30)
```

`frame.jpeg` holds the JPEG bytes, if you'd rather decode them yourself. A preview client only ever gets the newest frame, so a slow program skips frames rather than falling behind. Up to four can watch at once. Captures are refused until the preview is stopped.

### In a Qt program

`client.qt` turns each client's events into Qt signals, delivered on the GUI thread: `MessageSignals`, `DataSignals`, `PreviewSignals` and `CameraSignals`. The windows in `gui/` use them.

## Checking things with the GUI

The windows in `gui/` are a simple way to check the camera and the connection by hand: see the preview, try settings, take a test capture, and watch what the server reports. On the computer running them you need Python 3.11 or later, with PySide6 and numpy:

```
pip install PySide6 numpy
```

From the repository's folder, run:

```
python -m gui --host <pi-address>
```

Three windows open: **Camera Control**, **Camera Data** and **Camera Preview**. Then:

1. Click **Connect** in each window.
2. In Camera Control, click **Start preview**. The live view appears in Camera Preview, with the frame rate and the exposure and gain in use.
3. Change **Exposure** or **Gain** and click Set exposure or Set gain; the preview follows.
4. Click **Stop preview**.
5. Click **Capture**. The raw frame appears in Camera Data, with its settings and pixel statistics.

Camera Control logs every reply and message from the server. Each window can also run on its own, on whichever computer needs it:

```
python -m gui.control_window --host <pi-address>
python -m gui.data_window --host <pi-address>
python -m gui.preview_window --host <pi-address>
```

## Ports

| Port | Used for | Clients at once |
|---|---|---|
| 10001 | commands | 1 (a new one replaces the old) |
| 10002 | replies and messages | up to 8 |
| 10003 | raw frames | 1 (a new one replaces the old) |
| 10004 | preview frames | up to 4 |

## More

- [docs/protocol.md](docs/protocol.md): the network protocol, byte by byte, for writing a client in another language.
- [docs/server_design.md](docs/server_design.md): why the server works the way it does.
- Tests: `run_all_tests.sh` on the Pi runs the server's tests, the hardware checks and the end-to-end tests.
