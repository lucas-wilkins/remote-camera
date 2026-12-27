# Making the Client–Server Protocol Robust

This document proposes changes so that the server **notices disconnects, accepts reconnects cleanly, never loses a frame it could have delivered, and never crashes**.

## 1. Design principles

The proposals follow the principles in [server_design.md](server_design.md). "Principle N" below refers to that list. These are the ones that shape this document most:

**Principle 1: captured data is never lost unless it truly can't be helped.** This drives most of the document and takes priority over the others. In practice:
- The server keeps every frame until the data client has *confirmed* it received the whole frame.
- If the data connection drops at any point, including partway through a frame, the frame is resent from its start when a data client reconnects, followed by the frames after it.
- The data client throws away partial frames and ignores duplicates.
- Losses outside the server's control are a camera failure (reported, never silent), the server process dying, and a forced shutdown (logged, with a count).
- When resources run short, the server refuses new captures; it never drops frames it already holds.

**Principle 5: data and control are kept separate, because the data may go to a different machine from the controller.** So:
- The data client and the control client are **independent**. They may be different programs on different machines. They connect, disconnect and reconnect on their own, and neither can rely on the other being up.
- **Acknowledgements come from the data client, on the data socket.** Only the data client knows whether a frame arrived. The data socket therefore carries a small amount of traffic back to the server (acknowledgements only). Control commands still go only on the control socket.
- Nothing ties the sockets into one session. The control client learns what happened to its frames from messages the server sends it (§3.3).

**Principle 6: one data client.** The server sends each frame to one destination, which keeps the data rate and the Pi's workload down. "Newest client wins" (§3.2) keeps it to one while still allowing reconnects.

**Principle 6a: one control client, for now.** Multiple control clients would be better, especially for seeing replies to control commands. Nothing here is built for them, but nothing here gets in the way either: the v1 wire format already includes the identifiers they would need (§3.4, §7).

**Constraint: camera framebuffers are a fixed, scarce resource.** libcamera allocates a small number of framebuffers (typically a handful) when the server starts. They are not recreated, resized or added to while it runs. A frame occupies one of them from capture until it is acknowledged, so every design choice below aims to keep that time short and to return each buffer for reuse as soon as its frame is safe. This is why frames are delivered **one at a time**: the data client acknowledges the frame it has just received, and only then is its buffer freed and the next frame sent (§3.3).

**Principle 14: crashing is not an option.** The Pi runs headless inside a larger system, is only reached remotely, and has no easy way to be restarted. So:
- Ordinary errors (disconnects, bad input from a client, a failed write) are handled where they happen and never end the process.
- Errors from the camera are pushed as text to the control client on the message socket as soon as they happen, without waiting for the client to ask.
- The server never exits on its own: not at startup and not while running. It keeps its ports open so that someone can connect and find out what is wrong (§3.5).

Where two ways of doing something work equally well, the simpler one is chosen.

## 2. What goes wrong today

| Symptom | Cause |
|---|---|
| Server process dies when a client disconnects | Writing to a closed socket raises SIGPIPE, which isn't ignored |
| Message and data ports never accept a new client | `SendServer::mainLoop` only exits on shutdown and swallows write errors |
| `connected()` stays `true` after the client has gone | Same cause |
| A reconnecting client hangs at connect, or gets nothing | The old half-dead connection still holds the worker, so the new one waits in the listen backlog |
| **Frames are lost when the data connection drops** | A failed send is logged and the request is destroyed. Even a "successful" send only means the bytes reached the kernel's send buffer, not the client |
| Buffers "leak" and captures start failing with "buffers all in use" | Cancelled sends don't pop `requests`, and pop is done without the lock |
| Restarting the server fails to bind | No `SO_REUSEADDR` |
| A dropped Wi-Fi link is never detected | Nothing reads from the message and data sockets, and TCP on its own can wait hours |
| Client mis-parses after an error or partial read | No framing on the control and message sockets, no magic or version on any socket |
| A stalled client blocks the data worker forever | `write()` of an 18 MB frame has no timeout |
| Server exits if the camera is missing or fails to configure at startup | `Main`'s constructor throws, and `main()` catches the exception and returns |
| Camera errors while running are lost or kill a thread | `queueRequest`'s return value isn't checked; camera disconnects aren't handled; an exception thrown inside a callback isn't caught |
| A port that fails to bind stays dead with no error shown | `TCPServer::run` logs the error and returns, and nothing retries |

