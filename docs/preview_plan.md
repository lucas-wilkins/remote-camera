# Live preview: plan

A plan for a live, low-resolution, compressed video preview from the camera, for seeing what it is doing (focus, framing, light). Nothing here has been built. §9 records the decisions made.

## 1. What is wanted

- **A live view** at a higher frame rate than raw captures can give, at a fixed low resolution, compressed, with the same field of view as raw captures.
- **Turned on and off by commands** on the control port. Raw captures may be refused while the preview runs.
- **Exposure and gain stay settable,** as now. In preview mode the exposure is capped so the frame rate stays up, and the gain is raised to make up for it (§5.2).
- **Frames taken before a settings change has reached the sensor are thrown away** by the server, in capture mode too (§5.3).
- **Raw captures keep their minimal overhead.** The raw path (request pool, hold until acknowledged, single write from the mapped buffer) does not change.
- **The preview may go to a different machine** from the raw data.

Not wanted: cropping, or anything clever for focusing.

## 2. What the camera can do

**The frame rate is capped by the sensor mode.** The imx477's modes:

| Sensor mode | Field of view | Fastest |
|---|---|---|
| 4056×3040, full resolution (raw captures) | full | 10 fps |
| 2028×1520, 2×2 binned | full | 40 fps |
| 2028×1080, binned and cropped | 4056×2160 centre | 50 fps |
| 1332×990, binned and cropped | 2664×1980 centre | 120 fps |

**A faster preview needs a binned mode,** and the sensor can only run one mode at a time. So the preview is a separate camera configuration: the camera is stopped and reopened in the binned mode, and raw captures are refused until it is switched back.

**A frame can't be shorter than its exposure,** in any mode. At 100 ms exposure the preview can't go above 10 fps, whatever the mode. Binning raises the cap set by the sensor's readout (10 fps → 40 fps), not the cap set by the exposure.

**Binning on the imx477 doesn't make the image brighter.** libcamera's Pi support treats its binned modes as having the same sensitivity as full resolution (it does say otherwise for some other sensors, such as the imx708). So the same exposure and gain give the same brightness in both modes, and binning only lowers the noise. A short exposure for a fast preview needs more gain to look as bright, and that is what the preview does (§5.2). Step 1 confirms this on the Pi.

**A new exposure or gain takes a couple of frames to reach the sensor.** Frames taken in between still have the old settings; their headers report what was actually used. Today the client has to skip them itself; the end-to-end tests take up to 2 extra frames for this. This plan moves that into the server (§5.3).

## 3. Constraints this has to respect

From [server_design.md](server_design.md):

| Principle | What it means for the preview |
|---|---|
| 1. Captured data is never lost | Applies to raw frames. Switching to the preview is refused while any raw frame is still held, so no raw frame is ever lost by switching (§5.4). Preview frames are disposable. |
| 2. Raw data, manual exposure on each capture | Raw captures are unchanged, except that a capture after a settings change waits for the change to reach the sensor (§5.3). Preview requests carry AE off, with the exposure capped and the gain raised to match (§5.2). |
| 3. The client decides when frames are taken | The preview runs only between `PREVIEW_START` and `PREVIEW_STOP`. |
| 5, 6. Data and control separate; one data client | The preview gets its own port, and may have several viewers, like the message port. |
| 8. No network I/O on libcamera's thread | The completion callback only hands the buffer to the preview thread; encoding and sending happen there. |
| 10. No copies of large frames | The encoder reads the mapped preview buffer directly; only the small JPEG is kept. |
| 13. Few dependencies | JPEG adds libjpeg-turbo to the server (§5.5). Decoding in `client_api` uses OpenCV, which you use anyway, and only when asked for (§5.8). |
| 14. Crashing is not an option | Viewers can come and go, or stall, at any time without affecting anything else. A failed switch leaves the server running, as a lost camera does now. |

