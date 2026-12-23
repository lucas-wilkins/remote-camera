# Live preview: plan

A plan for a live, low-resolution video preview from the camera, for focusing and framing, alongside the existing raw captures. Nothing here has been built. §9 lists the decisions that are yours before it starts.

## 1. What is wanted

- **A live view** at a higher frame rate than raw captures can give, at a lower resolution, in whatever format is easiest. It is for seeing what the camera is doing (focus, framing, light), not for measurement.
- **Exposure and gain stay settable** from the control port, as now.
- **Raw captures keep their minimal overhead.** The raw path (request pool, hold until acknowledged, single write from the mapped buffer) does not change.
- **The preview may go to a different machine** from the raw data. A new port or new connections are fine.

## 2. Constraints this has to respect

From [server_design.md](server_design.md):

| Principle | What it means for the preview |
|---|---|
| 1. Captured data is never lost | Applies to raw frames only. Preview frames are disposable: a slow preview client gets fewer frames, never a backlog, and never delays a raw frame. |
| 2. Raw data, manual exposure on each capture | Raw stays `StreamRole::Raw`, AE off. Preview requests carry the same exposure and gain, so the preview shows what a capture would get, and the sensor doesn't flip between settings. |
| 3. The client decides when frames are taken | Still true for raw frames. The preview is a separate, small stream, and runs only while someone is watching it (§5.5). |
| 4. Thin server | The server passes the ISP's output on as it comes; colour conversion and display happen on the client. |
| 5, 6. Data and control separate; one data client | The preview gets its own port, separate from the data port, and may have several viewers, like the message port. |
| 8. No network I/O on libcamera's thread | The completion callback only copies the small preview frame and requeues its request; a preview thread does the sending. |
| 10. No copies of large frames | Raw frames are still sent from the mapped buffer. A preview frame is small (§5.4), so it is copied once, which frees its camera buffer at once. |
| 13. Few dependencies | The default format needs nothing new. JPEG would add libjpeg (§5.4, decision 1). |
| 14. Crashing is not an option | A preview client can come and go, or stall, at any time without affecting anything else. |

From the buffer rules agreed earlier: buffers and requests are created when the camera opens and kept until it closes. The preview adds a second set, made at the same time.

## 3. What the camera can do

**A second stream from the ISP.** On the Pi, a camera configuration can have a raw stream and a processed stream together: the processed one comes from the ISP, at a smaller size, in YUV or RGB. This is how `rpicam-hello` runs; its log on the Pi shows `(0) 2028x1520-YUV420 (1) 2028x1520-SBGGR12_CSI2P/RAW`. A request can carry a buffer for either stream or both. In a request without a raw buffer, the pipeline uses buffers of its own for the raw image.

**The frame-rate ceiling is set by the sensor mode,** and the sensor mode is set by the raw stream's size. The imx477's modes:

| Sensor mode | Fastest |
|---|---|
| 4056×3040, full resolution (used for raw captures today) | 10 fps |
| 2028×1520, 2×2 binned | 40 fps |
| 2028×1080, binned and cropped | 50 fps |
| 1332×990, binned and cropped | 120 fps |

While the raw stream is full resolution, the preview is limited to **about 10 fps**, and less with exposures over 100 ms, since a frame can't be shorter than its exposure. Going faster means switching the sensor to a binned mode, which needs the camera stopped, reconfigured and its buffers reallocated (§4, option B).

## 4. Options

| | How | For | Against |
|---|---|---|---|
| **A. A second ISP stream, always configured** (recommended) | The camera opens with a raw stream (full resolution, as now) and a small YUV stream. Preview requests carry only a YUV buffer; capture requests carry only a raw buffer, exactly as now. | No reconfiguration, ever. Buffers made once, at open. Raw path unchanged. Exposure and gain behave as now. Captures can be taken while previewing. | About 10 fps at most. Some extra camera memory (§6). |
| **B. A "focus mode" that switches the sensor mode** | A command stops the camera, reconfigures it in a binned mode with a fast preview, and back again afterwards. | 40 fps or more. | Every switch stops the camera and reallocates every buffer, which the buffer rules avoid; held raw frames must be delivered first, as when the camera is lost; raw captures are refused, or come out binned, while in focus mode; a switch takes up to a second. |
| **C. Preview made from raw frames** | Capture raw frames continuously and shrink them. | Nothing new in the camera. | 18 MB per frame through the Pi; no faster than option A; breaks principle 3. |
| **D. A separate program** (`rpicam-vid` and similar) | Run it alongside. | No code. | Only one program can hold the camera. |

**Recommendation: A**, built so that B could be added later as a separate mode if 10 fps turns out not to be enough. The rest of this plan is option A.

