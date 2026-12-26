# Wire Protocol, Version 1

This is the byte-exact specification of the protocol between the remote-camera server and its clients. The server and the `client_api` package are both built from this document. Where it differs from [improvements.md](improvements.md) §3.4, this document wins; the differences are listed in §11.

## 1. General rules

- **Four TCP ports, each one-directional for its main traffic:**

  | Port | Default | Role value | Main direction | What the client sends after `Hello` |
  |---|---|---|---|---|
  | control | 10001 | 0 | client → server | control frames |
  | message | 10002 | 1 | server → client | nothing |
  | data | 10003 | 2 | server → client | `DataAck` only |
| preview | 10004 | 3 | server → client | nothing |

- **Byte order:** every integer and float is **little-endian**. Floats are IEEE 754 binary32.
- **Packing:** every struct is packed, with no padding. C++ uses `#pragma pack(push, 1)`; Python uses `struct` format strings that start with `<`, which also means no padding.
- **Text** is UTF-8, with no terminating NUL and no trailing newline.
- **Clients per port.** The control and data ports have one client each: a new client that completes a valid handshake replaces the existing one (§3.3). The message port accepts up to `MAX_MESSAGE_CLIENTS` clients at once, and every message is sent to all of them (§5.3). The preview port accepts up to `MAX_PREVIEW_CLIENTS`, and each gets the newest preview frame (§7).
- **`request_id` 0 means "none"**, so clients never use it for a command.
- **`image_id` belongs to the clients.** The control client chooses it in `CAPTURE`, and the server copies it unchanged into the messages and the data header for that frame. The server never checks, compares or refuses it: any value, 0 and repeats included. It exists only so the control and data clients, which may be separate programs, can do their own bookkeeping.
- **`frame_seq` belongs to the server.** It is the server's own number for each accepted capture, and is what identifies a frame on the wire: the data client uses it to recognise a resent frame, and the control client to match events to its captures (§5.1, §6). It starts at a random 64-bit value when the server starts and goes up by 1 for each accepted `CAPTURE`, wrapping at 2^64, so it doesn't repeat across server restarts in practice.

## 2. Constants

### Magic numbers

| Name | Bytes on the wire | As `uint32` (little-endian) | Used in |
|---|---|---|---|
| `HELLO_MAGIC` | `52 43 41 4D` (`"RCAM"`) | `0x4D414352` | `Hello` |
| `IMAGE_MAGIC` | `52 49 4D 47` (`"RIMG"`) | `0x474D4952` | `ImageDataHeader` |
| `ACK_MAGIC` | `52 41 43 4B` (`"RACK"`) | `0x4B434152` | `DataAck` |
| `GOODBYE_MAGIC` | `52 42 59 45` (`"RBYE"`) | `0x45594252` | `Goodbye` |
| `PREVIEW_MAGIC` | `52 50 56 57` (`"RPVW"`) | `0x57565052` | `PreviewHeader` |

### Version

`PROTOCOL_VERSION = 1`

### Enums

| `Role` | Value |
|---|---|
| `CONTROL` | 0 |
| `MESSAGE` | 1 |
| `DATA` | 2 |
| `PREVIEW` | 3 |

| `ControlType` | Value | Payload |
|---|---|---|
| `STATUS` | 0 | none (0 bytes) |
| `CAPTURE` | 1 | `uint64 image_id` (8 bytes) |
| `SET_EXPOSURE` | 2 | `int64 exposure_us` (8 bytes) |
| `SET_GAIN` | 3 | `float32 gain` (4 bytes) |
| `PREVIEW_START` | 4 | none (0 bytes) |
| `PREVIEW_STOP` | 5 | none (0 bytes) |

| `MessageStatus` | Value | Meaning |
|---|---|---|
| `OK` | 0 | a command succeeded |
| `ERROR` | 1 | a command failed, or an error happened on the server or camera |
| `INFO` | 2 | progress or state change; nothing went wrong |

| `MessageEvent` | Value | `image_id`, `frame_seq` set | Status | Meaning |
|---|---|---|---|---|
| `NONE` | 0 | only in an `OK` reply to `CAPTURE` | any | plain text: a command reply, or a message with no machine-readable meaning |
| `FRAME_CAPTURED` | 1 | yes | `INFO` | the camera has produced the frame; it is waiting to be sent |
| `FRAME_DELIVERED` | 2 | yes | `INFO` | the data client has acknowledged the frame; its buffer is free |
| `FRAME_FAILED` | 3 | yes | `ERROR` | the camera cancelled or failed the frame; it will be sent to the data client with a non-OK status and no body |
| `CAMERA_AVAILABLE` | 4 | no | `INFO` | the camera has been opened and captures are accepted |
| `CAMERA_UNAVAILABLE` | 5 | no | `ERROR` | the camera could not be opened, or was lost; captures are refused. The text gives the reason |
| `PREVIEW_STARTED` | 6 | no | `INFO` | the camera is in preview mode: preview frames are being sent, and captures are refused (§7) |
| `PREVIEW_STOPPED` | 7 | no | `INFO` | the camera is back in capture mode (§7) |

| `FrameStatus` | Value | Body |
|---|---|---|
| `OK` | 0 | `bytesused` bytes of image data |
| `CANCELLED` | 1 | none; `bytesused` is 0 |
| `CAMERA_ERROR` | 2 | none; `bytesused` is 0 |

| `GoodbyeReason` | Value | Meaning |
|---|---|---|
| `REPLACED` | 1 | a newer client on the same port, with a different `client_id`, has completed its handshake |

### Limits