**Buffers:** each switch closes the camera and opens it again in the other mode, so each switch frees the old buffers and makes new ones. Within a mode, buffers are still made once, at open, and never per frame or per capture. The switch uses the same close and open path that the camera is already reopened with after a loss, which the Pi checks already cycle without leaks.

## 4. Options considered

| | How | Against |
|---|---|---|
| **A. A second ISP stream beside full-resolution raw** | Both streams configured at once; no switching. | About 10 fps at most, since the sensor stays at full resolution. Ruled out by the frame rate wanted. |
| **B. A preview mode that switches the sensor mode** (this plan) | `PREVIEW_START` reopens the camera binned, with only a small processed stream; `PREVIEW_STOP` reopens it for raw captures. | Buffers remade at each switch; captures refused while previewing; a switch takes about a second. |
| **C. Preview made from raw frames** | Capture raw continuously and shrink. | 18 MB per frame, no faster than A. |
| **D. A separate program** (`rpicam-vid`) | Run it alongside. | Only one program can hold the camera. |

## 5. Design

### 5.1 Two camera modes

- **Capture mode:** exactly as today: full-resolution raw stream, raw pool, `PendingFrames`, warm-up.
- **Preview mode:** a single `StreamRole::Viewfinder` stream, `YUV420`, at a fixed **640×480**. The sensor mode is chosen with the configuration's `sensorConfig`: binned 2028×1520, the fastest mode with the full field of view (decision 1). 640×480 has the sensor's 4:3 shape, so the ISP scales the whole image down without cropping it, and the preview shows exactly what a capture would. The pool is however many buffers libcamera allocates for the stream, as with the raw stream; the server doesn't choose the number. One request each, each mapped once. It never touches `PendingFrames`. The design works with any number from 1 up; on the Pi it is 4 (measured in step 2).
- **The server starts in capture mode,** as now. If the camera is lost in either mode, it is reopened in the mode it was in.
- **The simulated camera** gets a preview mode too: a moving test pattern at 640×480, with the exposure and gain in its metadata, so everything can be tested on the PC.

### 5.2 Exposure and gain

`SET_EXPOSURE` and `SET_GAIN` work in both modes and set the same two values. Capture mode uses them as they are. Preview mode uses them to work out its own:

- **Preview exposure:** the set exposure, capped at the preview's frame period, 25 ms at 40 fps.
- **Preview gain:** the set gain, multiplied by however much the exposure was cut. 100 ms at gain 2 becomes 25 ms at gain 8, so the preview is as bright as a capture would be, at 40 fps. It is noisier, and shows less motion blur than the capture would.
- **The imx477's analogue gain tops out at about 22.** If making up for the cut would need more, the preview uses the maximum and comes out darker. The header always reports the exposure and gain actually used, so the client can tell.

Every preview request carries AE off and these values. Nothing is adjusted automatically from the image: the gain follows only from the settings you give.

### 5.3 Settling after a settings change

This applies in both modes, and is a change to capture mode as it works today.

- **The server remembers the settings the camera was last given.** After `SET_EXPOSURE` or `SET_GAIN`, if either value now differs from those, the next frames are known to be wrong.
- **Settling starts as soon as possible,** without waiting for a capture: the server queues throwaway frames with the new settings until one comes back showing them applied, at most 8, then reports an error (protocol.md §6.5). Throwaway frames are never sent and never counted as captures. The settings command's reply comes straight away, as now.

**Proposal for the buffer pool.** The aim is to settle as soon as possible without changing what a refusal means: a capture is refused only when the network hasn't freed enough buffers.

