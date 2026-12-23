# Logging updates

A plan for making every line the server prints say where it came from, the way the three TCP servers now do (`Control server: listening on port 10001`). Not scheduled; nothing here has been done.

## 1. What the log looks like today

From a stage 6 Pi log, plus the current code:

```
[5:04:28.407599114] [2827]  INFO Camera camera_manager.cpp:340 libcamera v0.8.0+rpt20261104
[5:04:28.501691880] [2830]  INFO RPI vc4.cpp:445 Registered camera /base/soc/... to Unicam device /dev/media0 ...
Configuration was adjusted
Control server: listening on port 10001
Buffers: 0 capturing, 0 ready, 0 in flight, 2 free (of 2)
Data client: connected
Capture requested (no data client connected; frame will be held)
INFO: Camera opened: 4056 x 3040, SBGGR12_CSI2P, stride 6112, 2 buffers; 6 startup frame(s) discarded
Sending frame 1234 (image ID 601)
```

The problems:

1. **libcamera writes its own format**, to stderr: timestamp, thread id, level, its category, file and line.
2. **Most of the server's own lines have no source.** "Configuration was adjusted", "Sending frame …", "All frames delivered" and the camera messages don't say which part printed them.
3. **Every control reply is echoed to the log** (`ControlServer` prints each response). A `STATUS` reply spreads over several lines, none of which looks like a log line.
4. **Levels are inconsistent.** Some lines start with `INFO:` or `ERROR:`, because they are also pushed to message clients with those prefixes. The rest have no level, and errors go to stderr while everything else goes to stdout.
5. **Lines from different threads can interleave.** Only one call site uses `std::osyncstream`.
6. **When stdout is a file or a pipe, it's buffered in large blocks.** That happens in the Pi checks' logs, or under a service manager. If the process is killed, the last lines are lost.

## 2. The proposed format

One line per message, all to the same stream:

```
<Source>: <text>
```

For example:

```
Control server: client connected from 192.168.1.20:51234
Data server: sending frame 1234 (image ID 601)
Camera: opened: 4056 x 3040, SBGGR12_CSI2P, stride 6112, 2 buffers; 6 startup frame(s) discarded
Camera: configuration was adjusted
libcamera RPI: Registered camera /base/soc/... to Unicam device /dev/media0 ...
Server: SIGTERM received, exiting ...
```

Sources:

| Source | What it covers |
|---|---|
| `Control server`, `Message server`, `Data server` | the three TCP servers, as now (`TCPServer::getName()` plus " server"); the port is given in the text where it matters, e.g. `listening on port 10001` |
| `Camera` | the server's own camera code: `Main`'s supervisor and warm-up, `LibcameraBackend`, `SimBackend` |
| `libcamera <Category>` | libcamera's own messages, with its category (`Camera`, `RPI`, `IPAProxy`, …) |
| `Server` | startup, signals, shutdown and draining |

**Optional, for you to decide (§7):** a level word and a timestamp in front, e.g. `12:04:28.407 ERROR Camera: …`. Levels would be `DEBUG`, `INFO`, `WARN` and `ERROR`, matching libcamera's names.

## 3. A small logging module

A new header, `server/log.h`, with no libcamera code, so it builds in the tests:

```cpp
enum class LogLevel { Debug, Info, Warning, Error };

// One line per call: "<source>: <text>". Text with several lines is split, and each line gets the
// prefix. Thread-safe; each line is written whole and flushed.
void log(LogLevel level, std::string_view source, std::string_view text);
```

- **One mutex, one stream, a flush after every line.** That fixes interleaving and lost lines (§1, items 5 and 6). One stream means stdout or stderr for everything (§7).
- **`TCPServer` calls `log(level, name_, …)`** in place of its `std::cout` / `std::cerr` lines. Its output looks the same as now.
- **`Main::report()` stays: it logs and pushes.** The log line gets source `Camera` or `Server`, and its level comes from the `INFO` / `ERROR` it pushes. The pushed text doesn't change: the `INFO:` / `ERROR:` prefix is part of what message clients receive, and stage 8 replaces it with the v1 `status` field. So the log and the message port can word the same event slightly differently.

## 4. Sending libcamera's messages through it

libcamera has no callback for log messages, but it can be told to write to any `std::ostream`: `libcamera::logSetStream(std::ostream*, bool color)`. libcamera's source (`src/libcamera/base/log.cpp`) shows how it writes:

- each message is written as one complete line, `[time] [thread] LEVEL Category file:line text\n`, by a single `write()` followed by `flush()`;
- several libcamera threads write, with no lock around the stream.

So the plan is a small `std::streambuf` subclass, say `LibcameraLogBuffer`, passed to libcamera through an `std::ostream`:

1. Collect what's written, up to each newline, under a mutex. A `thread_local` partial line keeps two threads' messages from mixing if one ever arrives in pieces.
2. Split each line with a regular expression into level, category, file:line and text. A line that doesn't match is logged whole as `libcamera`, so nothing is dropped.
3. Call `log(level, "libcamera " + category, text)`. libcamera's timestamp and thread id are dropped. Its file:line is dropped too, or kept only at `DEBUG` (§7).

Details:

- **Install it at the top of `main()`,** before `LibcameraBackend` is created, since the camera manager logs as soon as it starts. Only the real-camera build does this; `server_sim` has no libcamera.
- **The ostream and buffer must outlive libcamera**, which logs during shutdown. Make them static, or call `logSetTarget(LoggingTargetNone)` after the backend has been destroyed.
- **Colour off:** pass `color = false`.
- **libcamera still decides which of its messages to produce.** `LIBCAMERA_LOG_LEVELS` keeps working: for example `LIBCAMERA_LOG_LEVELS=*:WARN` hides its `INFO` lines. A server option that calls `logSetLevel("*", …)` would do the same from the command line (optional, §7).
- **`LIBCAMERA_LOG_FILE` stops having an effect,** because `logSetStream()` replaces the file libcamera opened. That's only a change for anyone who sets it.
- **One case this doesn't cover:** if libcamera ever runs the Raspberry Pi IPA in a separate process, which it does when the module's signature can't be checked, that process's messages go to its own stderr unchanged. Your Pi logs show the IPA running in the server's own process, so this doesn't apply today.

The line parser is plain string code, so it can be unit-tested in `server_tests` on the PC, using real lines from `pi_check_logs/`.

## 5. The other messages

| Today | Where | Becomes |
|---|---|---|
| `INFO: Camera opened …`, `ERROR: No camera …`, `ERROR: Camera lost …`, `ERROR: Frame for image ID …`, `INFO: Camera released …` | `Main::report()` | `Camera`, level from the prefix; pushed text unchanged |
| `ERROR: No camera …` repeated on a retry (log only) | `Main::tryOpen` | `Camera`, `ERROR`, or `DEBUG` so a long outage doesn't fill the log (§7) |
| `ERROR: Camera supervisor: …` | `Main::supervise` | `Camera`, `ERROR` |
| `Error handling a completed frame: …` | `Main::frameCompleted` | `Camera`, `ERROR` |
| `Configuration was adjusted` | `LibcameraBackend::open` | `Camera`, `WARN`, ideally saying what was adjusted |
| `Camera stop() failed: …` | `LibcameraBackend::stop` | `Camera`, `ERROR` |
| `Sending frame N (image ID M)` | `DataServer::sendFrame` | `Data server`, `INFO` (or `DEBUG`) |
| `Error sending camera data: …` | `DataServer::sendFrame` | `Data server`, `ERROR` |
| every reply, echoed | `ControlServer` | `Control server`, `INFO`, one prefixed line per line of the reply |
| `Error passing on reply: …` | `ControlServer` | `Control server`, `ERROR` |
| `ControlServer mainLoop exited` | `ControlServer` | `Control server`, `DEBUG`, or removed: `TCPServer` already logs `stopped` |
| `Ctrl+C (SIGINT) received …`, `SIGTERM received …`, `All frames delivered`, `Forced exit: …` | `main()`, `Main::drain` | `Server` |
| command-line errors and `--help` | `main()` | unchanged: they are for whoever is typing the command, and come before anything starts |

## 6. Checks that read the log

- **`pi_checks.py` looks for three words in the server's log:** `SIGTERM`, `SIGINT` (clean shutdown) and `retrying` (bind retry). These must stay in the new lines; `Server: SIGTERM received, exiting ...` keeps them.
- **`test_sim.py` reads only the message port,** which doesn't change.
- **`server_tests` would gain two tests:** one for `log()`'s formatting and line splitting, and one for the libcamera line parser.

## 7. Decisions for you

1. **Level and timestamp on each line?** Plain `<Source>: <text>`, or `12:04:28.407 ERROR Camera: …`?
2. **stdout or stderr** for everything?
3. **libcamera's file:line:** drop it, or keep it at `DEBUG`?
4. **A command-line option for libcamera's log level** (`logSetLevel`), or leave that to `LIBCAMERA_LOG_LEVELS`?
5. **Repeated "No camera" lines and "Sending frame" lines:** keep them at their current level, or move them to `DEBUG` with a way to hide `DEBUG`?

## 8. Order of work

1. Add `log.h` and its tests. Move `TCPServer` onto it; its output doesn't change.
2. Move the other messages (§5) onto it.
3. Add `LibcameraLogBuffer` and its parser tests, and install it in `main()`.
4. Run `server_tests`, `test_sim.py` and `pi_checks.py` against `server_sim` in WSL, then `./run_pi_checks.sh` on the Pi, and look at a Pi log to check that the libcamera lines come through.