## 5. Design (option A)

### 5.1 Camera

- **Configuration:** `generateConfiguration({StreamRole::Raw, StreamRole::Viewfinder})`. The raw stream stays at the sensor's full size. The viewfinder stream is set to `YUV420` at the preview size (default 640×480, a startup option). If validation adjusts the raw stream, opening fails, as it would today.
- **Two pools, made at open, freed at close:**
  - the raw pool, exactly as now (one request per raw buffer, `PendingFrames`, hold until acknowledged);
  - a preview pool: 3 YUV buffers, one request each, each mapped once. It never touches `PendingFrames`.
- **Preview requests are queued only while at least one preview client is connected** (§5.5). At most 2 are queued at a time, so a capture queued behind them waits at most 2 frames (about 200 ms at 10 fps).
- **Every request, raw or preview, carries AE off and the current exposure and gain** (principle 2). A raw frame's header still reports what the camera actually used. The 2-frame settling rule is unchanged.
- **Completion:** the callback sees which pool the request belongs to. A raw request goes on exactly as now. A preview request is copied into the newest-frame slot (§5.2), reused and queued again straight away, if anyone is still watching.
- **Warm-up, losing the camera and reopening** apply to both pools together. Warm-up uses raw requests, as now. Preview requests are cancelled with the rest, and no preview is sent while there's no camera.
- **The simulated camera** gets a viewfinder stream too: a moving test pattern at the preview size, with the exposure and gain in its metadata. Everything above can then be tested on the PC.

### 5.2 Server

- **A new `PreviewServer` on port 10004** (role 3), derived from `TCPServer` like `MessageServer`. Several viewers at once (up to 4), the same handshake, keepalive and newest-connection-closes-oldest rule.
- **Newest frame wins.** There is one slot holding the newest preview frame. Each viewer has its own "last frame sent" counter, and its sending thread sends whatever is newest when its socket can take it. A slow viewer skips frames; a stalled one is dropped after `SEND_TIMEOUT`, like a stalled message client. Nothing queues up.
- **Separate from the raw path:** its own thread and its own buffers. The data port's thread never waits for it.
- **`STATUS`** gets a line: `preview: 2 viewers, 640x480 YUV420, 9.8 fps`.

### 5.3 Protocol additions (protocol.md, version stays 1)

- `Role` 3, `PREVIEW`, default port 10004.
- After the handshake the server sends frames; the client sends nothing (anything sent is a protocol error, as on the message port).
- Each frame is a `PreviewHeader` followed by its bytes:

| Field | Type | |
|---|---|---|
| `magic` | `uint32` | `"RPVW"` |
| `preview_seq` | `uint64` | counts preview frames since the camera opened; gaps show skipped frames |
| `timestamp` | `int64` | ns since the Unix epoch |
| `exposure` | `int32` | µs actually used |
| `analogue_gain` | `float` | actually used |
| `width`, `height` | `uint32` | |
| `stride` | `uint32` | bytes per line of the Y plane |
| `pixel_format` | `uint32` | DRM fourcc: `YU12` for YUV420 (or `JPEG`, decision 1) |
| `length` | `uint32` | bytes that follow |

Preview frames have no `image_id`: they aren't captures, and the server has no opinion on image IDs (the agreed rule).

### 5.4 Format and network load

The ISP hands over YUV420. Sending it unchanged is the easiest, and needs nothing new on the Pi or in `client_api` (numpy converts it to RGB). The cost is bandwidth:

| Preview | Bytes per frame | At 10 fps |
|---|---|---|
| YUV420, 640×480 | 460 KB | 4.6 MB/s (37 Mbit/s) |
| YUV420, 1014×760 | 1.2 MB | 12 MB/s (92 Mbit/s) |
| Grey only (Y plane), 640×480 | 307 KB | 3.1 MB/s |
| JPEG, 640×480 | about 40 KB | 0.4 MB/s |

On wired Ethernet the uncompressed preview is fine. Over Wi-Fi it competes with raw transfers, which share the Pi's network link even when they go to another machine. JPEG would cut the load by about ten times, but adds libjpeg to the server (principle 13). This plan starts with YUV420 and keeps `pixel_format` in the header so JPEG can be added later without changing the protocol.

**For focusing, a crop beats more pixels.** libcamera's `ScalerCrop` control crops the ISP's outputs without affecting the raw stream. A later command could show a small region at full sensor resolution in the same 640×480, which shows focus far better than a larger whole-frame preview, at no extra bandwidth.

### 5.5 Turning it on and off