- **A fourth buffer state, *settling*,** beside free, capturing and held (ready or in flight). A settling buffer is a free buffer lent to a throwaway frame. It never leaves the server, and goes back to free as soon as its frame completes, within a frame period or two.
- **Settling uses free buffers only, and needs just one.** The number of raw buffers is fixed by libcamera (2 on the Pi today), and settling never asks for more. With one free buffer, it is used again and again; if more happen to be free, throwaway frames go on them together. If none is free (every buffer held for delivery), settling waits for the first buffer to be freed, and runs on it before anything else does. Another settings change while settling starts it again.
- **The refusal rule counts captures, not settling:** a capture is refused only when every buffer is capturing or held. A settling buffer counts as available, since it will be free within a frame period or two. Settling can therefore never cause a refusal, and a refusal still means network pressure, as now.
- **A capture accepted onto a settling buffer waits in a small queue of accepted captures not yet bound to a buffer** (the stand-in). It holds at most one entry per settling buffer, so never more entries than libcamera's fixed number of buffers; it holds no image data, only the details below. Each entry is the capture's `image_id`, `frame_seq` and settings. As soon as a throwaway frame shows the settings applied, the entry is bound to the next buffer that comes back and queued to the camera. Its wait is bounded by the throwaway frames, never by the network.
- **Captures with a free buffer wait too,** until settling is done, then go to the camera in order.
- **Unchanged:** a capture is accepted, given its `frame_seq` and replied to straight away, as now; captures are taken in the order their commands arrived; each capture takes the settings in force when its `CAPTURE` arrived.

- **Setting a value to what it already is** changes nothing, and nothing is thrown away.
- **After the camera opens,** in either mode, its warm-up frames already carry the settings, so if one shows them applied, nothing more is thrown away.
- **In preview mode,** a settings change shows up a few frames later on its own; preview frames are disposable, so nothing is thrown away there. Stopping the preview reopens the camera in capture mode, and its warm-up settles the capture settings.
- **The frame header still reports the exposure and gain actually used,** so a client can still check.
- **protocol.md and the end-to-end tests change with it:** captures then come out with the settings asked for, and the tests no longer need to skip frames.

### 5.4 Commands

New control commands (protocol version stays 1; old command numbers unchanged):

- **`PREVIEW_START`**
  - Refused if any raw frame is still held (captured, not yet acknowledged), with "Preview refused: N raw frames not yet delivered". Nothing is lost, and the client can retry once they arrive (decision 3).
  - Otherwise: the camera is closed, opened in preview mode and started streaming. The reply comes once it is running, or is an error saying why it failed. A failure leaves the server in "no camera" and retrying, as a lost camera does now, in capture mode.
  - Already previewing: OK, nothing changes.
- **`PREVIEW_STOP`:** the camera is closed and reopened in capture mode, with the usual warm-up. The reply comes once it is open, or is an error saying why it failed (the server is then in "no camera" and retrying, in capture mode). Already in capture mode: OK, nothing changes.
- **`CAPTURE` while previewing:** refused, "Capture refused: preview running".
- **Messages:** "Preview started" and "Preview stopped" are pushed on the message port, as camera news is now, with the events `PREVIEW_STARTED` and `PREVIEW_STOPPED` so every listener knows which mode the camera is in without parsing text. A new message client is sent `PREVIEW_STARTED` after the camera state if the server is previewing.
- **`STATUS`** gets three keys at the end: `mode: capture` or `mode: preview`, `preview_clients: 2`, `preview_fps: 38.2` (protocol.md §4.5).

### 5.5 Encoding

- **JPEG, with libjpeg-turbo** (`libturbojpeg0-dev` on Raspberry Pi OS). It's in software, and encodes YUV420 directly, with no colour conversion first.
- **Copied out of the camera's buffer first** (measured in step 2 on the Pi 4): the camera's buffers are slow to read, so encoding straight from one takes about 11 ms a frame. Copying the frame (460 KB) into ordinary memory takes about 2.8 ms and encoding the copy about 4.5 ms, so about 7.3 ms in all: under 30 % of one core at 40 fps. The copy also lets the buffer go back to the camera sooner.
- **The Pi 4's hardware encoder** could do MJPEG or H.264 instead, through V4L2. That's more code, a second set of buffers, and the Pi 5 has none, so it isn't worth it at this size.
- **About 8–15 KB per frame** at quality 80 (measured in step 2), so under 0.6 MB/s at 40 fps.