## 3. Proposals

§3.1–§3.4 build up from the socket layer, and each is useful without the ones above it. §3.5 covers keeping the server running through non-network errors. They can be done in the order given in §5.

### 3.1 Socket hygiene (in `TCPServer`)

Small changes, all made in one place:

- **Ignore SIGPIPE** once at startup: `signal(SIGPIPE, SIG_IGN)` in `main()`. `write()` then fails with `EPIPE` instead of killing the process. Using `send(fd, ..., MSG_NOSIGNAL)` in `write_all*` as well also protects against the signal disposition being changed later.
- **`SO_REUSEADDR`** on the listening socket, set before `bind()`.
- **Retry `bind`/`listen` instead of giving up.** If the port is busy (e.g. an old instance's socket is still closing), log the error and try again every few seconds. Don't exit (principle 14), and don't leave the port dead without any message.
- **TCP keepalive** on every accepted client socket, so a dead peer is noticed without application-level traffic:

  ```cpp
  int on = 1, idle = 5, intvl = 2, cnt = 3;           // dead peer noticed after ~11 s
  setsockopt(fd, SOL_SOCKET,  SO_KEEPALIVE,  &on,    sizeof on);
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,  &idle,  sizeof idle);
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,   &cnt,   sizeof cnt);
  ```

  When keepalive gives up, the socket is marked with an error. The next `poll` reports `POLLERR`/`POLLHUP` and the next `write` fails.
- **Send timeout** on client sockets (`SO_SNDTIMEO`, e.g. 5 s). A client that stops reading makes `write()` fail with `EAGAIN`, which is treated as a disconnect, instead of blocking the worker forever. The timeout applies to each `send()` call, and a call that moves any bytes within it returns normally, so a slow but working link never times out; only a link that moves nothing for 5 s does. Under principle 1, a timeout is never a reason to drop a frame: the frame is resent after the client reconnects.
- **`TCP_NODELAY`** on the control and message sockets on the server, and on the data socket on the client, so short commands, replies and acknowledgements aren't held back by Nagle's algorithm.

### 3.2 Connection lifecycle (in `TCPServer` / `SendServer`)

This adds one rule and one loop shape.

**Rule: a client connection ends as soon as any of these happens, and the server goes straight back to `accept()`:**

1. A `write` fails (including `EPIPE`, `ECONNRESET`, or a send timeout).
2. `poll` reports `POLLHUP`, `POLLERR` or `POLLRDHUP` on the client fd.
3. A `read` returns 0 (orderly close) or an error.
4. A new client connects to the same port ("newest wins", below).
5. A protocol error happens that can't be recovered (bad magic, unknown version, a length too large).

Each port follows this on its own. Losing the control client has no effect on the data port, and the other way round (principle 5).

A write error must **never** be swallowed inside `sendFunction` again. `sendFunction` returns `bool` (or throws), and `mainLoop` returns when it fails. A connection ending never discards what was being sent: that is handled by §3.3.

**One `poll` per worker, which also watches the client fd.** `SendServer` swaps its condition variable for an `eventfd`. It waits on that and the client fd with a single `poll`, the same way `ControlServer` already works. What "the client fd is readable" means is up to the subclass:

- `MessageServer` expects nothing from its client after the handshake, so readable means the client closed or broke protocol: end the connection.
- `DataServer` reads acknowledgements (§3.4) and handles each one there and then. A `read` of 0 means closed.

```cpp
// SendServer::mainLoop, sketch
pollfd fds[2] = {
    { getClientFd(), POLLIN | POLLRDHUP, 0 },   // incoming bytes, peer closed, error
    { wakeFd_,       POLLIN,             0 },   // work to do, or stop()
};
while (running_) {
    int r = poll(fds, 2, 200);
    if (r < 0 && errno != EINTR) return;
    if (fds[0].revents & (POLLERR | POLLHUP | POLLRDHUP)) return;
    if ((fds[0].revents & POLLIN) && !onReadable()) return;   // MessageServer: return false
    if (fds[1].revents & POLLIN) drainEventFd();
    if (!sendPending()) return;                                // false = write failed
}
```

`send()` locks the queue mutex, pushes, and writes to the `eventfd`. `stop()` does the same after clearing `running_`. This also fixes the unlocked `dataQueue`. `DataServer` overrides `sendPending()` to work from its list of outstanding frames (§3.3) instead of a simple queue that empties as it sends.

`DataServer` writes each frame in one blocking write, and only looks at the socket again once it has finished. A disconnect during the write shows up as the write failing (at the latest after the send timeout), and a new client that connects meanwhile takes over once the write ends. Bytes from the client that arrive during the write are read afterwards.

**Newest client wins.** The single worker currently can't accept a new client while it is serving an old one. The usual reconnect case is a client restarted after a crash or a network blip, while the server still holds the old half-open connection. To handle it, the listening fd is added to the same `poll` set. When it becomes readable, the worker accepts the new connection, closes the old one, logs "Client replaced (from <address>)", and continues with the new fd. A reconnect then takes effect immediately instead of waiting for keepalive to time out, and so do any resends it triggers. The `accept`/replace logic lives in `TCPServer`, so `mainLoop` subclasses get it for free through a helper such as `pollClient(extraFds, timeout)`.

- On the **data port** this is principle 6: there is always exactly one destination. Note that a client on a *different* machine connecting to the data port also takes over. That's intended (it's how the data is redirected), and the log line records where from.
- On the **control port** it is a stopgap under principle 6a. A second controller would kick the first one off. If multiple control clients are added later (§7), this port changes to accepting several clients instead.
- The **message port does not use it.** It accepts several clients at once (up to 8) and sends every message to all of them, each with its own capped queue, so loggers and monitors can listen alongside the controller. A new connection replaces an old one only if it has the same `client_id`, or if the limit is reached (then the oldest goes). See [protocol.md](protocol.md) §3.3 and §5.3.

