# Execution Plan

How to carry out [improvements.md](improvements.md) (server) and [client_plan.md](client_plan.md) (new client API) as a series of small stages. Each stage can be given to an implementing agent or developer on its own, finished and checked before the next stage that depends on it starts.

The design principles in [server_design.md](server_design.md) apply to every stage.

## 1. Stage overview

The stages run one at a time, in this order. Each one starts only when the one before it is done.

```
1 ─► 2 ─► 3 ─► 4 ─► 5 ─► 6 ─► 7 ─► 8 ─► 9 ─► 10 ─► 11
```

| Stage | Name | From | Needs |
|---|---|---|---|
| 1 | Write the v1 protocol specification | improvements §3.4 | — |
| 2 | Core client API (v1) | client_plan §5 phase 1 | 1 |
| 3 | Server groundwork: PC builds and a test binary | — | — |
| 4 | Stop the crashes | improvements §5 step 1 | 3 |
| 5 | Connection lifecycle | improvements §5 step 2 | 4 |
| 6 | Request pool, hold and resend | improvements §5 step 3 | 5 |
| 7 | Camera resilience + simulated camera | improvements §5 step 6 | 6 |
| 8 | Server speaks v1 | improvements §5 step 4 | 7, 1, 2 |
| 9 | Integration: real server + API | improvements §6 | 8, 2 |
| 10 | Qt adapter | client_plan §5 phase 2 | 2 |
| 11 | Clean-up: nothing depends on the plan's stages | — | 1–10 |

Why this order:
- **Stages 1 and 2 first.** The protocol is written down, then implemented once in Python against a fake server. Mistakes in protocol.md show up there, where they are cheap to fix, before any C++ is written to it. Fix protocol.md during stage 2 if needed; after stage 2 it is treated as final.
- **Stages 3–7 next, one after another.** Each changes `server/main.cpp` and `server/servers.h`, and each builds on the one before. They keep today's protocol, so `client/` keeps working for the Pi checks until stage 8.
- **Stage 8 after stage 2,** so the finished API is there to test the v1 server against `server_sim`, alongside the raw-socket tests for errors the API would never produce.
- **Stage 9** tests the real server and the API together, on the PC and then on the Pi.
- **Stage 10 last.** Nothing else depends on the Qt adapter.

**Backlog**, not scheduled: a startup option for the buffer count (improvements §5 step 7), and multiple control clients (improvements §7).

## 2. Rules for every stage

- **Only write the code the stage asks for.** Don't add packaging or configuration files (`pyproject.toml`, `setup.py`, `requirements.txt`), READMEs, deployment or service files, CI setup, or example programs, unless the stage lists them.
- **Don't run any git commands.** No branches, commits, tags, stashes or resets. The user handles version control.
- **Never modify `client/`.** It stops working with the server at stage 8, and that's accepted.
- **Only change the files and folders in the stage's "Touch" line.** Anything else found along the way goes into the stage's handoff notes in §5, not into code.
- **Don't change the wire format before stage 8.** Stages 4–7 keep today's protocol.
- **Server:** C++20 and POSIX only, with no new libraries (principle 13).
- **API:** the standard library and numpy only. PySide6 is allowed in `client_api/qt.py` and its test, and nowhere else. Tests use pytest: plain test functions with `assert`, shared fixtures in `client_api/tests/conftest.py`, and `pytest.mark.parametrize` for repeated cases. pytest is installed for Python 3.13 on the PC.
- **Code layout, Python and C++ alike:** the user finds dense code hard to read, so space it out.
  - A blank line after a docstring or header comment, before the code.
  - A blank line between blocks that aren't connected: separate guard clauses, `with` blocks, `if` statements and loops.
  - A blank line between the conceptually different steps of a function, e.g. receive / check / build / record / hand on / acknowledge. A short comment naming a group helps where the step isn't obvious.
  - When a function or loop body is made of several such groups, a blank line after the `def` or loop header too.
  - Tests: blank lines between setup, the action and the checks.
  - No trailing whitespace on blank lines. `client_api/data.py` (`DataClient._serve`) and `client_api/control.py` (`_on_wire_message`) are the reference examples.
- **Pi checks are part of every server stage (4 onwards).** Each server stage updates `server/tests/pi_checks.py` as one of its tasks, whether or not the stage's task list says so:
  - add one check per item in the stage's **Pi check** list that can be automated, to the group it belongs in (`lifecycle`, `connections`, `buffers`, `camera`, `protocol`, `settling`, `drain`), or to a new group added to `GROUPS` (so `--group` offers it), and list the checks in the module docstring under their group; no stage numbers in names, options or log files; items that can't be automated (a second machine, unplugging hardware) stay manual and are named in the stage's handoff notes;
  - keep every earlier stage's checks passing: if the stage changes behaviour an earlier check relies on (reply text, `STATUS` format, protocol), update that check in the same stage;
  - never assume the camera's buffer count, frame size or timing: read them from the server (`STATUS`, the frame header). The Pi's camera has **2** buffers;
  - each check leaves the session in a known state even when it fails (see `recover()` in stage 6), so one failure can't cascade into the checks after it;
  - before handing over, run the whole script against a stand-in server in WSL (from stage 7, `server_sim`), with 2 buffers as well as more, and report the result as "passed against the stand-in", never as a Pi pass.