### 5.6 Preview server

- **A new `PreviewServer` on port 10004** (role 3), derived from `TCPServer` like `MessageServer`. Up to 4 viewers at once, with the same handshake, keepalive and newest-connection-closes-oldest rule.
- **Newest frame wins, end to end:**
  - When a preview request completes, the callback hands it to the preview thread.
  - The preview thread copies the newest completed buffer into ordinary memory, queues its request again straight away, then encodes the copy. Any older completed buffer is queued again without being copied or encoded.
  - The JPEG goes into a single "newest frame" slot. One thread writes to every viewer without blocking, as the message server does, sending each whatever is newest whenever its socket can take it. A slow viewer skips frames; a stalled one is dropped after `SEND_TIMEOUT`, like a stalled message client.
- **Viewers can stay connected across switches.** In capture mode they just receive nothing.
- **Separate from the raw path:** its own threads and buffers. The data port never waits for it.

### 5.7 Protocol additions (protocol.md)

- `Role` 3, `PREVIEW`, default port 10004. After the handshake the server sends frames; the client sends nothing (anything sent is a protocol error, as on the message port).
- New command types `PREVIEW_START` and `PREVIEW_STOP`, with no payload.
- Each frame is a `PreviewHeader` followed by its bytes:

| Field | Type | |
|---|---|---|
| `magic` | `uint32` | `"RPVW"` |
| `preview_seq` | `uint64` | counts preview frames since the server started; gaps show skipped frames |
| `timestamp` | `uint64` | ns since the Unix epoch, as in `ImageDataHeader` |
| `exposure` | `int64` | µs actually used, as in `ImageDataHeader` |
| `analogue_gain` | `float` | actually used |
| `width`, `height` | `uint32` | |
| `pixel_format` | `uint32` | DRM fourcc `JPEG` |
| `length` | `uint32` | bytes that follow |

Preview frames have no `image_id`: they aren't captures, and the server has no opinion on image IDs.

### 5.8 Client side

- **`client_api/preview.py`:** `PreviewClient(config)` with `on_preview(listener)` and `wait_for_preview()`. It reconnects like the other clients and never acknowledges. Its queue holds only the newest frame. `PreviewFrame` holds the header fields and the JPEG bytes, and `to_bgr()` / `to_rgb()` decode them to numpy arrays with OpenCV (`cv2.imdecode`; decision 4). OpenCV is imported only when one of those is called, so programs that never decode don't need it; without it they raise an error saying OpenCV is needed. OpenCV's Python package needs only numpy, not Pillow.
- **`ControlClient`:** `preview_start()` and `preview_stop()`; `RemoteCamera` passes them on.
- **`client_api/qt.py`:** `PreviewSignals`, relaying newest-frame-wins, never making the API wait for the GUI (unlike `DataSignals`).
- **`gui/preview_window.py`:** the live view, decoded with Qt's own JPEG support, showing the frame rate and the exposure and gain in use. It runs on its own (`python -m gui.preview_window --host …`) on any machine. The control window gets Start preview and Stop preview buttons.

## 6. Effect on what exists today

- **Raw path:** unchanged in capture mode, apart from settling: a capture sent soon after a settings change waits for the throwaway frames (a few frame periods, more with long exposures). Refusals still mean only that the network hasn't freed enough buffers. The other new things it sees are "Capture refused: preview running" and the switch refusing while raw frames are held.
- **Switching** (measured in step 2, to the first good frame): capture to preview about 0.35 s; preview to capture about 0.9 s, most of it the sensor's first full-resolution frames. The capture warm-up comes on top of the second.
- **Camera memory (CMA):** less in preview mode than in capture mode: about 18 MB against about 69 MB, of 145 MB free (measured in step 2). The capture-mode raw buffers are freed while previewing.
- **CPU:** copying and JPEG encoding, under 30 % of one core at 40 fps.
- **Network:** under 0.6 MB/s per viewer at 40 fps.