Polling the listening fd also means `run()` never blocks in `accept()`. That fixes the shutdown hang.

**Thread-safety of connection state.**

- `connected_` and `client_fd_` become `std::atomic`.
- **Only the owning worker thread ever reads, writes or closes its client fd.** Other threads only enqueue. That means removing `TCPServer::errorMessageCallback_`, which writes to `client_fd_` from whatever thread calls it.
- `connected()` is still useful for status reporting. Nothing depends on it for correctness: a frame is safe whether or not a data client is connected (§3.3).

### 3.3 Holding frames until delivery is confirmed (in `Main` / `DataServer`)

This is the core of principle 1.

**Writing a frame to the socket is not delivery.** A `write()` that succeeds only means the bytes are in the server's kernel send buffer. If the link drops a moment later, those bytes are lost while the server believes they were sent. The server can only know a frame arrived if **the data client says so**. The data client therefore sends an acknowledgement back on the data socket once it has received a complete frame (§3.4). Until that acknowledgement arrives, the server keeps the frame.

**A fixed pool of requests, one per framebuffer, created once.** At startup, after the framebuffers are allocated, `Main` creates one `Request` per buffer and attaches that buffer to it. These live for the whole run. A capture takes a free request from the pool, sets its controls and queues it. When its frame has been acknowledged, the request is reset with `request->reuse(Request::ReuseBuffers)` and goes back to the pool. Nothing is allocated or freed per frame, which is the usual libcamera pattern. It replaces today's `createRequest` per capture and `unique_ptr` destroyed after sending.

A reused request keeps the cookie it was created with, so the frame's `image_id` is stored alongside it rather than taken from `request->cookie()`.

**Frames wait in a FIFO and go out one at a time.** `DataServer::requests` becomes:

```cpp
struct PendingFrame {
    libcamera::Request* request;                     // owned by the pool
    uint64_t image_id;                               // the client's value, never checked
    uint64_t frame_seq;                              // the server's own number for the frame
    enum State { Capturing, Ready, InFlight } state; // at most one InFlight, always the front
};
std::deque<PendingFrame> pending_;                   // guarded by requestMutex
std::vector<libcamera::Request*> freeRequests_;      // the pool's free list, same lock
```

| Event | Thread | What happens |
|---|---|---|
| Capture accepted | control | Take a request from `freeRequests_`, push `{request, id, Capturing}`, set controls, queue it on the camera |
| Request completes | libcamera | Mark it `Ready`, wake the data worker (no I/O on this thread) |
| Data client connected, nothing in flight, front is `Ready` | data worker | Mark the front `InFlight`, send it from its header |
| Acknowledgement received | data worker | Pop the front (the in-flight frame), `reuse()` its request, return it to `freeRequests_`, then send the next `Ready` frame if there is one |
| Data connection ends, for any reason | data worker | If the front is `InFlight`, set it back to `Ready`. It is resent from its start when a data client connects |