- **End-to-end tests are kept up to date.** `tests/` (repository root) holds pytest tests of `client_api` talking to the server over real sockets, one server process per test. They run on the Pi against the real server and camera (`./run_end_to_end_tests.sh`) and on the PC against `server_sim` in WSL (`py -3.13 -m pytest tests --server-args="--sim-frame-bytes 18580480"`). Any stage that changes how the server or `client_api` behaves updates them in the same stage and runs them on the PC before handing over. Like the Pi checks, they never assume the buffer count, frame size or timing; they read them from `STATUS` and the frames.
- **Exposure and gain take time to change.** In libcamera a new exposure or gain takes effect several frames after it is requested, and on the Pi the number varies (protocol.md §6.1). Since preview plan step 1, the server covers this itself: as soon as a value changes it takes throwaway frames until one shows the new settings applied (at most 8), so a capture comes out with the settings in force when its `CAPTURE` arrived (protocol.md §6.5). A test that checks a frame's exposure or gain expects the new values on the first frame after a change, allowing only for the sensor's rounding. `server_sim` delays settings by 2 frames (`--sim-settings-delay`) and reports which request each frame's settings came from, as the Pi does (`--sim-no-settings-report` turns that off, as a camera other than the Pi's would), so the PC tests exercise this too.
- **Python typing:** every function, method and attribute is annotated; use enums and `Literal`s rather than bare strings or ints for fixed sets of values, and a field that holds text is a `str` (empty when there's none), never `None`.

**Definition of done**, for every stage:
1. Every automated check in the stage's **Acceptance** list passes on the PC. If a check can't run in the environment, say so; never report it as passed.
2. Server stages: the user has run the **Pi check** and it passed.
3. [protocol.md](protocol.md) is updated if anything on the wire changed.
4. The stage's row in §5 is updated: its status, plus handoff notes on anything unfinished, unexpected or left for later.

## 3. Environments

| Where | What can run there | Who uses it |
|---|---|---|
| PC, WSL | Server **compile check**: all sources compiled against the libcamera headers in `/mnt/d/git_stuff/libcamera`, with no linking. From stage 3: the libcamera-free test binary `server_tests`. From stage 7: the simulated server `server_sim` | Implementing agent |
| PC, Windows | Python with numpy (and PySide6 for the Qt test), running the `client_api` tests | Implementing agent |
| Raspberry Pi | Full server build and run with the real camera | **User only** |

Commands, once stage 3 has set them up:

```bash
# Server, in WSL, from the repository root
cmake -S server -B server/build-wsl -DCMAKE_BUILD_TYPE=Release
cmake --build server/build-wsl --target server_compile_check server_tests
./server/build-wsl/server_tests
cmake --build server/build-wsl --target server_sim      # from stage 7

# API, from the repository root
py -3.13 -m pytest client_api/tests
```

**If the WSL build fails for reasons outside the stage's code** (missing or mismatched libcamera headers, compiler version, CMake setup), stop and report the error in full. Don't change the header paths, install anything, or work around it. The user decides what to do.

**Pi check (user).** Build and run the stage's server code on the Pi the usual way, work through the stage's **Pi check** list, and record the result in §5. On the Pi, `./run_server_tests.sh` builds and runs `server_tests`, and `./run_pi_checks.sh` builds the server and runs the automated Pi checks in `server/tests/pi_checks.py` (camera attached, no other server running). From stage 4 on, each server stage adds its Pi checks to `pi_checks.py` where they can be automated, following the Pi checks rule in §2. `./run_end_to_end_tests.sh` builds the server and runs the end-to-end tests in `tests/` (needs Python 3.11+, numpy and pytest on the Pi; it says how to install them if they're missing). `./run_all_tests.sh` runs all three scripts in turn and reports which failed.

## 4. Decisions made

| # | Decision |
|---|---|
| D1 | The user runs the server on the Pi. The stages add no deployment, service or startup files. |
| D2 | No git operations of any kind. `client/` may stop working once the server speaks v1. The server supports v1 only from stage 8. |
| D3 | The API lives in `client_api/` and uses threads. Code only: no package metadata, and no stated minimum Python version. |
| D4 | The API only has to work with the v1 server. |

## 5. Status

Updated at the end of each stage.

| Stage | Status | Pi check | Handoff notes |
|---|---|---|---|
| 1 | done (approved by user) | n/a | protocol.md §10 lists where it departs from improvements §3.4: an `event` field in `MessageHeader`; a server-assigned `frame_seq` in messages and data headers, used for deduplication, with `image_id` opaque to the server (never checked; repeats and 0 allowed); `format_modifier` in `ImageDataHeader`; `FRAME_FAILED` as `ERROR`; newest-wins (control, data) only after a valid handshake; several message clients with every message broadcast to all; no message backlog, with the camera state sent to each new message client; fixed `STATUS` text; `request_id` 0 reserved; fixed limits. Stage 5 implements newest-wins and several message clients before handshakes exist; stage 8 moves them after the handshake and adds same-`client_id` replacement. The expected `pixel_format`/`format_modifier` values (§6.1) are unverified and must be checked on the Pi in stage 8. improvements.md and client_plan.md were updated to match where they conflicted. |
| 2 | done (approved by user) | n/a | Final: 73 pytest tests pass with `py -3.13 -m pytest client_api/tests` (details at the end of this note). The default `python` on this PC has no numpy; Python 3.13 has numpy and PySide6. No protocol.md corrections were needed. **Beyond client_plan:** exceptions are in `errors.py` and `ConnectionConfig` in `transport.py` (neither listed in the layout); tests share `tests/util.py`; every client has `wait_connected()`, `on_error()` (a `ListenerError` event when a listener raises) and a `closed` connection state; `MessageClient`/`ControlClient` have `wait_for_message()`. **Listeners or pull, not both:** frames (and messages) go to `on_*` listeners if any are registered, otherwise they wait for `wait_for_*()`, which raises `RuntimeError` while listeners exist. Frames waiting either way count towards `queue_size`; kept messages are capped at 1000, oldest dropped. `close()` hands already-acknowledged frames to listeners first; an unacknowledged frame stays with the server. **Windows finding:** shutting a socket down from another thread does not wake a reader waiting on an idle socket, so each connection has its own stop flag that readers check every 0.2 s. `ControlClient` drops its other socket when one disconnects, and ignores the disconnect it caused, so the two don't keep knocking each other off. **Unpacking:** 10/12-bit CSI-2 packed and unpacked 8–16-bit Bayer; anything else raises `UnsupportedFormatError`. **Typing (after review):** fully annotated; connection states are a `ConnectionState` enum and `ConnectionEvent.reason` is a `str` (empty when there is none); listener lists and queues are generic over their item type; decoding is strict, so an enum value version 1 doesn't define (role, message status or event, frame status) is a `ProtocolError`. No type checker is installed; checked with the editor's Pylance on the package modules. Now 51 tests. **Layout (after review):** all of `client_api/`, tests included, re-spaced with blank lines between unconnected blocks and steps (rule in §2); tests still pass. **pytest (after review):** tests converted from `unittest` to pytest functions with fixtures in `tests/conftest.py` (fake server; connected control and message clients; data-client factory; capture helper; every client closed before the server stops). Parametrized cases bring the count to 73, all passing (4 runs in a row) with `py -3.13 -m pytest client_api/tests`. Not tested against a real server (stage 8). |
| 3 | done (approved by user) | not recorded; stage approved by user | `server_compile_check` and `server_tests` build in WSL (g++ 13.3, cmake 3.28) against the fallback headers; `server_tests` passes 5/5, five runs in a row. Both targets are `EXCLUDE_FROM_ALL`, so the Pi's default build is unchanged. **Code moved:** `SendServer<T>` and `MessageServer` moved from `main.cpp` into the end of `servers.h` unchanged; `servers.h` now includes `constants.h` (it used `ControlMessageType` but relied on `main.cpp` including it first) and the standard and socket headers the moved code needs. **Test runner:** `server/tests/check.h` (`TEST`, `CHECK`, `CHECK_EQ`), `tests/main.cpp` (runs all, non-zero exit on failure, ignores SIGPIPE for the test process only), `tests/loopback.h` (free port, a loopback `Client` with 2 s timeouts, and `Running<Server>`, which stops a server before it is destroyed). **Found, left for later stages:** (1) a server can only stop while a client is connected: with none, its worker is blocked in `accept()` and `stop()` waits forever. The tests work round this by stopping each server while its client is still connected (stages 4/5). (2) `TCPServer::run` never closes its listening socket. (3) Destroying a `SendServer` without calling its own `stop()` first leaves the worker running in `SendServer::mainLoop` while the derived parts are destroyed, because `~TCPServer` calls `TCPServer::stop()`. (4) `cmake_minimum_required` raised from 3.1 to 3.16 at the user's request, which removes cmake's deprecation warning; the Pi needs cmake 3.16 or newer. (5) The build folder is `server/build-wsl/`, inside the repository; it holds build output only (now in `.gitignore`). **After review:** `run_server_tests.sh` in the repository root builds and runs `server_tests` on the Pi (in `server/build`); a root `.gitignore` was added; the stray comma in `set(LIBCAMERA_FOUND FALSE)` was fixed. |
| 4 | done (approved by user) | passed (user ran `run_pi_checks.sh`) | Builds in WSL (`server_compile_check`, `server_tests`); `server_tests` passes 8/8, five runs in a row. Checked against deliberately broken copies (not kept): without `MSG_NOSIGNAL` the test run is killed by SIGPIPE (exit 141); without `SO_REUSEADDR` the port-reuse test fails. **Done:** SIGPIPE ignored in `main()`, and `write_all*` use `send(..., MSG_NOSIGNAL)` (errors now include `strerror`). `TCPServer::run` split into `run` (catch-all, wait 1 s, restart), `serve` (listen and accept; the listening socket is now closed when it ends, which the port-reuse test needs) and `openListeningSocket` (`SO_REUSEADDR`; `socket`/`bind`/`listen` failures logged and retried every 2 s while still stoppable). Errors while serving a client end that client's session only. `SIGINT` and `SIGTERM` blocked before `Main` is built; `sigwait` on both. `~Main` stops the camera before deleting the servers. `ControlServer` callbacks run through `replyFrom`, so a throw becomes `ERROR: <COMMAND> failed: <reason>`; passing the reply on is also guarded. `requestCallback` and `DataServer::sendFunction` catch everything (so `requests.pop()` always runs after a send error). `~TCPServer` is virtual and calls `TCPServer::stop()` non-virtually; `SendServer`, `MessageServer`, `DataServer` and `ControlServer` each stop in their own destructor; both `stop()`s return early if already stopped. The test runner no longer ignores SIGPIPE, so the tests check `MSG_NOSIGNAL`. **Found, left for later:** (1) the worker thread is started inside `TCPServer`'s constructor, so a client already waiting when a server starts could be accepted and `mainLoop()` called before the derived class has finished constructing, which is a pure virtual call and would abort. Fix: start the thread from the owner after construction (stage 5 is the natural place). (2) `accept()` failing repeatedly (e.g. out of file descriptors) loops without a pause. (3) Stopping still needs a client being served (stage 5). (4) `Main`'s constructor throwing (no camera) still ends the process (stage 7). **After review:** stage 4's Pi checks automated in `server/tests/pi_checks.py` (stdlib Python, today's protocol), run on the Pi with `./run_pi_checks.sh`; it keeps a client on every port whenever it stops the server, because of (3). Tested in WSL against a stand-in server built from `servers.h`: all 7 checks pass, a stand-in that dies of SIGPIPE fails check 1, and one that doesn't handle SIGTERM fails 3a. |
| 5 | done, automated Pi checks passed | checks 1–3 passed in the stage 6 run of `run_pi_checks.sh`; manual check 4 (client network off for 30 s) not recorded | Builds in WSL; `server_tests` passes 18/18, three runs in a row (about 18 s a run, mostly the stalled-client test). With newest-wins switched off in a throwaway copy, both replacement tests fail. **Structure:** `TCPServer` owns the port, an `eventfd` wake-up, the restart loop and `stop()` (non-virtual now; it wakes the worker, so it returns at once with or without a client, which fixes stage 4's note (3)). `SingleClientServer` (new) serves one client at a time with newest-wins, through `pollClient()`, which watches the client, the wake-up and the listening socket; a new client ends the current session and is served next. This sits in its own class rather than in `TCPServer` because `MessageServer` doesn't use it. `ControlServer` and `SendServer<T>` derive from it; `SendServer` has a locked deque, sends before polling, and treats bytes from the client as closed. `MessageServer` now derives from `TCPServer` directly: up to 8 clients, a queue of up to 1000 messages each, non-blocking writes, and a client is dropped if it overflows, stalls for `SEND_TIMEOUT` with messages waiting, fails a write or sends anything; a 9th connection closes the oldest. Messages with no listener connected are dropped (protocol.md §5.3), a change from today, where they waited for the next client. Client sockets get keepalive 5/2/3, `SO_SNDTIMEO` 5 s, and `TCP_NODELAY` on control and message. `errorMessageCallback_` removed; `connected_` and the client fd are atomic. `DataServer` writes each frame in one write, as before; any failure part way through a frame ends the connection (the frame is lost until stage 6). Chunked writes were added and then removed at the user's request. `accept()` failures now pause 100 ms (stage 4 note (2)). **Beyond the Touch line:** worker threads now start from an explicit `start()` instead of the constructor, because the worker now calls a virtual function at once; `Main` calls `start()` on each server after wiring its callbacks (stage 4 note (1)). **Found:** a blocked `send()` with `SO_SNDTIMEO` returns a partial count if any bytes moved within the timeout, so a client that stops reading is dropped after two or three timeouts (10–15 s), not 5 s. **Pi checks:** stage 5 checks 1–3 automated in `pi_checks.py` (`--stage 5`; `./run_pi_checks.sh` runs stages 4 and 5); check 4 (client network off) needs a second machine and stays manual. Tested against a stand-in server in WSL: 12/12 pass. |
| 6 | done (approved by user) | passed (user ran `run_pi_checks.sh`: stages 4, 5 and 6 all pass) | Builds in WSL (`server_compile_check`, `server_tests`); `server_tests` passes 28/28, three runs in a row. New `server/pending_frames.h`: `PendingFrames<Handle>` (FIFO + free list, one mutex; acquire / abandon / markReady / discard / startSend / release / resetInFlight / counts / waitUntilEmpty). `SendServer<T>` in servers.h is replaced by `FrameSendServer<Handle>`, which sends from a `PendingFrames` one frame at a time and resets the in-flight frame whenever the connection ends; `DataServer` derives from it. The stage 5 data-port tests moved to `tests/test_frame_send_server.cpp` (with `tests/string_frame_server.h` replacing `string_send_server.h`), plus tests for holding frames, FIFO order and resending a frame cut off part way. `Main` creates one request per framebuffer at startup and reuses it (`reuse(ReuseBuffers)` just before each queue); a refused or throwing `queueRequest` returns the request to the pool; cancelled or failed frames (request status, or a buffer with a non-success `FrameMetadata` status) are discarded, freed and reported as an `ERROR` message; `~Main` now deletes the control server, stops the camera, deletes the data then message servers, destroys the requests, then frees the buffers and releases the camera. `STATUS` text changed to `Buffers: N capturing, N ready, N in flight, N free (of N)` / `Data client: …` / exposure / gain. Captures with no data client reply "Capture requested (no data client connected; frame will be held)". Draining shutdown in `Main::drain`, using `sigtimedwait` for the second signal. `frame_seq` (random start) is kept in the pending list and logged, not yet on the wire. `pi_checks.py` has stage 6 checks 1–4 (`--stage 6`); all 18 checks pass against a stand-in server in WSL, not yet against the real server. **Outside the Touch line:** `CMakeLists.txt` (new test sources, `pending_frames.h` in the server target) and `tests/check.h` (`CHECK_EQ` now copies its values: it held a reference into a temporary, which made four new tests fail spuriously). **Left as planned:** each send still `mmap`s/`munmap`s the plane; the header still sends `bytesused` while the full plane `length` is written; `image_id` is still truncated to 32 bits in the v0 header; failed frames are not yet sent to the data client (stage 8 adds a status in the header). A capture that slips in just as draining starts is still accepted and waited for. **After the first Pi run (5 checks failed):** libcamera's Raspberry Pi pipeline marks the first ~6 frames after `start()` as `FrameStartup` (or `FrameError` while invalid), and stage 6 discarded them as failed, silently as far as the checks could see. At the user's choice, `Main::warmUp()` now runs straight after `camera->start()`, before the servers exist: it queues every pool request, requeues each one that comes back before a normal frame has been seen, and puts them all in the pool once they are back (logged as "Camera warm-up: N startup frame(s) discarded"). If warm-up fails or takes over 20 s, the camera is stopped and the server exits with the reason (stage 7 makes this a "no camera" state instead). Failed frames are now also logged on stdout with the reason (cancelled / frame error / frame cancelled / startup frame). **Second Pi run:** stages 4 and 5 pass; stage 6 check 1 assumed 3 buffers but the Pi has 2, and its early return left the data socket closed and frames held, failing the rest. `pi_checks.py` now caps check 1 at the buffer count, and `recover()` runs after every stage 6 check (receive and discard until every buffer is free, then a fresh data connection). All stage 6 checks pass against the stand-in with 2 and with 4 buffers. |
| 7 | done (approved by user) | passed, in the stage 8 runs (7.1–7.3; 7.3 after the camera-manager fixes recorded under stage 8) | Builds in WSL (`server_compile_check`, `server_tests`, `server_sim`). `server_tests` 28/28; `server/tests/test_sim.py` (stdlib, run in WSL: `python3 server/tests/test_sim.py`) 4/4 in three runs: no camera then it appears, frame failures, disconnect mid-run, 60 s of random bytes on all ports. `pi_checks.py` stages 4–6 pass against `server_sim` (18 MB frames, 2 and 4 buffers), and the new `--stage 7` check passes against `server_sim --sim-fail-opens 1000`; none of it run on the Pi yet. **User decisions at the start of the stage:** buffers and requests are created when the camera opens and freed when it closes, with no overlap (after a loss, held frames are delivered, then the camera is closed, then reopened); each buffer is mapped once when the camera opens. **Structure:** `camera_backend.h` (buffers by index, `planes()` as mapped spans, `queue()`, completion and disconnect callbacks, `open()`/`stop()`/`close()` returning text errors); `libcamera_backend.*` (all of today's libcamera code, every call checked, request cookie = buffer index, `FrameStartup`/`FrameError`/cancelled mapped to `FrameResult`); `sim_backend.*` (pattern: image_id as 8 LE bytes, then byte i = i & 0xff; options `--sim-buffers`, `--sim-frame-bytes`, `--sim-fail-opens`, `--sim-startup-frames`, `--sim-fail-every`, `--sim-disconnect-after`). `main.cpp` has no libcamera code; `server_sim` is it built with `REMOTE_CAMERA_SIM`. `Main` starts the three servers, then a supervisor thread (Closed → retry every 3 s; Open; Lost → stop, deliver held frames, close, back to Closed); warm-up runs on every open; `PendingFrames::reset()` takes the new buffers. `STATUS` gains a first line `Camera: open / none (<reason>) / lost, …`. Camera messages: `ERROR: No camera: <reason>; trying again every 3 s` (pushed once per distinct reason), `INFO: Camera opened: <description>; N startup frame(s) discarded`, `ERROR: Camera lost: …`, `INFO: Camera released; …`; captures refused with `no camera (<reason>)` or `the camera was lost`. **Added beyond the task list (servers.h):** `MessageServer::setGreeting()`: a new message client is sent the current "No camera" error straight away, so a client that connects after the one push still learns of it without `STATUS` (this is the v0 form of protocol.md §5.3's "camera state sent first"); `PendingFrames::reset()`. **Found:** today's control protocol has no framing, so two commands arriving in one read are rejected as malformed (test_sim pauses between commands; stage 8 fixes it). pi_checks check 6.2 needs frames bigger than the socket buffers (true on the Pi; pass `--sim-frame-bytes 18580480` to `server_sim`). `capture_example.cpp` / `test_capture` untouched. **Pi check:** `./run_pi_checks.sh` with the camera attached (stage 7 check 2 = stages 4–6 as before); then power down, unplug the ribbon, power up and run `python3 server/tests/pi_checks.py --stage 7` (check 1). **After the user said removal checks can't be done:** (1) libcamera's source shows that after a disconnect `Camera::stop()` does nothing (the camera has already left the running state), so requests still queued never complete. The server waited for them, so it would have stayed in Lost forever: camera never released or reopened, every capture refused. Fixed: after stopping a lost camera, `Main::cameraLost` writes off every frame still Capturing (`PendingFrames::discardCapturing`, unit-tested) and reports each as `ERROR: Frame for image ID N was lost with the camera`. `LibcameraBackend` ignores completions once `stop()` has returned. The `CameraBackend::stop()` contract now says so. (2) `SimBackend` now behaves like libcamera on a disconnect (queued buffers never come back); `test_sim.py`'s disconnect test has a frame in the camera at the disconnect, and fails against a build without the fix. (3) The Pi check no longer needs unplugging: new `tests/camera_cycle_check.cpp` (CMake target `camera_cycle_check`, Pi only; also in `server_compile_check`) opens and closes the real camera repeatedly, and `pi_checks.py` stage 7 now starts the server while `rpicam-hello`/`libcamera-hello` holds the camera, then releases it. `run_pi_checks.sh` builds `camera_cycle_check`. Results in WSL: `server_tests` 29/29; `test_sim.py` 4/4 in three runs; `pi_checks.py` stages 4-6 against `server_sim` pass, stage 7 against `server_sim --sim-fail-opens 10` 4/4 (7.1 skipped: it needs the real camera). Not handled, by the user's decision: a camera that stops returning frames without disconnecting (no time limit on frames in the camera). **After review:** each `TCPServer` has a name, given at construction (default `"Unnamed"`); the three servers are `Control`, `Message` and `Data`. Server log lines start `<name> server:`, and give the port only where it matters (`Control server: listening on port 10001`, and bind/listen failures, which still say `retrying`). New `docs/logging_updates.md`: a plan, not scheduled, for routing libcamera's and the server's other messages through one log format. |
| 8 | done (approved by user) | passed: `run_all_tests.sh` on the Pi (server tests, every Pi check for stages 4–8 including 7.3, and the end-to-end suite) | Builds in WSL (`server_compile_check`, `server_tests`, `server_sim`). `server_tests` 51/51, five runs in a row (new `tests/test_protocol.cpp` checks every protocol.md §8 vector both ways; control, message and data tests rewritten for the handshake, framing and acks). `test_sim.py` 7/7 with the full 60 s fuzz (now also: event order and a second listener, protocol errors, command framing; the fuzz sends valid Hellos followed by random commands as well as raw bytes). `test_sim_api.py` (pytest, `py -3.13 -m pytest server/tests/test_sim_api.py` from Windows; starts `server_sim` in WSL, which shares localhost) passes 3 runs in a row: `ControlClient`, `DataClient` and a separate `MessageClient` from `client_api`, 10 frames captured and received, every reply and CAPTURED/DELIVERED event seen, in order. No protocol.md problems found; `client_api/` and protocol.md unchanged. `pi_checks.py` stages 4, 5, 6, 8 pass against `server_sim --sim-frame-bytes 18580480` with 2 and with 4 buffers; stage 7 passes with `--sim-fail-opens 10`. **Code:** new `server/protocol.h` (constants, enums, packed structs with size asserts, `encodeHello`, `encodeMessage`, UTF-8-safe truncation); `serialisation.h` deleted; `constants.h` keeps only the ports. `TCPServer` runs the handshake for every port (non-blocking, up to 15 bytes, 5 s timeout); newest-wins and message-client replacement happen only after a valid Hello. `ControlServer` accumulates bytes and handles every complete command; each gets one reply through a response callback with `client_id`/`request_id`/`image_id`/`frame_seq`. `FrameSendServer` waits for each frame's `DataAck` before releasing it. `MessageServer` broadcasts encoded messages and greets each new client with the camera's state. `Main` keeps a `FrameRecord` per buffer for the header, sends frame and camera events, and holds a frame's events until its CAPTURE reply has gone out (§4.4). `Frame.attempt` counts resends. Camera backends report gain and the stream format. **Not as the acceptance list says:** "an ack before the frame is complete is a protocol error" can't be done without reading the socket while writing, which the no-chunks decision rules out (protocol.md §6.3 already says the server doesn't read during a write). What is tested instead: an ack with no frame waiting, an extra ack (caught at the next idle check: the frame is released and reported delivered, then the connection is closed), and an ack with the wrong magic (the frame is not released and goes to the next client). **Choices beyond the task list:** the v1 raw-socket client is one shared stdlib module, `server/tests/wire.py`, used by `test_sim.py` and `pi_checks.py`; handshake failures (wrong magic, version or role) are logged and pushed as ERROR messages, while handshake timeouts and closes are only logged; failed frames are sent to the data client as a header with no body and their status (CAMERA_ERROR, or CANCELLED for frames lost with the camera), and need an ack like any frame; `STATUS` gain always has a decimal point ("2.0"). **Test fix:** four tests read a problem string written by the server thread without a lock; `loopback.h` gained `ReportedProblems`, which waits for the report (one test failed intermittently before). **For stage 9 on the Pi:** check 8.3 prints the camera's width, height, stride, fourcc and modifier, to confirm the expected RG12 + CSI-2 packed values; its exposure tolerance (±200 µs) and gain tolerance (±0.1) are guesses for the sensor's rounding. From this stage on, the `client/` programs no longer work with the server. **After stage 8, at the user's request:** an end-to-end suite in the root `tests/` (`conftest.py`, `test_end_to_end.py`; pytest, `client_api` against the server, a new server process per test on ports 10101–10103): status, `RemoteCamera` capture and receive, frames carry their exposure and gain, bad settings refused by the API, a listen-only `MessageClient` sees each reply then CAPTURED then DELIVERED, frames held with no data client, captures refused when every buffer is held then all delivered, the same `image_id` twice, 50 captures with nothing lost, and clients reconnecting by themselves after a server restart. 10/10 pass on the PC against `server_sim` (18 MB frames); not yet run on the Pi. New root scripts: `run_end_to_end_tests.sh` (checks for Python 3.11+, numpy and pytest, builds the server, runs the suite) and `run_all_tests.sh` (server tests, Pi checks, end-to-end tests, in turn; reports which failed). `server/tests/test_sim_api.py` was then deleted at the user's request: the suite covers everything it checked (the same three clients and ordering checks in `test_message_client_sees_each_reply_then_its_frame_events`, and the 10- and 50-frame capture tests). **Found:** two `ControlClient`s on one server keep replacing each other (newest wins, and each reconnects); added to stage 9 as a decision for the user. **First Pi run (`run_all_tests.sh`):** `server_tests` 51/51; `pi_checks.py` 26 of 28: every stage 4–6 check, 7.1, 7.2, 8.1 and 8.2 pass. 8.3 failed: the frame after `SET_EXPOSURE`/`SET_GAIN` was taken with the old values (about 10000 µs, gain 2.0). That is libcamera behaviour, not a fault: the imx477's exposure and gain take 2 frames to change. At the user's decision the server is unchanged (it reports each frame's actual values and the client decides whether to use it); protocol.md §6 and the rule in §2 now say so, and 8.3 and `test_frames_carry_the_settings_they_were_taken_with` capture up to 2 extra frames until one has the new values. 7.3 failed: the camera wasn't opened within 30 s after `rpicam-hello` was stopped. With 7.3 now reporting the server's latest camera news, the second run showed every retry opening the camera but failing warm-up ("no normal frame from the camera"). Likely cause, not yet confirmed on the Pi: the backend started its libcamera `CameraManager` once, at the first attempt, while `rpicam-hello` was streaming, and the Raspberry Pi pipeline sets the sensor up when the manager starts; 7.1 and a fresh server, which start the manager with the camera idle, both work. Fix: `LibcameraBackend` now creates a new `CameraManager` in every `open()` and destroys it in `close()`, so each retry starts from scratch like a new process. That first version crashed the server on a failed `acquire()` (check "7 start": "the message connection was closed"): `open()`'s local list of cameras still referred to the camera when `close()` destroyed the manager. The list is now dropped before anything can fail. The end-to-end tests didn't run: the Pi needs numpy and pytest. Once installed, 7 of the end-to-end tests failed on the Pi with `UnsupportedFormatError`: the camera's modifier is `0x0B00000000000001`, but protocol.md §6.1 (unverified until now) and `client_api/frame.py` had `0x0A00000000000001`. libcamera's `DRM_FORMAT_MOD_VENDOR_MIPI` is `0x0b`; `0x0a` is Amlogic's. Fixed in `frame.py`, protocol.md §6.1 and the §8 `ImageDataHeader` vector (its last byte, plus both protocol tests). On the PC the suite passed because `server_sim` sends 8-bit linear frames (modifier 0), so it never exercises the packed path. |
| 9 | done (approved by user) | passed: `run_all_tests.sh` on the Pi (server tests, every Pi check including 9.4, and the end-to-end and integration suites); manual checks 2 (`pi_loss_test.py` across two machines, network off for 30 s) and 3 (data client on a second machine takes over) not recorded | **Two control clients (task 3), decided by the user, then extended to the data port at the user's request:** newest still wins on the control and data ports, and the replaced client stops for good instead of reconnecting. The server (`SingleClientServer`) writes a 13-byte `Goodbye` (`"RBYE"`, reason `REPLACED`, the new client's `client_id`) on the old socket before closing it, unless the new client has the same `client_id` (a reconnect); on the data port it falls between frames, as each frame is written whole first, and a frame the old client hadn't acknowledged is resent to the new one, so both may hold a copy; protocol.md §2, §3.3, §3.5, §6.4, §8 and §10. `client_api`: `ControlClient` closes both its sockets on a `Goodbye`, and from then on commands, and any still waiting, raise the new `ReplacedError` (a `NotConnectedError`); `DataClient` tells a `Goodbye` from a frame header by its magic, stops, still hands out the frames it already has, then `wait_for_frame` raises `ReplacedError`; both have `.replaced`, and their CLOSED events name the new client. Tests: `server_tests` 53 (a `Goodbye` vector; a replaced control or data client gets one; same `client_id` gets none), `client_api` 76 (vector; control and data takeover against the fake server, which now sends `Goodbye` on both ports, between frames), end-to-end `test_a_second_control_program_takes_over_and_the_first_stops` and `test_a_second_data_program_takes_over_and_the_first_stops`. **Integration tests (task 1):** `tests/test_integration.py`, 6 tests, with the data client always `tests/receiver.py` in its own process and connections cut through `tests/proxy.py`: the loss test (1000 captures, `--loss-captures N` to change, a random socket cut every 0.2–1 s; every accepted frame arrives exactly once and whole, extra frames only from captures whose reply was lost, every buffer free at the end); a new data client replacing a stalled one; frames flowing while the control client is away; a slow receiver holding frames back until captures are refused, nothing lost; Ctrl-C draining then exiting; Ctrl-C twice with no data client logging the image IDs left. Against `server_sim` each frame's bytes are checked too (its pattern, with the image_id in the first 8 bytes). The other §6 rows were already covered: kill mid-frame, unacknowledged resend, buffers full, extra ack, two commands in one send, wrong version, no camera then a camera, camera disconnect, callback throws and fuzzing by `server_tests`, `test_sim.py` and the Pi checks; a stopped reader's send timeout by `frame_server_drops_client_that_stops_reading`. Found and fixed: `ControlClient.wait_connected()` returned False before its timeout if one socket dropped again while it waited for the other; it now waits until both are up at once. **Loss-test script (task 2):** `tests/pi_loss_test.py`, `receive` on the data machine, `capture --count 1000` on the control machine (each side also drops its own connections at random), then `check accepted.jsonl received.jsonl`; tried on the PC against `server_sim` with 100 captures: PASS. **Pi checks:** stage 9 check 4 (Ctrl-C with frames outstanding drains, then exits) is `9.4` in `pi_checks.py`; passes against `server_sim`. Results on the PC: `server_tests` 53/53, `client_api` 76/76, `tests/` 18/18 (12 end-to-end + 6 integration; the integration file 3 runs in a row), `test_sim.py` 7/7, `pi_checks.py` stages 4, 5, 6, 8 and 9 against `server_sim`. On the Pi the loss test moves 18 GB through a Python proxy, so expect it to take several minutes; `bash run_end_to_end_tests.sh --loss-captures 200` runs a shorter one. **After the first Pi run:** `test_a_new_data_client_takes_over_from_a_stalled_one` failed on the Pi: it allowed 8 s, but with 18.5 MB frames the single write to the stalled connection blocks until the send timeouts give up (measured 10.2–15.5 s in WSL with `--sim-frame-bytes 18580480`; the small default sim frames fit in the socket buffers, which is why it passed on the PC). The test now allows 30 s (`STALLED_HANDOVER_TIMEOUT`), and improvements §6's row says the takeover waits for that timeout. The `--loss-captures` default went from 1000 to 100 at the user's request (1000 took most of a 10-minute run on the Pi). |
| 10 | done (approved by user) | n/a (PC only) | `client_api/qt.py`: `MessageSignals` (for a `MessageClient` or `ControlClient`: `message`, `connection`, `listener_error`), `DataSignals` (`frame`, `frame_failed`, `connection`, `listener_error`) and `CameraSignals` (`.control` and `.data`, for a `RemoteCamera`). Each event is emitted through a queued connection, so handlers run on the thread the adapter was created on (the GUI thread). **Beyond the task list:** for frames the dispatcher waits until the GUI thread has emitted each one, so a busy GUI holds frames back at the server through `queue_size` instead of piling them up in Qt's event queue; because of that, programs close through the adapter (`signals.close()`, which releases a waiting dispatcher, then closes the client) rather than the client directly. `client_api/tests/test_qt.py`: 7 tests (frame, failed frame, message and connection, control replies, busy GUI holds frames back, close while a frame waits, `CameraSignals`), run offscreen with `QCoreApplication`; skipped via `pytest.importorskip` without PySide6. 7/7 three runs in a row with PySide6 6.10.1; whole `client_api` suite 83/83. With frames relayed without the wait (throwaway change), the busy-GUI test fails. |
| 11 | done on the PC, awaiting Pi check | not run | `server/tests/pi_checks.py`: checks grouped by what they check: `lifecycle` (was stage 4), `connections` (5), `buffers` (6), `camera` (7), `protocol` (8), `drain` (9). `--stage N` is now `--group NAME` (default `all`, order from the `GROUPS` table); check names are `<group> <n>` (for example `camera 3`); runner functions are `run_<group>`; log files are `/tmp/pi_check_<group>.log` (`pi_check_lifecycle_run1..3.log`, `pi_check_camera_cycles.log`, `pi_check_camera_holder.log`); the docstring lists the checks by group. Stage numbers also removed from `run_pi_checks.sh` (its example is now `--group camera`), `camera_cycle_check.cpp`, `test_sim.py`, protocol.md's opening paragraph and logging_updates.md; logging_updates.md now names `Main::publish()` and the v1 `status` field, which is how the finished server logs and pushes. Nothing was left "until stage N" in code. §2's Pi-check rule now says to add checks to a group. Acceptance grep finds nothing. On the PC: `server_tests` 53/53, `test_sim.py` 7/7, `client_api` 83/83, `tests/` 18/18; every Pi-check group passes against `server_sim` (lifecycle, connections, buffers, protocol and drain with `--sim-frame-bytes 18580480`; camera with `--sim-fail-opens 10`, its check 1 skipped as it needs the real camera). |
| Preview step 1 (settling, [preview_plan.md](preview_plan.md) §5.3) | done on the PC, awaiting Pi check | first run failed (protocol 3, settling 1–3, two end-to-end settings tests): 2 throwaway frames weren't enough; fixed, rerun pending | **Server:** `PendingFrames` has a Waiting state (accepted captures with no buffer yet, always at the back, bound oldest first) and a lent set (buffers lent to throwaway frames); admission is "free + lent > waiting", so a lent buffer counts as available and a refusal still means only that the network hasn't freed a buffer. `Main::pump()` sends what can go next, in order: throwaway frames, then waiting captures; it runs on a settings change, a capture, a delivered frame and a returned throwaway frame, under a new `settleMutex` (order: `cameraMutex`, `settleMutex`, `eventOrderMutex`). `cameraUsable` is cleared under that mutex before the camera is stopped, so nothing is queued while it stops or closes; waiting captures are then failed (CANCELLED) as buffers free up, so they are still delivered. Warm-up now uses one settings snapshot, and its frames count towards settling. Lent buffers are reclaimed after `stop()` when the camera is lost (after a disconnect they never come back). Each settle is logged ("Settling: 2 throwaway frame(s) ..."), not pushed as a message. **STATUS** gains `settling` and `waiting` at the end (protocol.md §4.5; not discussed with the user, added so the tests can see settling). **protocol.md:** new §6.5; §4.4 replies and §6.1's note on header settings updated. **server_sim:** `--sim-settings-delay` (default 2): frame N runs at the settings of the request queued 2 frames before it. `test_sim.py`'s disconnect test now disconnects after frame 5, since the exposure change before it adds 2 throwaway frames. **Tests:** `server_tests` 58/58 (5 new `PendingFrames` tests; the random test also lends, reserves and binds, and checks every waiting capture has a buffer to come). `test_sim.py` 7/7. `tests/` 21/21 with `--sim-frame-bytes 18580480`: the settings test now expects the new values on the first frame (no extra frames), plus capture-while-settling, every-buffer-held and same-value tests. Pi checks: new group `settling` (4 checks); protocol 3 now expects the new values on the first frame. Every group passed against the stand-in (`server_sim`, 2 and 4 buffers, 18.5 MB frames for the data groups), never on the Pi. With `--sim-settings-delay 3` the settling checks fail, as they should. **Not done:** `client_api` tests not rerun (nothing in `client_api` changed). **For the Pi:** `bash run_all_tests.sh`; settling checks 2 and 4 rely on a 300 ms exposure keeping the throwaway frames in the camera while STATUS is read. **After the first Pi run:** captures straight after a change still had the previous settings. libcamera's Pi pipeline passes a request's settings on when the request is matched to the oldest raw frame waiting in its own queue, so how many requests a change takes varies. Settling now takes throwaway frames until one shows the new settings applied, from `controls::rpi::ControlListSequence` (`FrameInfo::settingsFrom`, read only when the headers have it: `LIBCAMERA_HAS_RPI_VENDOR_CONTROLS_CONTROL_LIST_SEQUENCE`; the WSL headers don't, so that line has only been compiled on the Pi), never by comparing exposure and gain values, which the sensor rounds (`server/settle_check.h`, 4 new tests in `server_tests`). A frame without the report: an ERROR message saying the settings can't be confirmed, and captures go ahead. At most 8 per change (`MAX_SETTLE_FRAMES`), then an ERROR message and captures go ahead. Warm-up frames count if one shows the settings applied. `server_sim` reports which request each frame's settings came from (`--sim-no-settings-report` turns it off); `--sim-disconnect-after N` (frames) became `--sim-disconnect-after-image ID`, since the frame count before a capture is no longer fixed. PC: `server_tests` 62/62; `test_sim.py` 7/7; `tests/` 21/21; every Pi-check group against `server_sim`, also with settings delays of 4–5 frames and 4 buffers; with a 12-frame delay, or without the settings report, settling checks fail and the server reports the error, as they should. |

---

## 6. Stages

Each stage lists:
- **Read:** the documents and sections to read first.
- **Touch:** the files and folders it may change.
- **Tasks:** what to do.
- **Acceptance:** the automated checks on the PC.
- **Pi check:** the manual checks the user runs on the Pi.

### Stage 1: Write the v1 protocol specification

This is a document-only stage. Stage 2 and stage 8 both implement from what it produces.

- **Read:** improvements §3.2–3.5 (all the v1 parts), client_plan §4.
- **Touch:** new `docs/protocol.md`.
- **Tasks:** write protocol.md, the byte-exact v1 specification:
  - **Every struct with byte offsets and sizes**, plus the matching Python `struct` format string and the C++ `sizeof` value: `Hello`, `ControlHeader` and the payload for each command type, `MessageHeader`, `ImageDataHeader`, `DataAck`.
  - **Constants:** magic numbers as bytes and as little-endian `uint32` values; enum values (roles, command types, message status, frame status); the protocol version.
  - **Connection sequences on each socket:** handshake, the normal exchange, and what ends a connection (improvements §3.2).
  - **The data socket as a state table:** what the server sends, what the client must answer, and what counts as a protocol error.
  - **Limits:** maximum control payload, message length and messages queued for a connected client.
  - **Test vectors:** at least one hex dump per struct, which the server and API tests both check against.
- **Acceptance:** the user reviews and approves protocol.md. Nothing to build.

### Stage 2: Core client API

- **Read:** client_plan.md (all), protocol.md, improvements §4.
- **Touch:** `client_api/`, and `docs/protocol.md` only to correct mistakes found while implementing it. Each correction is listed in the handoff notes.
- **Tasks:** client_plan §5 phase 1:
  - **Modules:** `protocol.py`, `transport.py`, `events.py`, `frame.py` (geometry from the header, correct stride), `messages.py`, `control.py`, `data.py`, `camera.py`, `__init__.py`.
  - **`tests/fake_server.py`:** speaks v1 as protocol.md specifies, including hold-until-acked and resend. It can be told to drop a connection partway through a frame, send a frame twice, report a failed frame, or reject a capture.
- **Acceptance:** `py -3.13 -m pytest client_api/tests` passes, covering:
  - the protocol.md test vectors, both encoding and decoding;
  - frame unpacking, including a row width that's a multiple of 32 bytes;
  - the handshake, including a wrong version being rejected;
  - command replies matched by `client_id` and `request_id`, replies for another control client ignored, and `CommandError` on an ERROR reply;
  - several `MessageClient`s and a `ControlClient` connected at once all receive every message, in the same order;
  - frames received through `on_frame` and through `wait_for_frame`, in order;
  - each acknowledgement sent only after the frame is on the queue;
  - a duplicate frame (same `frame_seq`) acknowledged and skipped, while two frames with the same `image_id` are both kept;
  - a drop partway through a frame, then a reconnect: the frame is received exactly once;
  - a full queue stops reading and acknowledging, and nothing is lost when it drains;
  - the dispatcher survives a listener that raises;
  - no thread left running after `close()`;
  - the loss test against the fake server: 1000 captures with random drops, every capture (by `frame_seq`) received exactly once, including captures that reuse an `image_id`.

### Stage 3: Server groundwork

The goal is to make the later server stages checkable on the PC, without changing any behaviour.

- **Read:** server_design.md (all); improvements.md §1; `server/CMakeLists.txt`, `server/main.cpp`, `server/servers.h`.
- **Touch:** `server/CMakeLists.txt`, `server/servers.h`, `server/main.cpp` (moving code only), new `server/tests/`.
- **Tasks:**
  1. **`server_compile_check` target:** an object library that compiles `main.cpp` and `rc_utils.cpp` without linking. It works with the WSL fallback headers as well as on the Pi. The existing `server` target is unchanged.
  2. **Move the libcamera-free classes into `servers.h`.** `SendServer<T>` and `MessageServer` move out of `main.cpp` unchanged. `DataServer` stays where it is, because it uses libcamera.
  3. **`server_tests` target:** links only `servers.h` and `rc_utils.cpp`, with no libcamera. It holds a minimal test runner: a `main()` with simple check macros and a non-zero exit on failure, so no new library is needed. Its first tests: `ControlServer` decodes each of the four commands, and `MessageServer` delivers a string. Tests listen on ephemeral ports and connect to themselves over loopback.
- **Acceptance:** `server_compile_check` and `server_tests` build in WSL, and `server_tests` passes.
- **Pi check:** the server builds and runs as before, and `client/simple_gui.py` can still connect, capture and show an image.

### Stage 4: Stop the crashes

- **Read:** improvements §1 (principle 14), §3.1, §3.5 ("No exception escapes a thread"), §5 step 1.
- **Touch:** `server/main.cpp`, `server/servers.h`, `server/rc_utils.*`, `server/tests/`.
- **Tasks:**
  1. **SIGPIPE:** `signal(SIGPIPE, SIG_IGN)` in `main()`, plus `MSG_NOSIGNAL` in `write_all*`, which means using `send` instead of `write`.
  2. **`SO_REUSEADDR`** on every listening socket.
  3. **Retry `bind`/`listen`:** retry every 2 s with a log line, instead of the thread returning.
  4. **Block signals before any thread starts.** Block `SIGINT` and `SIGTERM` before `Main` is constructed, so every thread inherits the mask, and `sigwait` on both. Today `SIGINT` is blocked only after the threads have started.
  5. **Shutdown order:** `~Main` calls `camera->stop()` *before* deleting the servers.
  6. **Catch everything in every thread loop and callback.** `try`/`catch (...)` around each server thread's body, which logs, waits briefly and restarts the loop. Also around each `ControlServer` callback, where a failure becomes an error reply, and around `requestCallback`.
  7. **Fix the virtual call in the destructor.** Make `TCPServer`'s destructor virtual, and stop it calling a virtual `stop()`. Each class that has its own `stop()` calls it from its own destructor.
- **Acceptance:** builds in WSL. New `server_tests`:
  - a client disconnects while `MessageServer` is writing, and the process survives;
  - two servers are started on the same port one after the other, and the second binds;
  - a `ControlServer` callback throws, and the client gets an error reply.
- **Pi check:**
  1. Kill the message client mid-session, then reconnect. The server is still running. (The reconnect itself may still fail until stage 5; it must not crash.)
  2. Restart the server straight after stopping it. It binds, perhaps after a retry.
  3. `kill -TERM <pid>` and Ctrl-C both give a clean shutdown, and the next run starts normally.

### Stage 5: Connection lifecycle

- **Read:** improvements §3.1 (keepalive, send timeout, `TCP_NODELAY`), §3.2 (all).
- **Touch:** `server/servers.h`, `server/main.cpp` (`DataServer`'s send loop only), `server/rc_utils.*`, `server/tests/`.
- **Tasks:**
  1. **Socket options** on each accepted socket: keepalive (5/2/3), `SO_SNDTIMEO` 5 s, and `TCP_NODELAY` on the control and message sockets.
  2. **`SendServer` waits with `poll`:** a single `poll` on the client fd plus an `eventfd`, replacing the condition variable. The queue is locked for both push and take.
  3. **Write errors end the connection,** and the server goes back to waiting for a client. They are never swallowed.
  4. **On the message port, readable means closed.** For now `DataServer` treats it the same way; acknowledgements arrive in stage 8.
  5. **Newest client wins on the control and data ports.** `poll` also watches the listening fd, and a new client replaces the old one. This lives in `TCPServer` as a helper that `mainLoop`s use.
  8. **Several clients on the message port.** `MessageServer` keeps a list of up to 8 clients and sends every message to all of them, each with its own queue capped at 1000 messages; a client over the cap, or whose write fails or times out, is dropped without affecting the others. A 9th connection closes the oldest. (Replacing a connection with the same `client_id` needs the handshake, so it comes in stage 8.)
  6. **Thread-safe connection state.** `connected_` and `client_fd_` become atomic. Only the worker thread touches its fd. `errorMessageCallback_` is removed.
- **Acceptance:** builds in WSL. New `server_tests` for each of the following:
  - a client closes, and the server accepts the next client;
  - a second client replaces the first, on the control and data ports;
  - on the message port, three clients all receive every message in the same order; a stalled one is dropped while the others carry on; a 9th connection closes the oldest;
  - a client that stops reading is dropped after the send timeout, and the worker thread is not stuck;
  - `stop()` returns within 1 s with no client connected;
  - messages pushed from several threads are all delivered.
- **Pi check:**
  1. Disconnect and reconnect each of the three `client/` sockets. Each port takes a new client.
  2. Connect a second listener to the message port (for example `nc <pi> 10002 | xxd`) while the `client/` GUI is running. Both receive the messages.
  3. Kill the `client/` GUI while a frame is being sent, restart it, and capture again. It works.
  4. Turn the client machine's network off for 30 s, then back on. The server logs the disconnects within about 15 s, and the client can reconnect.

### Stage 6: Request pool, hold and resend

- **Read:** improvements §1 (principle 1 and the framebuffer constraint), §3.3 (all), §5 step 3.
- **Touch:** `server/main.cpp`, `server/servers.h`, new `server/pending_frames.h` (or similar), `server/tests/`.
- **Tasks:**
  1. **Keep the frame bookkeeping free of libcamera** (principle 7). Put it in a class such as `PendingFrames<Handle>`. It owns the FIFO of `{handle, image_id, state}` and the free list, under one mutex, and has the operations from the table in improvements §3.3: take a free handle, mark ready, front to in flight, release the front, reset in flight on disconnect. `Main` uses `libcamera::Request*` as the handle; the tests use plain ints.
  2. **A pool of requests, created once.** In `Main`, one `Request` per framebuffer at startup, reused with `reuse(ReuseBuffers)`. Each frame's `image_id` and `frame_seq` are stored in the pending list, not in the request's cookie. `bufferIndex` and `bufferIndexMutex` are removed.
  3. **Send one frame at a time.** `DataServer` sends the front frame when it's `Ready` and a client is connected. "Delivered" means **fully written** until stage 8. On disconnect, the in-flight frame goes back to `Ready` and is resent from its header.
  4. **Captures allowed with no data client connected,** with the reply text from improvements §3.3. Captures are refused when the pool is empty.
  5. **`STATUS` reports:** capturing / ready / in flight / free counts, and whether a data client is connected.
  6. **Draining shutdown:** the first signal stops captures and waits for the pending list to empty. A second signal forces the exit and logs the IDs of frames not delivered.
  7. **Report cancelled or failed frames** as a text message. Their request still goes back to the pool.
- **Acceptance:** builds in WSL. `server_tests` for `PendingFrames`:
  - frames come out in FIFO order;
  - refused when full;
  - in flight goes back to ready on disconnect;
  - release returns the handle to the free list;
  - no handle is ever lost or duplicated over 10,000 random operations.
- **Pi check:**
  1. Capture 3 frames (fewer if the camera has fewer buffers; the Pi's has 2) with the data client disconnected, then connect it. All arrive, in order.
  2. Kill the data client partway through a frame, then reconnect. That frame arrives again, complete.
  3. Capture until refused. The refusal message appears, and after reconnecting everything arrives and `STATUS` shows the pool full again.
  4. 200 captures in a row, with no leak: `STATUS` returns to all buffers free.

### Stage 7: Camera resilience and simulated camera

- **Read:** improvements §3.5 (all), §5 step 6, server_design principle 7.
- **Touch:** `server/main.cpp`, new `server/camera_backend.h`, `server/libcamera_backend.*`, `server/sim_backend.*`, `server/CMakeLists.txt`, `server/tests/`.
- **Tasks:**
  1. **A narrow camera interface.** Put `Main`'s camera access behind an interface: open, configure, a fixed set of buffers with their planes, queue, a completion callback, a disconnect callback, stop, release. `LibcameraBackend` implements it using today's code. **`SimBackend`** produces synthetic frames (a known pattern that includes the `image_id`, after the exposure time) and can be told to fail at open, fail a frame, or disconnect, through command-line options.
  2. **`server_sim` target:** the real server with `SimBackend`. It builds and runs in WSL, so the whole server can be tested on the PC from now on.
  3. **Network first.** The network servers start before the camera. If the camera can't be opened, the server goes to the "no camera" state, retries every few seconds, and refuses captures with the reason.
  4. **Every libcamera call checked,** and each failure pushed straight away as text on the message socket. A repeated identical failure is pushed only once.
  5. **`disconnected` handled:** frames still in the camera are written off and reported (libcamera never returns them after a disconnect); frames already `Ready` are still delivered; the camera is released only after that.
  6. **No unchecked calls.** Remove unchecked `.value()` and `.at()` on paths a client or the camera can reach.
- **Acceptance:**
  - `server_compile_check`, `server_tests` and `server_sim` build in WSL.
  - A Python test, `server/tests/test_sim.py` (standard library only, protocol as of stage 6), runs against `server_sim`: start with "no camera", then the camera appears; a frame failure; a disconnect mid-run; captures refused with a reason; errors pushed without any `STATUS` sent.
  - `server_sim` survives one minute of random bytes on all three ports.
- **Pi check:**
  Nothing is unplugged: the camera stays attached for every check (the user can't do removal checks).
  1. `camera_cycle_check` opens and closes the real camera 5 times in one process, the way the server reopens a lost camera: every buffer comes back exactly once, also when stopped with all of them queued; nothing comes back after `stop()`; nothing is left open or mapped after each close.
  2. Another program (`rpicam-hello` or `libcamera-hello`) holds the camera while the server starts: the server stays up, the error arrives on the message socket without any `STATUS`, captures are refused with the reason. Then that program is stopped: the server opens the camera by itself and a capture arrives.
  3. A normal capture session with `client/` works exactly as after stage 6.
  A camera actually being lost while running (`Camera::disconnected`) can't be triggered on the Pi; it is covered by `test_sim.py`, whose simulated camera behaves as libcamera does on a disconnect.
- **pi_checks.py:** checks 1 and 2 are automated (stage 7 is part of `all`). From this stage, run the script against `server_sim` instead of a hand-made stand-in.

### Stage 8: Server speaks v1

- **Read:** protocol.md (this is the specification; improvements §3.4 is only background), improvements §5 step 4, the stage 2 handoff notes, and the public API in `client_api/`.
- **Touch:** `server/` only.
- **Tasks:** implement protocol.md on the server:
  - the handshake on all ports, with newest-wins and message-client replacement happening only after a valid `Hello` (protocol.md §3.3);
  - framed control messages with an accumulating read buffer and length limits;
  - framed messages, broadcast to every message client, discarded while none is connected, with the current camera state sent first to each new one;
  - INFO progress messages for each frame;
  - the v1 data header, filled from the request (including gain and geometry from the stream configuration);
  - `DataAck` read on the data socket, with the switch to releasing a frame on **acknowledgement**;
  - protocol errors close the connection, and the in-flight frame is resent.

  The old protocol is dropped.
- **Acceptance:**
  - `server_tests` check the test vectors in protocol.md.
  - `server/tests/test_sim.py` is moved to v1 and still passes. It speaks raw sockets, so it can send things the API never would.
  - A short smoke test, `server/tests/test_sim_api.py` (since replaced by the end-to-end suite in `tests/`), uses `client_api` against `server_sim`: connect a `ControlClient`, a `DataClient` and a separate `MessageClient`, capture 10 frames, receive all 10, and check the `MessageClient` saw the replies and frame events too. If this fails because protocol.md is wrong or ambiguous, stop and report it rather than changing `client_api/` or protocol.md.
  - New sim tests: an ack before the frame is complete is a protocol error; an extra ack is a protocol error; a wrong version is rejected; two control frames in one `send()`, and one frame sent byte by byte, are both handled.
- **Pi check:** postponed to stage 9. From this stage on, the `client/` programs no longer work with the server.
- **pi_checks.py:** the old protocol is dropped, so **move the whole script to v1** in this stage (handshake, framed control and messages, v1 data header, sending a `DataAck` after each frame), keeping every stage 4–7 check. Use raw sockets and the standard library, as now, not `client_api`. Add checks for this stage's behaviour that need the real server: acknowledgements release buffers, an unacknowledged frame is resent after a reconnect. It must pass in full against `server_sim` before handing over.

### Stage 9: Integration

- **Read:** improvements §6 (all), the stage 8 and stage 2 handoff notes.
- **Touch:** `tests/` (the end-to-end suite, which already exists: extend it rather than starting another), `server/tests/`. A bug found here is fixed in the owning code (`server/` or `client_api/`) and noted in §5.
- **Tasks:**
  1. **Integration tests, added to `tests/`:** `client_api` against the server, covering every row of improvements §6 that can be simulated, run on the PC against `server_sim` and on the Pi against the real server. The data client and control client run as **separate processes**.
  2. **A loss-test script for the Pi:** `tests/pi_loss_test.py`, for the user to run against the real server.
  3. **Decide, with the user, what happens when two control clients run at once.** Each `ControlClient` reconnects automatically, and the control port's newest client replaces the old one, so two control programs keep replacing each other for as long as both run (found while writing the end-to-end tests; `test_remote_camera_captures_and_receives_frames` avoids it by having one control client). Options include refusing a second control client instead of replacing the first, or having `client_api` stop reconnecting after being replaced; improvements §7 covers several controllers.
- **Acceptance:** all integration tests pass on the PC, including the 1000-capture loss test with random reconnects.
- **Pi check:**
  1. The loss-test script on the real camera, with the control client and data client on **different machines**.
  2. Turn the network off for 30 s during a burst of captures.
  3. A data client on a second machine takes over the data port.
  4. Ctrl-C with frames outstanding: the server drains, then exits.
- **pi_checks.py:** add stage 9 check 4 (drain on Ctrl-C), and run the full script on the Pi as part of this stage's Pi check, since stage 8's was postponed to here. `./run_all_tests.sh` runs it together with the server tests and the end-to-end tests.

### Stage 10: Qt adapter

- **Read:** client_plan §2 and §4 (Events).
- **Touch:** `client_api/qt.py`, `client_api/tests/test_qt.py`.
- **Tasks:** a `QObject` that relays the API's events as Qt signals, so that handlers run on the GUI thread.
- **Acceptance:** `test_qt.py`, run with `QT_QPA_PLATFORM=offscreen` against the fake server: a frame and a message arrive as signals on the GUI thread. If PySide6 isn't installed, the test is skipped (`pytest.importorskip`) and the skip is reported.

### Stage 11: Clean-up: nothing depends on the plan's stages

- **Read:** this section, and the handoff notes of stages 4–10 for anything added "until stage N".
- **Touch:** `server/`, `client_api/`, `tests/`, the root `.sh` scripts, `docs/protocol.md`, `docs/logging_updates.md`. Not `docs/server_design.md` (the user's) and not `client/`. The planning documents (improvements.md, client_plan.md, execution.md) may keep their stage numbers: they are the record of the plan.
- **Tasks:** once every other stage is done, nothing that is used, run or read later may refer to the plan's stages:
  - **`server/tests/pi_checks.py`:** group the checks by what they check (for example `startup`, `connections`, `frames`, `camera`, `protocol`) instead of by stage. `--stage` becomes an option named after those groups, `run_stageN` functions and check names like `7.3` are renamed to match, and log files are named after the group, not `pi_check_stageN*.log`. The module docstring describes the checks by group.
  - **The root scripts** (`run_server_tests.sh`, `run_pi_checks.sh`, `run_end_to_end_tests.sh`, `run_all_tests.sh`): no stage numbers in their comments or arguments.
  - **Code, tests and comments** in `server/`, `client_api/` and `tests/`: no stage numbers in comments, docstrings, test names, option names or messages (today, for example, `camera_cycle_check.cpp` and `test_sim.py` mention stages). Anything left in place "until stage N" is either finished or removed.
  - **Lasting documents:** protocol.md (its opening paragraph names stages 2 and 8) and logging_updates.md say what is true of the finished system, without stage numbers.
- **Acceptance:** `grep -rniE "stage ?[0-9]|--stage|run_stage" server client_api tests *.sh docs/protocol.md docs/logging_updates.md` finds nothing (build folders aside); every test suite and the Pi checks still pass on the PC against `server_sim`.
- **Pi check:** `./run_all_tests.sh` on the Pi, using the renamed Pi-check groups.

---

## 7. Instructions template for an implementing agent

Fill in the `<…>` parts and give this to the agent for one stage:

```
You are implementing stage <ID> (<name>) of docs/execution.md in this repository.

1. Read docs/execution.md §2 (rules), §3 (environments), §4 (decisions) and the
   stage <ID> section.
2. Read everything that stage's "Read" line lists. docs/server_design.md principles
   apply throughout.
3. Read the handoff notes for earlier stages in docs/execution.md §5.
4. Change only the files that stage's "Touch" line allows. Never modify client/.
   Write only the code the stage asks for. Do not run any git commands.
   Follow the code layout and typing rules in §2.
5. Do the stage's tasks. Do not start any other stage's work. Note anything outside the scope
   in the handoff notes instead of doing it.
6. Server stages: update server/tests/pi_checks.py following the Pi checks rule in §2, and
   run it against a stand-in or server_sim in WSL. Any stage that changes server or client_api
   behaviour: update the end-to-end tests in tests/ and run them on the PC against server_sim.
   Run every automated check in the stage's Acceptance list and report the output.
   If a check cannot run in this environment, or the build fails for reasons outside
   the stage's code, say so and stop; do not work around it or mark it passed.
7. Update docs/execution.md §5 (status and handoff notes) and docs/protocol.md if
   anything on the wire changed.
8. Finish with: what changed, the acceptance results, and the Pi check list the user
   must now run (server stages).
```