The preview runs while at least one preview client is connected, and stops when the last one goes. There are no new control commands, and the camera does no extra work when nobody is watching. A startup option, `--preview off`, removes the stream from the configuration entirely, for setups that never use it. (Decision 3 is whether to add explicit commands instead.)

### 5.6 Client side

- **`client_api/preview.py`:** `PreviewClient(config)` with `on_preview(listener)` and `wait_for_preview()`. It reconnects like the other clients and never acknowledges. Its queue holds only the newest frame, so a slow listener skips frames rather than delaying them. `PreviewFrame` holds the header fields and bytes, with `to_rgb()` and `to_grey()` (numpy).
- **`client_api/qt.py`:** `PreviewSignals`, which relays newest-frame-wins and never makes the API wait for the GUI (unlike `DataSignals`).
- **`gui/preview_window.py`:** the live view, with the frame rate and the exposure and gain in use. It can run on its own (`python -m gui.preview_window --host …`) on any machine. The control window gets a "Preview" button that opens it.

## 6. Effect on what exists today

- **Capture latency:** with the preview running, a capture waits behind at most 2 queued preview requests (about 200 ms at 10 fps). With no viewer, nothing changes.
- **Camera memory (CMA):** 3 preview buffers (about 1.4 MB at 640×480), plus the raw buffers the pipeline keeps for requests without one (each 18.5 MB; how many is set in the Pi's pipeline configuration file). Step 1 measures this. If the default 256 MB of CMA turns out to be tight, the Pi's `dtoverlay` setting can raise it.
- **CPU:** the ISP does the scaling. The server copies 460 KB per preview frame and writes it to each viewer: a few percent of one core at 10 fps.
- **Network:** §5.4. The preview is the first thing that runs continuously, so it's the part to watch on Wi-Fi.
- **The raw path:** unchanged, apart from the request completion callback choosing between the two pools.

## 7. Testing

- **Unit tests (PC):** `PreviewServer`'s newest-frame-wins slot (a slow viewer skips, a stalled viewer is dropped, others carry on); the handshake for role 3; the preview pool never touching `PendingFrames`.
- **Simulated camera (PC):** preview frames flow while a viewer is connected and stop when it goes; captures during the preview arrive whole and in order; a stalled viewer never delays a raw frame; settings changes show in preview metadata.
- **End-to-end (PC and Pi):** `PreviewClient` against the server; captures with the preview running lose nothing (the loss test with a viewer attached).
- **Pi checks, new group `preview`:**
  1. the camera opens with both streams; the measured CMA use and the buffer counts are printed;
  2. the preview runs at its expected rate (about 10 fps) at a short exposure, and slows as the exposure lengthens;
  3. a capture taken during the preview arrives whole, with the exposure and gain asked for;
  4. a viewer that stops reading is dropped, and raw captures carry on unaffected.

## 8. Steps

Each step builds and passes all existing tests before the next starts. Stage-style handoff notes go in execution.md, as before. The code itself names no steps, as with stage 11.

1. **Prove it on the Pi:** a small program, like `camera_cycle_check`, that opens the camera with raw and viewfinder streams and runs preview-only requests, then raw-only requests between them. It reports the frame rate, the metadata and the camera memory used. If the pipeline refuses or misbehaves, the plan is revised here, before anything else is built.
2. **Protocol:** add §5.3 to protocol.md, with test vectors.
3. **Camera backend:** the second stream and the preview pool in `CameraBackend`, `libcamera_backend.cpp` and the simulated camera.
4. **`PreviewServer`,** with unit tests.
5. **Wiring in `Main`:** the preview runs while viewers are connected, controls go on every request, the `STATUS` line and the startup options. Plus `server_sim` tests and the Pi-check group.
6. **`client_api`:** `PreviewClient`, `PreviewFrame` and `PreviewSignals`, tested against the fake server (which gets a preview port).
7. **GUI:** the preview window and the control window's button, plus end-to-end tests.

## 9. Decisions for you

1. **Format:** uncompressed YUV420, with nothing new to install (recommended to start), or JPEG, with libjpeg added to the server, about ten times less network load.
2. **Frame rate:** is about 10 fps (option A) enough for focusing, or is the focus mode of option B needed, with its cost (camera stopped and buffers reallocated at each switch, raw captures refused while in it)?
3. **On and off:** preview whenever a viewer is connected (recommended), or explicit `PREVIEW_START` / `PREVIEW_STOP` commands on the control port.
4. **Size:** fixed by a startup option (recommended), or changeable by a command. A command would need the camera reconfigured, so it has option B's costs.
5. **Crop for focusing (§5.4):** include a `SET_PREVIEW_CROP` command in this work, or leave it for later.