## 7. Testing

- **Unit tests (PC):** `PreviewServer`'s newest-frame slot (a slow viewer skips, a stalled viewer is dropped, others carry on); the handshake for role 3; the new commands' encoding.
- **Simulated camera (PC):**
  - start and stop switch modes and push their messages;
  - captures are refused while previewing;
  - `PREVIEW_START` is refused while raw frames are held, and works once they are delivered;
  - settings changes show in preview metadata, with the exposure capped and the gain raised to match;
  - in capture mode, a capture straight after a settings change has the new settings, and one after setting the same value again takes no extra time;
  - a capture sent while settling occupies the only free buffer is accepted, not refused, and arrives with the new settings;
  - with every buffer held, a settings change waits; the first freed buffer settles before the next capture uses it;
  - captures are still refused when every buffer is capturing or held, and only then;
  - repeated switching leaks nothing;
  - captures after stopping arrive whole and in order.
- **End-to-end (PC and Pi):** `PreviewClient` and the commands against the server; the loss test with preview switches mixed in.
- **Pi checks, new group `preview`:**
  1. switching both ways 10 times works, and every buffer comes back (like the camera group's open/close check);
  2. the preview runs near 40 fps at both a short exposure and 100 ms, with the gain raised at 100 ms;
  3. the brightness matches between preview and capture at the same settings (confirms §2 and §5.2);
  4. every capture taken straight after a settings change has the new exposure and gain;
  5. a viewer that stops reading is dropped, and the others carry on.

## 8. Steps

Each step builds and passes all existing tests before the next starts. Handoff notes go in execution.md, as before; the code names no steps.

1. **Settling (§5.3),** on its own, since it changes capture mode and doesn't depend on the preview: the settling state and the queue of waiting captures in `PendingFrames`, with unit tests; `Main`, the simulated camera's settings delay, protocol.md, the end-to-end tests (dropping their extra frames) and a Pi check.
2. **Prove the preview on the Pi:** a small program, like `camera_cycle_check`, that switches between the two configurations, runs preview requests in the binned mode and encodes them with libjpeg-turbo. It reports the frame rate at several exposures, the brightness in each mode with the gain making up for the capped exposure, the switch time and the camera memory used. If the pipeline refuses or misbehaves, the plan is revised here.
3. **Protocol:** §5.4 and §5.7 into protocol.md, with test vectors.
4. **Camera backend:** the preview mode in `CameraBackend`, `libcamera_backend.cpp` and the simulated camera; libjpeg-turbo in CMake.
5. **`PreviewServer`,** with unit tests.
6. **Wiring in `Main`:** the commands, the refusals, the messages, the `STATUS` line. Plus `server_sim` tests and the Pi-check group.
7. **`client_api`:** `PreviewClient`, `PreviewFrame`, the control methods and `PreviewSignals`, tested against the fake server.
8. **GUI:** the preview window and the control window's buttons, plus end-to-end tests.

## 9. Decisions made

1. **Preview sensor mode:** binned 2028×1520, with the same field of view as raw captures, at up to 40 fps.
2. **Exposure and gain:** the same settings as captures. In preview mode the exposure is capped at the frame period and the gain raised to make up for it.
3. **`PREVIEW_START` while raw frames are held:** refused until they are delivered.
4. **Decoding JPEG in `client_api`:** with OpenCV, imported only when decoding is asked for.
5. **Settling after a settings change:** the server throws away frames when exposure or gain has changed, in capture mode too, until one shows the new settings applied (at most 8, then an error). The number isn't fixed: on the Pi it depends on frames waiting in libcamera's pipeline, so a fixed 2 wasn't enough. This replaces the earlier rule that skipping them was the client's choice.
6. **When to settle:** as soon as possible after the settings change, using free buffers only, with captures that arrive meanwhile accepted and waiting at most for the throwaway frames (§5.3, proposal).