| Name | Value | Applies to |
|---|---|---|
| `MAX_CONTROL_PAYLOAD` | 4096 bytes | `ControlHeader.length`; larger is a protocol error |
| `MAX_MESSAGE_TEXT` | 4096 bytes | `MessageHeader.length`; the server truncates longer text. A client treats a larger value as a protocol error |
| `MAX_MESSAGE_CLIENTS` | 8 | message-port connections open at once |
| `MAX_QUEUED_MESSAGES` | 1000 messages | messages waiting to be written to one message client; beyond this that client's connection is ended, so a slow subscriber can't hold the others back |
| `HANDSHAKE_TIMEOUT` | 5 s | time the server waits for a complete `Hello` |
| `MAX_FRAME_BYTES` | 256 MiB | `ImageDataHeader.bytesused`; a client treats a larger value as a protocol error |
| `MAX_PREVIEW_CLIENTS` | 4 | preview-port connections open at once |
| `MAX_PREVIEW_BYTES` | 4 MiB | `PreviewHeader.length`; a client treats a larger value as a protocol error |

## 3. Handshake (all ports)

### 3.1 `Hello`: 15 bytes

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 4 | `uint32` | `magic` | `HELLO_MAGIC` |
| 4 | 2 | `uint16` | `version` | `PROTOCOL_VERSION` |
| 6 | 1 | `uint8` | `role` | `Role` of the port |
| 7 | 8 | `uint64` | `client_id` | see below |

Python: `"<IHBQ"`. C++: `static_assert(sizeof(Hello) == 15)`.

```cpp
#pragma pack(push, 1)
struct Hello {
    uint32_t magic;
    uint16_t version;
    uint8_t  role;
    uint64_t client_id;
};
#pragma pack(pop)
```

`client_id` is a random non-zero 64-bit number chosen once per client program instance. A control program uses the same `client_id` on its control and message sockets. A data client, or a program that only listens on the message port, chooses its own. The server only uses it for logging and to fill `MessageHeader.client_id`. It never affects which frames are sent where.

### 3.2 Sequence

1. The client connects and sends `Hello`.
2. The server reads exactly 15 bytes, waiting at most `HANDSHAKE_TIMEOUT`.
   - Timeout, or the connection closes: the server closes it. Nothing is sent.
   - `magic` wrong: the server closes it. Nothing is sent.
   - `version` not 1, or `role` not this port's role: the server sends its own `Hello` (below) so the client can see why, then closes.
3. On success the server sends its own `Hello`: `HELLO_MAGIC`, `PROTOCOL_VERSION`, this port's `role`, and the client's `client_id` echoed back.
4. The client reads exactly 15 bytes and checks `magic`, `version == 1` and `role`. Any mismatch is a protocol error: the client closes the socket and reports it (`ProtocolError`), and does not retry until reconnect backoff allows.

After this, the port's own traffic starts (§4–§6).

### 3.3 Accepting a new client

A new connection always goes through the handshake on its own first. A connection that fails its handshake (a port scanner, a stray `telnet`) never disturbs the clients already there. **Once its `Hello` is valid:**

- **Control and data ports: newest client wins.** The new client replaces the existing one, whose socket the server then closes. A replaced client with a different `client_id` is first sent a `Goodbye` (§3.5), so that it stops instead of reconnecting and taking the port back.
- **Message and preview ports: the new client is added.** Two exceptions, both to cope with a client reconnecting before the server has noticed its old connection is dead:
  1. If an existing connection on that port has the same `client_id`, it is closed and replaced.
  2. If `MAX_MESSAGE_CLIENTS` (message port) or `MAX_PREVIEW_CLIENTS` (preview port) connections are already open, the oldest is closed to make room.

Replacing the data client counts as the old data connection ending (§6.3): any frame in flight goes back to waiting and is sent again to the new client.

### 3.4 What ends a connection

Either side ends a connection on any of these, and the server goes back to waiting for a new client on that port:
- a failed write or read, or the peer closing;
- TCP keepalive giving up;
- a protocol error: wrong magic, a length over its limit, or unexpected bytes;
- the server's 5 s send timeout (the client stopped reading);
- a new client replacing it (§3.3);
- on the message port, more than `MAX_QUEUED_MESSAGES` messages waiting for it.

A protocol error is never answered on the socket where it happened. The server logs it locally and, if it can, sends an `ERROR` message on the message socket.

### 3.5 `Goodbye`: 13 bytes, server to client (control and data ports)

When a control or data client is replaced (§3.3) by one with a **different** `client_id`, the server writes a `Goodbye` to the old socket, without waiting, and then closes it.

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 4 | `uint32` | `magic` | `GOODBYE_MAGIC` |
| 4 | 1 | `uint8` | `reason` | `GoodbyeReason` |
| 5 | 8 | `uint64` | `by_client_id` | the `client_id` of the client that replaced this one |

Python: `"<IBQ"`. C++: `static_assert(sizeof(Goodbye) == 13)`.

- **Control port:** the control socket otherwise carries nothing from the server to the client, so any other bytes there are a protocol error.
- **Data port:** it comes between frames, never inside one, because the server writes each frame whole before it looks for new clients. A data client tells it from an `ImageDataHeader` by the first 4 bytes, the magic number. A frame the old client had received but not yet acknowledged is sent to the new client too (§6.3), so both may have a copy; nothing is lost.
- **No `Goodbye` for the same `client_id`.** That is the same client reconnecting, for example after a network blip; its old connection is most likely dead.
- **It is best effort.** If the old connection is half-open the `Goodbye` never arrives, and the old client behaves as after any other disconnect.
- **A client that receives `Goodbye(REPLACED)` stops for good** instead of reconnecting: without this, two programs would replace each other for as long as both ran, since each reconnects automatically. A control client closes its control socket and its own message socket, and fails any command still waiting for its reply. A data client keeps the frames it already has, and stops.