libcamera completes requests in the order they were queued, so the front of the FIFO is always the oldest frame and the first to become `Ready`. The data client therefore gets frames in capture order, resends included.

**An acknowledgement needs no ID.** At most one frame is in flight on a connection, so an acknowledgement can only mean "the frame you just sent me". Acknowledgements also can't go stale. Each one arrives on the connection that carried the frame, and a new connection starts with nothing in flight. An acknowledgement sent just before a connection dropped is lost with it, so the server resends that frame, and the client's deduplication (§4) deals with the copy. An acknowledgement when nothing is in flight, or before the frame has been fully sent, is a protocol error. It ends the connection, and the in-flight frame is resent; an extra acknowledgement is never allowed to release the wrong frame.

**Cost of sending one frame at a time.** Each frame takes one extra round trip, for the acknowledgement, before the next starts: about a millisecond on a local network, against roughly 150 ms (gigabit) to 1.5 s (100 Mbit) to send the frame itself. The link stays almost fully used, and the bookkeeping stays trivial.

This keeps the existing zero-copy path: the frame never leaves its camera buffer, and a resend just `mmap`s and writes it again.

**Telling the control client what happened to its frames.** Under principle 5 the control client may never see the data, so the server reports each frame's progress on the message socket as `INFO` messages that carry the cookie: captured, delivered (acknowledged), failed (camera error). The control client can then track its captures without talking to the data client. These messages are informational: if no control client is connected they are discarded, and nothing is lost but the report.

**Consequences:**

- **Captures are allowed while no data client is connected.** The frame waits in its buffer until one connects. A short drop on the data port therefore doesn't interrupt an acquisition, as long as buffers last. The capture reply says so: "Capture requested (no data client connected; frame will be held)".
- **Pressure is handled by refusal, not loss.** If `freeRequests_` is empty, every framebuffer holds a frame not yet delivered, and `CAPTURE` is refused with an error reply ("all N camera buffers in use"). `STATUS` reports how many buffers are capturing, waiting to send and in flight, and whether a data client is connected.
- **How long a buffer is held.** A buffer is busy from capture until its acknowledgement: exposure, then waiting behind earlier frames, then transfer, then one round trip. The data client decides the last part, so it should acknowledge as soon as the frame is safely in its own hands (§4), and not after slow work such as analysis.
- **The buffer count is fixed for the run.** libcamera picks it by default. A command-line option could request a different count *at startup*, within what the camera and its memory allow, but it never changes while the server runs.
- **Frames stay in their camera buffers until acknowledged; they are never copied out to RAM.** The data worker stays on the in-flight frame until it is acknowledged, and the frames behind it wait where the camera put them. Copying waiting frames into RAM to free their buffers would only add memory traffic on the Pi and a second place for frames to sit. It wouldn't make delivery any faster, because the network is the bottleneck. When all buffers are busy, the answer is to refuse captures until the data client catches up.
- **Camera-side failures** (`RequestCancelled`, a frame with `FrameError`) can't be recovered by the server. They are *reported*, never dropped silently. The data client gets a data header with a non-OK status and no body, which it acknowledges like any other frame, so the buffer goes back to the pool. The control client gets a "failed" `INFO` message.

**Other fixes in this area:**

- **One lock.** `bufferIndexMutex` and `requestMutex` are merged into a single `requestMutex`, which guards both `pending_` and `freeRequests_`. "Is a buffer free?" and taking it then happen as one step. `bufferIndex` is dropped; the free list replaces it.
- **Graceful shutdown drains first.** On Ctrl-C the server stops accepting captures and waits until `pending_` is empty, sending and collecting acknowledgements as normal. It prints progress, then exits. A **second** Ctrl-C forces the exit, logging how many frames were not delivered and their IDs. Only then does `~Main` call `camera->stop()` and delete the servers, in that order.
- **Messages are not kept.** While no message client is connected, messages are discarded. Messages are reports, not data, and anything about a frame's fate also reaches the data client in the frame's own header. A newly connected message client is sent the current camera state first (protocol.md §5.3).

### 3.4 Framing, versioning and acknowledgement (wire format v1)

Robust *connections* still need a robust *protocol*, so both sides can find message boundaries, recover, confirm delivery, and match replies to commands. All of it uses packed POD headers.

