# Remote Camera Server: Design Principles

The server runs on a Raspberry Pi. It takes raw frames from the camera when the client asks, and streams them over TCP to a Python client on another machine.

---

### 1. Captured data is never lost unless it truly can't be helped

Once the camera has taken a frame, the server keeps it until the client confirms it received the whole frame. A dropped connection means the frame is resent, not discarded. When resources run short, new captures are refused; frames already held are kept.

*Status: agreed, but not implemented yet. See [improvements.md](improvements.md).*

**Why:** each frame is a measurement taken at one moment and can't be taken again later. A refused capture is visible and can be retried. A silently dropped frame leaves a hole in the data that may not be noticed until much later.

### 2. Raw sensor data with manual exposure, set on each capture

The stream uses `StreamRole::Raw`. Auto-exposure is off, and exposure and gain are written into every capture request.

**Why:** the images are used as *data*, not pictures. Raw pixels are proportional to the light that hit the sensor and haven't been through the ISP's processing, which changes from frame to frame. Setting the controls on each request means a frame's metadata states exactly the settings it was taken with, instead of whatever the camera had drifted to. Skipping the ISP and compression also keeps the Pi's work to a minimum.

### 3. The client decides when frames are taken

There is no streaming. Each frame is a separate `CAPTURE` command.

**Why:** the client knows when a frame is needed, for example to line up with something else happening in an experiment. Raw frames are large (about 18 MB) and a continuous stream would overload the network, especially Wi-Fi. Taking frames only on request also means buffers are used only when there is something to deliver.

### 4. Thin server, smart client

The server only captures and moves bytes. Unpacking, display and analysis all happen in Python on the client.

**Why:** the client machine has much more processing power, and Python with numpy is far quicker to change than C++ that must be cross-built on the Pi. Keeping the server small means it rarely needs rebuilding or redeploying.

### 5. Data and Control kept separate

**Why:** Destination for camera data may be different from control

### 6. One client for the data

**Why:** Keep data rate and pi workload low, only ever need one destination for the data

### 6a. One client for control

**Why:** Single controller is all that is needed

### 6b. Multiple clients for messages

**Why:** It might be good for multiple devices to know what's going on, even though they're not in control

### 7. The network code knows nothing about the camera

The `TCPServer` classes expose `std::function` callback hooks, and `Main` connects them to libcamera.

**Why:** the server is developed on a Windows/WSL PC that has no libcamera. Keeping the networking free of libcamera means it can be built, read and tested there, against `dummy_server.py`. It also keeps the camera logic in one place (`Main`).

### 8. No network I/O on libcamera's thread

A completed request is only put on a queue; a worker thread does the sending.

**Why:** writing an 18 MB frame can take a relatively long time. Doing it inside libcamera's callback would stall the camera for every frame.

### 9. A client-chosen ID (cookie) on every frame

**Why:** the reply to a command and the frame it produced come back on different sockets, possibly out of step and to a different machine. A cookie chosen by the client lets it match each frame to the command that caused it, without the server having to keep track of what the client wants.

### 10. Packed C structs on the wire, and frames sent without copying

Headers are `#pragma pack(1)` structs written as raw bytes. Frame data goes straight from the `mmap`ed camera buffer to the socket.

**Why:** there is no serialisation library to depend on, and Python's `struct` reads the header in one line. Avoiding copies matters on a Pi, where copying large frames uses memory bandwidth needed elsewhere. Using the same byte order (little-endian) on both ends makes this portable enough.

### 11. Every thread can be stopped, and Ctrl-C shuts down cleanly

Loops wait with `poll` or timeouts and check `running_`. The main thread waits for Ctrl-C with `sigwait`.

**Why:** if the program is killed without cleanup, the camera stays acquired and the ports stay bound, so the next run fails until things time out or the Pi is restarted. Handling Ctrl-C in normal code, not a signal handler, means shutdown can safely stop the camera and join threads.

### 12. Develop on the PC, run on the Pi

CMake falls back to a local libcamera source tree when libcamera isn't installed. `remote_update.sh` pulls, builds and runs on the Pi.

**Why:** editing and IDE support are much better on the PC, and the Pi is used only to build and run the server. The CMake check refuses to use the fallback on a real Pi, so a Pi build can't quietly produce a broken binary.

### 13. As few dependencies as possible

The server uses only libcamera, the C++20 standard library, POSIX sockets and a single header file for parsing command-line options (cxxopts).

**Why:** the server has to build on a Pi with whatever its OS provides. Every extra dependency is something else to install, cross-build or keep compatible.

### 14. Crashing is not an option

"Normal errors" such as disconnections, should not cause crashes. Errors with the camera should be sent as text on the control stream.

**Why:** It is running headless as part of a larger embedded system and only connected to remotely, no simple option for restarting.