## 4. Control port

### 4.1 `ControlHeader`: 9 bytes, followed by `length` bytes of payload

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 1 | `uint8` | `type` | `ControlType` |
| 1 | 4 | `uint32` | `request_id` | chosen by the client, non-zero |
| 5 | 4 | `uint32` | `length` | payload bytes that follow, at most `MAX_CONTROL_PAYLOAD` |

Python: `"<BII"`. C++: `static_assert(sizeof(ControlHeader) == 9)`.

```cpp
#pragma pack(push, 1)
struct ControlHeader {
    uint8_t  type;
    uint32_t request_id;
    uint32_t length;
};
#pragma pack(pop)
```

The client should give each command a different `request_id`, for example a counter starting at 1. The server doesn't check this; it only echoes the value.

### 4.2 Payloads

| Type | Python | Field | Rules |
|---|---|---|---|
| `STATUS` | — | — | `length` must be 0 |
| `CAPTURE` | `"<Q"` | `image_id` | any value; the server never checks it (§1) |
| `SET_EXPOSURE` | `"<q"` | `exposure_us`, microseconds | 1 to 2,147,483,647 |
| `SET_GAIN` | `"<f"` | analogue gain | finite and > 0 |
| `PREVIEW_START` | — | — | `length` must be 0 |
| `PREVIEW_STOP` | — | — | `length` must be 0 |

### 4.3 How the server reads it

- The server keeps an accumulating read buffer. One `read` may hold several frames, or part of one. Each complete frame is handled in order, and a partial frame waits for more bytes.
- `length > MAX_CONTROL_PAYLOAD` is a protocol error: the connection ends.
- A known `type` with the wrong `length` for its payload: the payload is skipped and the reply is `ERROR`.
- An unknown `type`: the payload is skipped and the reply is `ERROR` (`"unknown command type N"`). The connection stays open.
- A payload that breaks the rules in §4.2: `ERROR` reply; nothing changes.

### 4.4 Replies

**Every complete control frame gets exactly one reply**, sent on the **message port**, to every message client like any other message (§5.3), as a `MessageHeader` (§5) with:
- `client_id` = the `client_id` from the control socket's `Hello`;
- `request_id` = the command's `request_id`;
- `image_id` = the payload's `image_id` for `CAPTURE`, otherwise 0;
- `frame_seq` = the frame's newly assigned `frame_seq` for an `OK` reply to `CAPTURE`, otherwise 0;
- `status` = `OK` or `ERROR`;
- `event` = `NONE`.

Every message client receives the reply; `client_id` and `request_id` tell the control client which replies are its own, and other subscribers can ignore them or not. If no message client is connected, the reply is discarded. A control client therefore only sends commands while its own message socket is connected, and treats a command whose reply hasn't arrived when that socket drops as unanswered.

| Command | `OK` reply | `ERROR` reply when |
|---|---|---|
| `STATUS` | the status text (§4.5) | never, unless the server has an internal error |
| `CAPTURE` | the frame is accepted: queued on the camera, or, while the server is settling after a settings change (§6.5), waiting to be queued straight after its throwaway frames. If no data client is connected the text says the frame will be held | no camera; preview running (§7); all buffers in use (every buffer holds a frame not yet delivered, or is promised to an earlier capture); draining for shutdown; the camera refused the request |
| `SET_EXPOSURE` | the new value, applied to later captures, and to the preview (§7.3); if it changed, settling starts (§6.5) | out of range |
| `SET_GAIN` | the new value, applied to later captures, and to the preview (§7.3); if it changed, settling starts (§6.5) | not finite, or ≤ 0 |
| `PREVIEW_START` | the preview is running, sent once its camera has started; or it was already running | raw frames not yet delivered; no camera; draining for shutdown; the camera couldn't be started in preview mode (§7.2) |
| `PREVIEW_STOP` | the camera is open in capture mode again, sent once it is; or the preview wasn't running | the camera couldn't be opened in capture mode (§7.2) |

**Ordering guarantee:** the `OK` reply to a `CAPTURE` is always sent before any `FRAME_*` event about that frame. The reply gives the control client the `frame_seq` that later events carry.

### 4.5 `STATUS` text

One `key: value` per line, joined by `\n`, in this order. Clients may parse it; humans can read it.

```
camera: available
exposure_us: 10000
gain: 2.0
buffers_total: 4
buffers_free: 2
capturing: 1
ready: 0
in_flight: 1
data_client: connected
settling: 0
waiting: 0
mode: capture
preview_clients: 0
preview_fps: 0.0
```

- `camera` is `available` or `unavailable`.
- `data_client` is `connected` or `disconnected`.
- `settling` is the number of buffers lent to throwaway frames (§6.5); `waiting` is the number of accepted captures not yet given a buffer.
- `capturing + ready + in_flight + buffers_free + settling = buffers_total`.
- `mode` is `capture` or `preview`. `preview_clients` is the number of preview connections, in either mode. `preview_fps` is the rate of preview frames from the camera over the last second or so, 0.0 in capture mode. While previewing, the buffer lines describe the raw buffers, which are freed: `buffers_total` is 0.
- The server may add new keys at the end in later versions. Clients ignore keys they don't know.

## 5. Message port