**Handshake.** The first thing a client sends on **each** socket it opens is:

```cpp
#pragma pack(push, 1)
struct Hello {
    uint32_t magic;       // 'RCAM' = 0x4D414352
    uint16_t version;     // protocol version, 1
    uint8_t  role;        // 0 = control, 1 = message, 2 = data
    uint64_t client_id;   // random, chosen once per client program instance
};
#pragma pack(pop)
```

The server checks `magic`, `version` and that `role` matches the port. It replies with the same struct, carrying its own version, and closes the connection on any mismatch. That stops an old client quietly mis-parsing a new header (exactly the `uint32` vs `uint64` cookie problem), and stops a client connecting to the wrong port.

`client_id` identifies a client *program*, not a session spanning all three sockets. A control program uses the same ID on its control and message sockets; the data client has its own. The server uses it for logging. In future it can also route replies to the right controller (§7). It never decides whether a frame is delivered: outstanding frames go to whichever data client is connected, including a restarted one with a new ID. Under principle 1, a frame is better delivered to a new instance of the data client than thrown away.

**Control frames** (control client → server): a fixed header followed by a payload.

```cpp
struct ControlHeader {
    uint8_t  type;        // ControlMessageType
    uint32_t request_id;  // chosen by the client, echoed in the reply
    uint32_t length;      // payload bytes that follow
};
```

`ControlServer` reads into an accumulating buffer and handles every complete frame it contains, keeping any partial frame for the next `read`. One `read` is no longer assumed to be one message. Payload size is then checked per type (STATUS = 0, CAPTURE = 8, SET_EXPOSURE = 8, SET_GAIN = 4). A wrong size gets an error reply. An unknown type can be skipped using `length`, so a newer client can talk to an older server. A `length` above a fixed limit (say 4 KiB) is a protocol error and ends the connection.

The server has **no opinion on the cookie** (`image_id`): it is the clients' own label, copied unchanged into the messages and data header for that frame, and never checked or refused, repeats and 0 included. The server identifies frames by its own `frame_seq`, which is what the data client deduplicates on and what the control client matches events by. See [protocol.md](protocol.md) for the exact v1 format, which supersedes the sketches in this section.

**Message frames** (server → control client):

```cpp
struct MessageHeader {
    uint64_t client_id;   // control client whose command this answers; 0 = sent unprompted
    uint32_t request_id;  // from the ControlHeader; 0 = sent unprompted
    uint64_t image_id;    // the frame this is about, if any; else 0
    uint8_t  status;      // 0 = OK, 1 = ERROR, 2 = INFO
    uint32_t length;      // UTF-8 bytes that follow; no trailing newline
};
```

The client can now split messages reliably, tell errors from successes without searching the text for "ERROR", and match each reply to its command. `image_id` lets it follow a capture's progress (§3.3) without parsing text. `client_id` is unused while there is one controller, but makes room for several (§7). The text stays human-readable, so `manual_client.py` style debugging still works.

**Data frames** (server → data client): `ImageDataHeader` gets a magic number, a status, the image geometry and a resend counter, and the cookie is widened to 64 bits:

```cpp
struct ImageDataHeader {
    uint32_t magic;          // 'RIMG'
    uint64_t image_id;       // full 64-bit cookie
    uint8_t  status;         // 0 = OK, 1 = cancelled, 2 = camera error; bytesused == 0 if not OK
    uint16_t attempt;        // 0 the first time, +1 for each resend
    uint64_t timestamp;
    uint32_t bytesused;
    int64_t  frameDuration;
    int64_t  exposure;
    float    analogueGain;
    uint32_t width, height, stride;
    uint32_t pixelFormat;    // libcamera fourcc
};
```

The data client may never see the control traffic (principle 5), so this header must describe the frame fully on its own: exposure, gain, geometry and format are all included. `magic` lets the client notice it has lost sync and reconnect instead of reading garbage as an image. `attempt` makes resends visible in logs and tests; the client doesn't need it to be correct.

**Acknowledgements** (data client → server, on the data socket):

```cpp
struct DataAck {
    uint32_t magic;          // 'RACK'
};
```

This is fixed-size, and it is the only thing the data client ever sends after `Hello`. It carries no ID: it always refers to the frame currently in flight (§3.3). `DataServer` reads it into a small accumulating buffer, since 4 bytes may still arrive split across reads. The following are all protocol errors that end the connection, after which the in-flight frame is resent:
- a bad magic,
- an ack while nothing is in flight.

There is no reply. With `TCP_NODELAY` on the client, the ack reaches the server quickly.

**Why the whole frame is resent rather than resumed partway through.** Resuming from the last byte received would mean the client reporting an offset after each reconnect, and the server trusting it. Restarting from the header is simpler, and the client's rule is easy: anything without its full `bytesused` is discarded. The cost is resending up to one frame (about 18 MB) per reconnect, which is acceptable for the occasional network drop this is meant to cover.

**Liveness from the client side.** The clients can't rely on getting data, because captures happen only on request, so each needs its own way to see a dead server. TCP keepalive on the client sockets is enough for both. Optionally the control client also sends `STATUS` every few seconds and treats a missing reply as a dead link.

### 3.5 Staying up (principle 14)

The sections above deal with network errors. This section covers everything else that could stop the server today.

**The network comes up first and always stays up.** `main()` starts the three servers *before* touching the camera, and nothing after that can close them except shutdown. If the camera can't be opened or configured, the server keeps running in a "no camera" state:
- The error is pushed on the message socket straight away (below).
- `CAPTURE` is refused with an `ERROR` reply that gives the reason.
- The server tries to open the camera again every few seconds. A new or different error is pushed when it happens, and so is "camera opened" when a retry succeeds. The same failure repeated on every retry is logged locally but not pushed again, so the message socket isn't flooded.

A camera that is attached late, or recovers after a fault, is then picked up without anyone having to restart the server remotely. This means splitting `Main`'s constructor into "start network" and a separate, repeatable "open camera" step, which reports failure instead of throwing.

**Camera errors are pushed, not polled.** When a camera error or state change happens, the server sends it straight away on the message socket as an unprompted text message: `client_id` and `request_id` are 0, the status is `ERROR` or `INFO`, and `image_id` is set when the message is about a frame. The control client doesn't have to send `STATUS`, or any other command, to find out. The message is put on `MessageServer`'s queue from whichever thread found the error, the libcamera thread included, and the message worker sends it; no thread other than the message worker does network I/O (principle 8). If no control client is connected, the message is discarded; a client that connects later is sent the current camera state first. `STATUS` stays as a snapshot of the current state, for example just after connecting, and is never the only way to learn about an error.

**Camera errors become messages, not exceptions.** Any libcamera call that can fail is checked, and a failure is pushed as an `ERROR` message as described above (principle 14: "errors with the camera should be sent as text on the control stream"). This covers `acquire`, `configure`, `start`, `allocate`, `queueRequest` and `mmap` of a buffer.
- A capture whose `queueRequest` fails returns its request to the pool, and the `CAPTURE` gets an error reply.
- A frame that fails in the camera (`RequestCancelled`, `FrameError`) is reported as in §3.3.

**Camera disconnects are handled.** libcamera's `Camera::disconnected` signal moves the server to the "no camera" state:
1. The camera is stopped, and frames still in it are reported as failed. libcamera never returns them after a disconnect: by then the camera has already left the running state, so its `stop()` does nothing. The server writes them off rather than waiting for them.
2. Frames already `Ready` stay queued and are still delivered: they are already in memory.
3. The camera is released only after those frames have been delivered, because releasing it also frees their buffers. Only then does the server try to reopen it, creating new buffers; the old and new buffers never exist at the same time.

**No exception escapes a thread.**
- Every worker loop (`TCPServer::run` for each port, the camera retry loop) is wrapped in a `try`/`catch (...)` that logs the error, reports it on the message socket where it can, waits briefly, and restarts that loop. It never ends the thread.
- Callbacks from `ControlServer` into `Main` are wrapped the same way, so a failure there becomes an `ERROR` reply to that command.
- libcamera's `requestCompleted` callback catches everything, because an exception escaping it would end up inside libcamera.

**No aborts on bad state.** Bad input from a client is rejected with an error or a closed connection (§3.2, §3.4). Never use `assert`, `.at()` with an uncaught `std::out_of_range`, or an unchecked `.value()` on an optional that may be empty (as `metadata.get(...).value()` is used today), on any path a client or the camera can reach. An internal inconsistency, such as the FIFO not matching what the camera returned, is logged and reported as an `ERROR` message, and the server carries on as well as it can.