### 5.1 `MessageHeader`: 34 bytes, followed by `length` bytes of UTF-8 text

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 8 | `uint64` | `client_id` | control client this replies to; 0 if unprompted |
| 8 | 4 | `uint32` | `request_id` | the command's `request_id`; 0 if unprompted |
| 12 | 8 | `uint64` | `image_id` | the client's ID for the frame this is about, if any (below); otherwise 0 |
| 20 | 8 | `uint64` | `frame_seq` | the server's number for the frame this is about, if any (below); otherwise 0 |
| 28 | 1 | `uint8` | `status` | `MessageStatus` |
| 29 | 1 | `uint8` | `event` | `MessageEvent` |
| 30 | 4 | `uint32` | `length` | text bytes that follow, at most `MAX_MESSAGE_TEXT` |

Python: `"<QIQQBBI"`. C++: `static_assert(sizeof(MessageHeader) == 34)`.

```cpp
#pragma pack(push, 1)
struct MessageHeader {
    uint64_t client_id;
    uint32_t request_id;
    uint64_t image_id;
    uint64_t frame_seq;
    uint8_t  status;
    uint8_t  event;
    uint32_t length;
};
#pragma pack(pop)
```

**When `image_id` and `frame_seq` are meaningful.** A message is about a frame only if its `event` is `FRAME_CAPTURED`, `FRAME_DELIVERED` or `FRAME_FAILED`, or it is the `OK` reply to a `CAPTURE` (the client knows which command each `request_id` was). In those messages both fields are set, and either may be 0. In every other message the server sets both to 0 and clients ignore them. Since `image_id` may repeat, a control client that needs to tell captures apart matches events by `frame_seq`.

### 5.2 Kinds of message

| Kind | `request_id` | `event` | Example |
|---|---|---|---|
| Command reply | non-zero | `NONE` | `OK` "Exposure set to 10000 us" |
| Frame progress | 0 | `FRAME_CAPTURED` / `FRAME_DELIVERED` / `FRAME_FAILED` | `INFO` delivered, with `image_id` and `frame_seq` |
| Camera state | 0 | `CAMERA_AVAILABLE` / `CAMERA_UNAVAILABLE` | `ERROR` "Camera not found, retrying" |
| Camera mode | 0 | `PREVIEW_STARTED` / `PREVIEW_STOPPED` | `INFO` "Preview started" |
| Other unprompted | 0 | `NONE` | `ERROR` "requestCompleted: unexpected request", `INFO` "Draining 3 frames before exit" |

Messages are **pushed** as soon as the server has them. Camera errors are never held back until a `STATUS`.

Frame and camera events are information for whoever is subscribed to the message port; nothing in the protocol depends on a client acting on them. They exist so that any subscriber can follow frames and the camera without parsing text.