**No growth over time.** A server that runs for months must not slowly fill memory. The fixed request pool (§3.3) and the cap on messages queued for a connected client already ensure this for frames and messages. Every other queue or buffer must also have a fixed limit, including the control read buffer and the data client's ack buffer.

## 4. Client changes

These are built into the new client API described in [client_plan.md](client_plan.md). The old client was left as it was (it has since been removed, and the API is now in `client/`). There are now two client roles. They may be one program or two, on one machine or two (principle 5), and each handles its own connections.

**Data client** (data socket only):
- **Acknowledge once the frame is safe, and promptly.** "Safe" means the full `bytesused` has been received into memory the client owns, for example handed to its own queue. Acknowledging any earlier risks losing the frame. Acknowledging any later (after writing to disk, or after analysis) holds a camera buffer for longer, and stops the next frame being sent. Slow work belongs after the acknowledgement.
- **Send exactly one acknowledgement per frame received, duplicates included**, and never any others. The server reads an acknowledgement as "the frame you just sent". A duplicate needs acknowledging because the first acknowledgement may have been lost when the connection dropped.
- **Discard partial frames** when the socket fails. The frame will arrive again, from its start, after reconnecting.
- **Deduplicate by `frame_seq`**, never by `image_id` (which may repeat): if a frame has already been received, acknowledge it again and drop the new copy. A set of recent sequence numbers is enough.
- **Keep frames it didn't expect**, such as ones captured before the client restarted. Store them under their `image_id`. The header holds everything needed to interpret them.
- **Reconnect on its own** with backoff (0.5 s, 1 s, 2 s … up to 10 s), whatever the control client is doing.

**Control client** (control and message sockets):
- **Reconnect its two sockets together**, since replies to its commands arrive on the message socket. Use the same `client_id` on both. Use backoff, as above.
- **Choose cookies for its own bookkeeping.** The server doesn't care whether they repeat.
- **Match replies to commands** by `request_id`. A command whose reply didn't arrive before a disconnect is reported as failed, not resent automatically: resending `CAPTURE` could capture a second frame.

**Both:**
- **Receive timeouts** (`sock.settimeout`) plus keepalive on all sockets. `TCP_NODELAY` on the data and control sockets.
- A **reader for each socket the server sends on**, which parses headers with `struct`, checks magic and length limits, and hands complete items to the GUI or storage through a queue.
- v1 support in the API's fake server (`client/tests/fake_server.py`), including holding frames until acknowledged and resending them. It is then a test double for the new protocol.

## 5. Suggested order

Each step can be shipped on its own and leaves things better than before:

1. **Stop the crashes:** ignore SIGPIPE, `SO_REUSEADDR`, retry on bind errors, fix the shutdown order in `~Main`, add `catch (...)` around each thread's loop and each callback. (Small, and it stops most of the ways the server can die today.)
2. **Connection lifecycle:** `SendServer` with `poll` + `eventfd`, write errors end the connection, keepalive, send timeout, polling the listening fd with "newest wins", atomic state, and removal of `errorMessageCallback_`. (At this point disconnects are detected and reconnects work.)
3. **Request pool, hold and resend:** one request per framebuffer created at startup and reused, the `pending_` FIFO and free list under a single lock, the in-flight frame reset to `Ready` and resent when the connection ends, captures allowed with no data client, refusal when the pool is empty, and the draining shutdown. Without acknowledgements yet, a frame is treated as delivered once it has been fully written. That closes most of the loss window: a frame cut off mid-send is resent. Only frames lost in the kernel send buffer remain at risk.
4. **Wire format v1:** handshake, framed control and message sockets, the new data header, `DataAck` on the data socket, and the switch from "fully written" to "acknowledged" as the point a frame is released and the next one sent. This closes the loss window completely. It is the only step that breaks compatibility, so it changes both ends at once, and the version field makes that safe from then on.
5. **Clients:** the data client's ack/dedupe/reconnect logic and the control client's reconnect and reply matching. These ship together with step 4.
6. **Camera resilience (§3.5):** network started before the camera, the "no camera" state with retries, every libcamera call checked and failures reported, handling of `Camera::disconnected`, and removal of unchecked `.value()`/`.at()`. This step doesn't depend on steps 2–5 and can be done in parallel with them.
7. *(Only if needed)* A startup option for the buffer count.
8. *(Later)* Multiple control clients (§7).

## 6. How to test it

The API's fake server and a small Python test script can run these by hand or in CI, against a real server or the fake one. The main thing to check is the loss test: **every cookie captured is received exactly once by the data client application, with byte-identical contents, whatever happens to the connections.** Run the data client and the control client as separate processes, and ideally on separate machines, so that nothing quietly depends on them being together.

| Scenario | Expected |
|---|---|
| Kill the data client partway through a frame, then reconnect | The same frame is resent from its start (`attempt` = 1), then the rest follow in order; nothing is missing |
| Drop the data link after a frame is fully written but before its ack | Frame is resent on reconnect; the client spots the duplicate, acknowledges it and keeps one copy |
| Reconnect the data client while its old connection is still open (half-open) | New client replaces the old one once the server's write to the old connection times out (10–15 s, as frames are written in one write), and receives all outstanding frames |
| Pull the network cable or turn off Wi-Fi for 30 s during a burst of captures, then restore it | Both sides notice within the keepalive time, the clients reconnect by themselves, and all frames arrive |
| Disconnect the control client while frames are still being sent | Data keeps flowing and acks keep being accepted; on reconnect the control client gets the camera state, and `STATUS` shows what is still outstanding |
| Disconnect the data client while the control client keeps capturing | Captures are accepted and held; they all arrive once the data client reconnects |
| Keep capturing while the data client is away until the buffers are full | Further captures are refused with a clear error; held frames all arrive after reconnecting |
| Restart the data client program (new `client_id`) with frames outstanding | Leftover frames arrive and are kept |
| Connect a data client from a second machine | It takes over the data port; outstanding frames go to it; the log shows the switch |
| Data client stops reading | Send timeout ends the connection; the frame is resent once the client reconnects |
| Data client sends an extra ack (nothing in flight) | Connection is closed as a protocol error; no frame is released wrongly; the in-flight frame is resent on reconnect |
| Data client is slow to acknowledge | The next frame waits; captures are refused once the pool is empty; nothing is lost |
| Run for a long time with many captures | The number of requests and framebuffers never changes; memory use is flat |
| Camera cancels a request | Data client gets a header with a non-OK status and acks it; control client gets a "failed" INFO; the buffer is freed |
| Send two control frames in one `send()`, or one split byte by byte | Both are handled correctly |
| Send a `CAPTURE` again after a reconnect, with the same cookie | Accepted as a new capture with a new `frame_seq`; both frames are delivered |
| Client with the wrong `version` | Handshake rejected with a clear error, and the server is unaffected |
| Capture 1000 times with reconnects at random points on random sockets | All 1000 received exactly once; `STATUS` shows 0 outstanding at the end; the server is still running |
| Start the server with no camera attached, then attach one | Server starts, accepts connections, refuses `CAPTURE` with a reason, then picks up the camera without being restarted |
| The camera disconnects or fails partway through a run, with the control client sending no commands (simulated camera; the camera can't be unplugged on the Pi) | `ERROR` message arrives on the message socket straight away, without any `STATUS` being sent; frames already captured are still delivered; captures are refused until the camera is back |
| Make a callback throw (a test hook in `Main`) | The command gets an `ERROR` reply; the server keeps running |
| Send random bytes to each port for a few minutes (fuzzing) | Connections are closed as protocol errors; the server never crashes and memory use stays flat |
| Ctrl-C with frames outstanding and a data client connected | Server finishes delivering, then exits |
| Ctrl-C twice with frames outstanding and no data client | Server exits and logs the IDs of the frames not delivered |

## 7. Later: multiple control clients (principle 6a)

This isn't part of the plan above, but the plan leaves room for it. When it's wanted:

- The control port accepts several clients instead of "newest wins", each with its own read buffer. The message port already accepts several clients and broadcasts every message to all of them.
- Replies are already broadcast, with `client_id` and `request_id` saying whose they are, so each controller picks out its own. Frame progress, settings changes made by another controller, and errors reach every controller the same way.
- Captures from any controller go into the same `pending_` list and the same single data client (principle 6). The server never needs cookies to be unique; controllers that share a data client may want their own convention for telling their frames apart.
- `SET_EXPOSURE` / `SET_GAIN` from one controller change the settings for all. That needs no locking beyond what exists, but the broadcast "settings changed" message matters so that controllers don't each assume their own value.

Because v1 already carries `client_id` in `Hello` and `MessageHeader`, this needs no change to the wire format.