**Per frame**, a message client sees, in order: the `OK` reply to `CAPTURE`; then `FRAME_CAPTURED` followed by `FRAME_DELIVERED`, or `FRAME_FAILED` (which may also be followed by `FRAME_DELIVERED` once the data client has acknowledged the failed frame's header). A `CAPTURE` with an `ERROR` reply gets no events and no `frame_seq`.

A `CAMERA_UNAVAILABLE` that repeats unchanged on every retry is sent once, not on every retry. A new reason, or `CAMERA_AVAILABLE`, is sent when it happens.

### 5.3 Delivery to message clients

**Every message goes to every message client** connected when it is produced, in the same order for all of them. Each client has its own queue of up to `MAX_QUEUED_MESSAGES`, so one slow or stalled subscriber is disconnected rather than holding up the others.

**No backlog.** Messages are not kept. A message produced while no message client is connected is discarded, and messages still queued for a connection when it ends are discarded with it. Messages are reports, not data: a frame's own outcome always reaches the data client in its header, whatever happens to the messages about it.

So that a newly connected client still knows the camera's state, the server's first message to each new message client, straight after its handshake, is the current camera state: an unprompted `CAMERA_AVAILABLE` (`INFO`) or `CAMERA_UNAVAILABLE` (`ERROR`, with the reason), followed by `PREVIEW_STARTED` if the server is in preview mode. Anything else, such as what happened to earlier captures while it was away, the client finds out with `STATUS` or not at all.

### 5.4 Client side

The client sends nothing after `Hello`. Any byte it sends is a protocol error and ends the connection.

## 6. Data port

### 6.1 `ImageDataHeader`: 79 bytes, followed by `bytesused` bytes of image data

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 4 | `uint32` | `magic` | `IMAGE_MAGIC` |
| 4 | 8 | `uint64` | `image_id` | copied unchanged from the `CAPTURE` |
| 12 | 8 | `uint64` | `frame_seq` | the server's number for this frame (§1) |
| 20 | 1 | `uint8` | `status` | `FrameStatus` |
| 21 | 2 | `uint16` | `attempt` | 0 the first time this frame is sent, +1 for each resend |
| 23 | 8 | `uint64` | `timestamp` | wall-clock time of the frame, ns since the Unix epoch (libcamera `FrameWallClock`); 0 if unknown |
| 31 | 4 | `uint32` | `bytesused` | body bytes that follow; 0 if `status` is not `OK` |
| 35 | 8 | `int64` | `frame_duration` | µs (libcamera `FrameDuration`); 0 if unknown |
| 43 | 8 | `int64` | `exposure` | µs actually used (libcamera `ExposureTime` metadata); 0 if unknown |
| 51 | 4 | `float32` | `analogue_gain` | gain actually used (libcamera `AnalogueGain` metadata); 0 if unknown |
| 55 | 4 | `uint32` | `width` | pixels |
| 59 | 4 | `uint32` | `height` | rows |
| 63 | 4 | `uint32` | `stride` | bytes per row in the body, including padding |
| 67 | 4 | `uint32` | `pixel_format` | DRM fourcc, from libcamera `PixelFormat::fourcc()` |
| 71 | 8 | `uint64` | `format_modifier` | DRM modifier, from libcamera `PixelFormat::modifier()` |

Python: `"<IQQBHQIqqfIIIIQ"`. C++: `static_assert(sizeof(ImageDataHeader) == 79)`.

**`exposure` and `analogue_gain` are what the frame was actually taken with, as libcamera reports them.** In libcamera a new exposure or gain takes effect several frames after it is requested: the imx477 itself takes 2 (`exposureDelay` and `gainDelay` in libcamera's `camera_sensor_properties.cpp`), and on the Pi frames already waiting in libcamera's pipeline add more, so the number varies. The server takes throwaway frames to cover this (§6.5), so a capture comes out with the settings in force when its `CAPTURE` arrived. The header still reports the actual values, so a client can check; the sensor rounds the exposure to whole lines and the gain to its own steps.

```cpp
#pragma pack(push, 1)
struct ImageDataHeader {
    uint32_t magic;
    uint64_t image_id;
    uint64_t frame_seq;
    uint8_t  status;
    uint16_t attempt;
    uint64_t timestamp;
    uint32_t bytesused;
    int64_t  frame_duration;
    int64_t  exposure;
    float    analogue_gain;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pixel_format;
    uint64_t format_modifier;
};
#pragma pack(pop)
```

`width`, `height`, `stride`, `pixel_format` and `format_modifier` come from the stream configuration and are filled in even when `status` is not `OK`.

**Body layout.** For `OK`, the body is the frame's plane data as the camera wrote it: `height` rows of `stride` bytes each. `bytesused` is normally `stride × height`. A client finds row `r` at byte `r × stride`, and takes the meaningful bytes of each row from the pixel format, not from `stride`.

For the current sensor mode the expected values are `pixel_format` `"RG12"` (`0x32314752`, 12-bit Bayer RGGB) and `format_modifier` `0x0B00000000000001` (MIPI CSI-2 packed: two pixels in three bytes). The modifier is `fourcc_mod_code(MIPI, 1)`, and libcamera's MIPI vendor code is `0x0b` (`0x0a` is Amlogic's). A client must check both and report a format it can't unpack instead of guessing.

### 6.2 `DataAck`: 4 bytes

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 4 | `uint32` | `magic` | `ACK_MAGIC` |

Python: `"<I"`. C++: `static_assert(sizeof(DataAck) == 4)`.

It has no ID: it always means "the frame you have just finished sending me". It is the only thing the data client sends after `Hello`. The server reads it into a 4-byte accumulating buffer, since it may arrive split across reads.

### 6.3 Server state table

One data connection at a time, after a successful handshake.

| State | What causes the change | Server does | Next state |
|---|---|---|---|
| `IDLE` (nothing in flight) | the oldest held frame is ready | sends its header, with `attempt` set | `SENDING` |
| `SENDING` | the whole body has been written (or `bytesused` is 0) | — | `AWAIT_ACK` |
| `AWAIT_ACK` | a complete, valid `DataAck` | releases the frame, sends `FRAME_DELIVERED`, returns the buffer to the camera | `IDLE` |
| `AWAIT_ACK` | 4 bytes that aren't `ACK_MAGIC` | protocol error | connection ends |
| `IDLE` | any bytes arrive from the client | protocol error | connection ends |
| any | the connection ends for any reason (§3.4) | a frame in `SENDING` or `AWAIT_ACK` goes back to waiting, unchanged, at the front of the queue | — |

- The server doesn't read the data socket while it is writing a frame; bytes that arrive meanwhile are read once the write has finished.
- Frames are sent in capture order, one at a time. A frame is resent after a new data client connects, from its header, with `attempt` one higher and the same `frame_seq` and `image_id`.
- There is no acknowledgement timeout. A connected client that is slow to acknowledge holds the frame, and that is how a client pushes back. TCP keepalive and the 5 s send timeout catch dead links.
- A failed frame (`status` not `OK`) is sent as a header with no body and acknowledged like any other frame.

### 6.4 Data client rules

1. Read the first 4 bytes. `GOODBYE_MAGIC`: read the rest of the `Goodbye` (§3.5) and stop. Otherwise read the rest of the 79-byte header and check `magic`. If it's wrong, the stream is out of sync: close and reconnect.
2. If `bytesused > MAX_FRAME_BYTES`, it's a protocol error: close and reconnect.
3. Read exactly `bytesused` bytes of body. If the connection fails before then, discard the partial frame; it will be sent again from its start.
4. Once the whole frame is in memory the client owns, send **exactly one** `DataAck`. Do this for every frame received, including duplicates and failed frames, and send no other acknowledgements.
5. If `frame_seq` has already been received, this is a resend whose earlier acknowledgement was lost: acknowledge it and discard the copy.
6. Keep frames you didn't ask for, such as ones captured before the client restarted. Don't use `image_id` to detect duplicates: it may legitimately repeat.
7. Turn on `TCP_NODELAY`, so acknowledgements go out at once.

### 6.5 Settling after a settings change

A new exposure or gain takes several frames to reach the sensor, and how many varies (§6.1). So that captures come out with the settings asked for, the server takes throwaway frames first, until one shows the new settings applied. Nothing about them goes on the wire: they are never sent, never reported, and have no `frame_seq`. A client only sees their effect on timing and in `STATUS`.

- **When:** as soon as `SET_EXPOSURE` or `SET_GAIN` changes a value, the server takes throwaway frames with the new settings. Setting a value to what it already is takes none. Another change while they run starts settling again. After the camera opens, its warm-up frames count: if one shows the settings applied, no throwaway frames are needed.
- **Until when:** until a throwaway frame comes back taken with the new settings. libcamera's Raspberry Pi pipeline says, on each frame, which request's settings it was taken with (`controls::rpi::ControlListSequence`), so the server waits for a frame taken with the settings of the first throwaway request, or a later one. The frame's exposure and gain values are not compared: the sensor rounds them, so a small change could look applied when it isn't. If a camera doesn't report this, the server pushes an `ERROR` message saying the settings can't be confirmed, and captures go ahead. After at most 8 throwaway frames for one change, it stops, pushes an `ERROR` message saying which settings weren't reached and what the last frame had, and lets captures go ahead.
- **Buffers:** throwaway frames use buffers lent from the free ones, and need only one (reused if it's the only one free). A buffer holding a frame not yet delivered is never used. If none is free, settling waits for the first buffer to be delivered and uses it before anything else does. `STATUS` shows lent buffers as `settling`.
- **Captures meanwhile:** a `CAPTURE` that arrives while settling is accepted, given its `frame_seq` and replied to as usual, and waits (`STATUS` `waiting`) until settling is done. Its wait is bounded by the throwaway frames, at most 8, never by the network. A buffer lent to a throwaway frame counts as available, since it comes back within a frame or two, so settling never causes a refusal: a capture is refused only when every buffer holds a frame not yet delivered, or is promised to an earlier capture.
- **Order and settings:** captures are taken in the order their commands arrived, each with the settings in force when its `CAPTURE` arrived. If the settings changed after a capture was accepted but before it went to the camera, the server settles at the capture's settings first.
- **Cost:** a capture sent soon after a change waits for the throwaway frames: a few frame periods, longer with long exposures. The server's log says how many each change took (`Settled at exposure … after N throwaway frame(s)`).

## 7. Preview port

A low-resolution live view, for pointing and focusing the camera. Preview frames are disposable: a frame that can't be sent straight away is replaced by a newer one, never queued. This is unlike the data port, where nothing is dropped.

### 7.1 Modes

The server's camera is in one of two modes:

- **Capture mode:** raw captures, as in §4–§6. The server starts in this mode.
- **Preview mode:** the camera runs continuously in a binned sensor mode with the same field of view, and sends JPEG frames of a fixed size to every preview client. `CAPTURE` is refused ("Capture refused: preview running"). The raw buffers are freed.

If the camera is lost in either mode, the server reopens it in the mode it was in.

### 7.2 Switching

- **`PREVIEW_START`:**
  - Refused while any raw frame is captured but not yet delivered: "Preview refused: N raw frames not yet delivered". Nothing is lost; the client can retry once they have arrived (`FRAME_DELIVERED`).
  - Refused when there is no camera, or while draining for shutdown.
  - Otherwise the server closes the camera, opens it in preview mode and starts it. The `OK` reply is sent once it is running. If that fails, the reply is `ERROR` with the reason, and the server is left without a camera, retrying in capture mode, as after a lost camera.
  - Already previewing: `OK`, and nothing changes.
- **`PREVIEW_STOP`:** the server closes the camera and opens it in capture mode, with the usual warm-up. The `OK` reply is sent once it is open. If that fails, the reply is `ERROR` with the reason, and the server is left without a camera, retrying in capture mode. In capture mode already: `OK`, and nothing changes.
- **Commands are handled one at a time,** so commands sent after a switch wait for it to finish.
- **Messages:** `PREVIEW_STARTED` and `PREVIEW_STOPPED` are pushed to every message client when the mode changes, after the reply. A switch itself is not reported as `CAMERA_UNAVAILABLE`; only a failure is.

### 7.3 Exposure and gain in preview mode

`SET_EXPOSURE` and `SET_GAIN` set the same two values in both modes. In preview mode the camera uses:

- **exposure:** the set exposure, capped at the preview's frame period (25 ms at 40 fps);
- **gain:** the set gain, multiplied by the factor the exposure was cut by, up to the sensor's maximum analogue gain. 100 ms at gain 2 is previewed at 25 ms and gain 8, as bright as a capture would be. If the sensor's maximum is reached, the preview is darker.

The preview takes no throwaway frames: a change shows a few frames later. `PreviewHeader` reports the exposure and gain each frame was actually taken with.

### 7.4 `PreviewHeader`: 48 bytes, followed by `length` bytes of JPEG

| Offset | Size | Type | Field | Value |
|---|---|---|---|---|
| 0 | 4 | `uint32` | `magic` | `PREVIEW_MAGIC` |
| 4 | 8 | `uint64` | `preview_seq` | counts preview frames from the camera, from 0 when the server starts; gaps show frames this client didn't get |
| 12 | 8 | `uint64` | `timestamp` | wall-clock time of the frame, ns since the Unix epoch (libcamera `FrameWallClock`); 0 if unknown |
| 20 | 8 | `int64` | `exposure` | µs actually used; 0 if unknown |
| 28 | 4 | `float32` | `analogue_gain` | gain actually used; 0 if unknown |
| 32 | 4 | `uint32` | `width` | pixels |
| 36 | 4 | `uint32` | `height` | rows |
| 40 | 4 | `uint32` | `pixel_format` | fourcc `"JPEG"` (`0x4745504A`) |
| 44 | 4 | `uint32` | `length` | JPEG bytes that follow, at most `MAX_PREVIEW_BYTES` |

Python: `"<IQQqfIIII"`. C++: `static_assert(sizeof(PreviewHeader) == 48)`.

```cpp
#pragma pack(push, 1)
struct PreviewHeader {
    uint32_t magic;
    uint64_t preview_seq;
    uint64_t timestamp;
    int64_t  exposure;
    float    analogue_gain;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t length;
};
#pragma pack(pop)
```

The body is one complete baseline JPEG (JFIF, YCbCr 4:2:0, full range). Preview frames have no `image_id` or `frame_seq`: they aren't captures.

### 7.5 Delivery

- **Newest frame wins.** The server keeps only the newest encoded frame. Each preview client is sent whatever is newest whenever its socket can take another frame, so a slow client skips frames and is never sent an old one.
- Each frame is written whole; a client that stops reading is disconnected after the 5 s send timeout, without holding up the others.
- **Clients stay connected across switches.** In capture mode they are sent nothing.
- There are no acknowledgements. The client sends nothing after `Hello`; any byte it sends is a protocol error and ends the connection.

### 7.6 Preview client rules

1. Read the 48-byte header and check `magic`. If it's wrong, the stream is out of sync: close and reconnect.
2. If `length > MAX_PREVIEW_BYTES`, it's a protocol error: close and reconnect.
3. Read exactly `length` bytes. If the connection fails before then, discard the partial frame.
4. Keep only the newest frame if frames arrive faster than they are used.

## 8. Socket options

| Option | Server | Client |
|---|---|---|
| `SO_KEEPALIVE`: idle 5 s, interval 2 s, count 3 | all accepted sockets | all sockets |
| `TCP_NODELAY` | control, message, preview | control, data |
| `SO_SNDTIMEO` 5 s | all accepted sockets | — |
| `SO_REUSEADDR` | listening sockets | — |

## 9. Test vectors

Every vector is in hex, byte order as sent. Both the server tests and the API tests encode these values and compare against the bytes, and decode the bytes and compare against the values.

Shared values: `client_id = 0x0123456789ABCDEF`, `image_id = 0x1122334455667788`, `frame_seq = 0xA1A2A3A4A5A6A7A8`.

**`Hello`, data role** (`magic`, `version` 1, `role` 2, `client_id`):
```
52 43 41 4d 01 00 02 ef cd ab 89 67 45 23 01
```

**`Hello`, control role** (`role` 0, otherwise the same):
```
52 43 41 4d 01 00 00 ef cd ab 89 67 45 23 01
```

**`Hello`, preview role** (`role` 3, otherwise the same):
```
52 43 41 4d 01 00 03 ef cd ab 89 67 45 23 01
```

**`STATUS`** (`request_id` 10, `length` 0):
```
00 0a 00 00 00 00 00 00 00
```

**`CAPTURE`** (`request_id` 7, `length` 8, `image_id`):
```
01 07 00 00 00 08 00 00 00 88 77 66 55 44 33 22 11
```

**`SET_EXPOSURE`** (`request_id` 8, `length` 8, 10000 µs):
```
02 08 00 00 00 08 00 00 00 10 27 00 00 00 00 00 00
```

**`SET_GAIN`** (`request_id` 9, `length` 4, gain 2.0):
```
03 09 00 00 00 04 00 00 00 00 00 00 40
```

**`PREVIEW_START`** (`request_id` 11, `length` 0):
```
04 0b 00 00 00 00 00 00 00
```

**`PREVIEW_STOP`** (`request_id` 12, `length` 0):
```
05 0c 00 00 00 00 00 00 00
```

**`MessageHeader` + text, a command reply** (`client_id`, `request_id` 7, `image_id`, `frame_seq`, `OK`, `NONE`, text `"Capture requested"`, 17 bytes):
```
ef cd ab 89 67 45 23 01 07 00 00 00 88 77 66 55
44 33 22 11 a8 a7 a6 a5 a4 a3 a2 a1 00 00 11 00
00 00 43 61 70 74 75 72 65 20 72 65 71 75 65 73
74 65 64
```

**`MessageHeader`, an unprompted event** (`client_id` 0, `request_id` 0, `image_id`, `frame_seq`, `INFO`, `FRAME_DELIVERED`, no text):
```
00 00 00 00 00 00 00 00 00 00 00 00 88 77 66 55
44 33 22 11 a8 a7 a6 a5 a4 a3 a2 a1 02 02 00 00
00 00
```

**`ImageDataHeader`** (`image_id`, `frame_seq`, `OK`, `attempt` 1, `timestamp` 1734700000123456789, `bytesused` 18580480, `frame_duration` 33333, `exposure` 10000, `analogue_gain` 2.0, `width` 4056, `height` 3040, `stride` 6112, `pixel_format` `0x32314752`, `format_modifier` `0x0B00000000000001`):
```
52 49 4d 47 88 77 66 55 44 33 22 11 a8 a7 a6 a5
a4 a3 a2 a1 00 01 00 15 8d 3a 93 75 e4 12 18 00
84 1b 01 35 82 00 00 00 00 00 00 10 27 00 00 00
00 00 00 00 00 00 40 d8 0f 00 00 e0 0b 00 00 e0
17 00 00 52 47 31 32 01 00 00 00 00 00 00 0b
```

**`DataAck`**:
```
52 41 43 4b
```

**`Goodbye`** (`REPLACED`, `by_client_id` `0x0123456789ABCDEF`):
```
52 42 59 45 01 ef cd ab 89 67 45 23 01
```

**`MessageHeader`, preview started** (`client_id` 0, `request_id` 0, `image_id` 0, `frame_seq` 0, `INFO`, `PREVIEW_STARTED`, text `"Preview started"`, 15 bytes):
```
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 02 06 0f 00
00 00 50 72 65 76 69 65 77 20 73 74 61 72 74 65
64
```

**`PreviewHeader`** (`preview_seq` `0xA1A2A3A4A5A6A7A8`, `timestamp` 1734700000123456789, `exposure` 25000, `analogue_gain` 8.0, `width` 640, `height` 480, `pixel_format` `0x4745504A`, `length` 10240):
```
52 50 56 57 a8 a7 a6 a5 a4 a3 a2 a1 15 8d 3a 93
75 e4 12 18 a8 61 00 00 00 00 00 00 00 00 00 41
80 02 00 00 e0 01 00 00 4a 50 45 47 00 28 00 00
```

## 10. Example sessions

**Capture, with the control and data clients on different machines:**

```
data client  → data:    Hello(role=2)
data:        → data client:  Hello(role=2)
ctrl client  → control: Hello(role=0, id=C)
control:     → ctrl client:  Hello(role=0, id=C)
ctrl client  → message: Hello(role=1, id=C)
message:     → ctrl client:  Hello(role=1, id=C)

ctrl client  → control: CAPTURE(request_id=1, image_id=X)
message:     → ctrl client:  OK   req=1 image=X seq=N  "Capture requested"
message:     → ctrl client:  INFO image=X seq=N FRAME_CAPTURED
data:        → data client:  ImageDataHeader(X, seq=N, attempt=0) + body
data client  → data:    DataAck
message:     → ctrl client:  INFO image=X seq=N FRAME_DELIVERED
```

**The data connection drops partway through a frame:**

```
data:        → data client:  ImageDataHeader(X, seq=N, attempt=0) + part of the body
             (connection lost; the client discards the partial frame)
data client  → data:    Hello(role=2)             (reconnect)
data:        → data client:  Hello(role=2)
data:        → data client:  ImageDataHeader(X, seq=N, attempt=1) + body
data client  → data:    DataAck
```

**The acknowledgement is lost:**

```
data:        → data client:  ImageDataHeader(X, seq=N, attempt=0) + body
data client  → data:    DataAck                   (lost with the connection)
             (reconnect)
data:        → data client:  ImageDataHeader(X, seq=N, attempt=1) + body
data client  → data:    DataAck                   (seq N already received: copy discarded)
```

**Previewing, then capturing again:**

```
viewer       → preview: Hello(role=3, id=V)
preview:     → viewer:  Hello(role=3, id=V)
             (capture mode: nothing is sent)
ctrl client  → control: PREVIEW_START(request_id=5)
message:     → ctrl client:  OK   req=5  "Preview started"
message:     → ctrl client:  INFO PREVIEW_STARTED
preview:     → viewer:  PreviewHeader(seq=0) + JPEG
preview:     → viewer:  PreviewHeader(seq=1) + JPEG
preview:     → viewer:  PreviewHeader(seq=3) + JPEG   (seq 2 skipped: the viewer was slow)
ctrl client  → control: CAPTURE(request_id=6, image_id=X)
message:     → ctrl client:  ERROR req=6  "Capture refused: preview running"
ctrl client  → control: PREVIEW_STOP(request_id=7)
message:     → ctrl client:  OK   req=7  "Preview stopped"
message:     → ctrl client:  INFO PREVIEW_STOPPED
ctrl client  → control: CAPTURE(request_id=8, image_id=X)
message:     → ctrl client:  OK   req=8 image=X seq=N  "Capture requested"
```

## 11. Differences from improvements.md §3.4

- **`image_id` is opaque to the server.** It is never checked, and a repeated or zero `image_id` is accepted. improvements §3.4 had the server refuse a repeated cookie; that is dropped.
- **A server-assigned `frame_seq`** is added to `MessageHeader` and `ImageDataHeader`. It identifies a frame for deduplication and event matching, since `image_id` may repeat.
- **`MessageHeader` has an `event` field** (§2, §5), so clients can follow a frame's progress and the camera's state without parsing text. With `frame_seq` the header is 34 bytes.
- **`FRAME_FAILED` has status `ERROR`,** not `INFO`, because it is a camera error that principle 14 says to report.
- **`ImageDataHeader` has a `format_modifier` field.** libcamera describes the sensor's packed raw format as a fourcc *plus* a modifier, and without it a client can't tell packed from unpacked data. With `frame_seq` the header is 79 bytes.
- **Fields are named in `snake_case`** (`frame_duration`, `analogue_gain`) on both sides.
- **Newest client wins only after a valid handshake** (§3.3), so a failed or stray connection can't knock off a working client.
- **`STATUS` text has a fixed `key: value` format** (§4.5).
- **`request_id` 0 is reserved** to mean "none" (for unprompted messages).
- **Several message clients** (§3.3, §5.3): the message port accepts up to `MAX_MESSAGE_CLIENTS` and broadcasts every message to all of them. Control and data stay one client each.
- **No message backlog.** improvements §3.3 kept up to 1000 messages for a reconnecting client; messages sent while no client is connected are now simply discarded (§5.3). The current camera state is sent on each new connection instead.
- **A replaced control or data client is told** (`Goodbye`, §3.5), so two programs don't keep replacing each other.
- **A preview port** (§7), from [preview_plan.md](preview_plan.md), which improvements.md doesn't have, with the `PREVIEW_START` and `PREVIEW_STOP` commands and the `PREVIEW_STARTED` and `PREVIEW_STOPPED` events.
- **Fixed limits and timeouts** are given values: `MAX_CONTROL_PAYLOAD`, `MAX_MESSAGE_TEXT`, `MAX_QUEUED_MESSAGES`, `HANDSHAKE_TIMEOUT`, `MAX_FRAME_BYTES`.
