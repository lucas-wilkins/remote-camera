#include <iostream>
#include <thread>
#include <fstream>
#include <csignal>
#include <random>
#include <condition_variable>
#include <mutex>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

#include "lib/cxxopts.hpp"

#include "camera_backend.h"
#include "constants.h"
#include "pending_frames.h"
#include "protocol.h"
#include "servers.h"
#include "rc_utils.h"
#include "settle_check.h"

// server_sim is this file built with REMOTE_CAMERA_SIM: the same server, with a simulated camera.
#ifdef REMOTE_CAMERA_SIM
#include "sim_backend.h"
#else
#include "libcamera_backend.h"
#endif


using protocol::FrameStatus;
using protocol::Message;
using protocol::MessageEvent;
using protocol::MessageStatus;


/*
 * What the server keeps about the frame in each buffer, for its data header: how it came out of the
 * camera, and the camera's metadata for it.
 */
struct FrameRecord
{
    FrameStatus status = FrameStatus::Ok;
    FrameInfo info;
};


/*
 * The data port: sends each frame in the pending list, oldest first, as a v1 header and the plane data
 * straight from its camera buffer. A frame that failed in the camera is sent as a header alone.
 */
class DataServer : public FrameSendServer<int>
{
public:

    // camera and records belong to Main. A frame's buffer and record stay valid while it is pending.
    DataServer(int port, Frames& frames, const CameraBackend& camera, const std::vector<FrameRecord>& records)
        : FrameSendServer(port, frames, "Data"), camera_(camera), records_(records) {}

    ~DataServer() override
    {
        stop();
    }

protected:

    /*
     * Send one frame. Returns false if the connection ended: any failure part way through a frame
     * leaves the client's stream unusable, so the connection is closed and the frame sent again later.
     */
    bool sendFrame(const Frame& frame) override
    {
        try
        {
            const FrameRecord& record = records_[frame.handle];
            const std::vector<std::span<const std::byte>>& planes = camera_.planes(frame.handle);

            // The body is the planes, cut to what the camera says it wrote; nothing for a failed frame.
            size_t body = 0;

            if (record.status == FrameStatus::Ok)
            {
                for (const std::span<const std::byte>& plane : planes)
                    body += plane.size();

                body = std::min<size_t>(body, record.info.bytesused);
            }

            std::cout << std::format("Data server: sending frame {} (image ID {}, attempt {}, {} bytes)\n",
                frame.frame_seq, frame.image_id, frame.attempt, body);

            const protocol::ImageDataHeader header = makeHeader(frame, record, body);
            write_all_bytes(getClientFd(), std::as_bytes(std::span{&header, 1}));

            // The planes, straight from the buffer's mapping
            size_t left = body;

            for (const std::span<const std::byte>& plane : planes)
            {
                const size_t part = std::min(left, plane.size());

                write_all_bytes(getClientFd(), plane.first(part));
                left -= part;
            }

            return true;
        }
        catch (const std::exception& e)
        {
            std::cerr << "Data server: error sending a frame: " << e.what() << '\n';
        }
        catch (...)
        {
            std::cerr << "Data server: unknown error sending a frame\n";
        }

        return false;
    }

private:

    protocol::ImageDataHeader makeHeader(const Frame& frame, const FrameRecord& record, size_t body) const
    {
        const StreamFormat format = camera_.format();

        protocol::ImageDataHeader header{};

        header.magic = protocol::IMAGE_MAGIC;
        header.image_id = frame.image_id;
        header.frame_seq = frame.frame_seq;
        header.status = static_cast<uint8_t>(record.status);
        header.attempt = frame.attempt;

        // What the camera reported for this frame; 0 where unknown.
        header.timestamp = record.info.timestamp;
        header.bytesused = static_cast<uint32_t>(body);
        header.frame_duration = record.info.frameDuration;
        header.exposure = record.info.exposure;
        header.analogue_gain = record.info.gain;

        // The stream's layout, filled in for failed frames too.
        header.width = format.width;
        header.height = format.height;
        header.stride = format.stride;
        header.pixel_format = format.pixelFormat;
        header.format_modifier = format.modifier;

        return header;
    }

    const CameraBackend& camera_;
    const std::vector<FrameRecord>& records_;
};



/*
 * The server: three ports, and the camera behind them.
 *
 * The ports come up first and stay up. A supervisor thread looks after the camera:
 *  - Closed: no camera. It tries to open one every few seconds; captures are refused with the reason.
 *  - Open:   captures are taken. If the camera disconnects, it moves to Lost.
 *  - Lost:   the camera is stopped. Frames still in it are failed (libcamera never returns them after a
 *            disconnect) and sent to the data client as such. Frames already captured are still
 *            delivered from their buffers. Once none are left, the camera is closed (its buffers freed)
 *            and it is back to Closed.
 * Buffers are created when the camera opens and freed when it closes: once per run, unless the camera
 * is lost.
 *
 * Settling: a new exposure or gain takes several frames to reach the sensor, and how many isn't fixed
 * (on the Pi it depends on frames already waiting in libcamera). As soon as one changes, throwaway
 * frames are taken with it, on buffers lent from the pool (never one holding a frame for the client),
 * until one comes back taken with it (SettleCheck), or MAX_SETTLE_FRAMES have come back without, which
 * is reported as an error. Captures then come out with the settings they asked for. A capture that
 * arrives meanwhile is accepted and waits, without a buffer, until settling is done; it is refused
 * only if the network hasn't freed enough buffers, as before. See pump().
 *
 * Every frame's progress and every change in the camera's state is pushed as a message (protocol.md
 * §5.2). A frame's events never overtake the OK reply to its CAPTURE (§4.4): until that reply has been
 * sent, they are held back.
 */
class Main
{
public:

    static constexpr std::chrono::seconds RETRY_INTERVAL{3};
    static constexpr std::chrono::seconds WARM_UP_TIMEOUT{20};

    // The most throwaway frames taken for one change of exposure or gain (protocol.md §6.5).
    static constexpr int MAX_SETTLE_FRAMES = 8;

    Main(int control_port, int message_port, int data_port, std::unique_ptr<CameraBackend> backend)
        : camera(std::move(backend)), frames(std::vector<int>{}, randomStart())
    {
        camera->onComplete = [this](const Completion& completion)
        {
            frameCompleted(completion);
        };

        camera->onDisconnect = [this]
        {
            cameraDisconnected = true;
            supervisorWake.notify_all();
        };

        setCameraState(MessageStatus::Error, MessageEvent::CameraUnavailable, "No camera: not opened yet");

        /*
         * Network first: the servers start before the camera is touched, and stay up.
         */

        controlServer = new ControlServer(control_port);
        messageServer = new MessageServer(message_port);
        dataServer = new DataServer(data_port, frames, *camera, records);

        // Control server callbacks
        controlServer->setCaptureCallback([this](uint64_t image_id)
        {
            return captureCallback(image_id);
        });

        controlServer->setExposureCallback([this](int64_t exposure)
        {
            return exposureCallback(exposure);
        });

        controlServer->setGainCallback([this](float gain)
        {
            return analogueGainCallback(gain);
        });

        controlServer->setStatusCallback([this]()
        {
            return statusCallback();
        });

        controlServer->setResponseCallback([this](const Message& reply)
        {
            sendReply(reply);
        });

        // Delivered frames, and protocol errors on any port, become messages.
        dataServer->setDeliveredCallback([this](const PendingFrames<int>::Frame& frame)
        {
            frameEvent(MessageStatus::Info, MessageEvent::FrameDelivered, frame,
                std::format("Frame {} (image ID {}) delivered", frame.frame_seq, frame.image_id));

            // Its buffer is free: settling, or a waiting capture, may be able to go ahead.
            std::lock_guard lock(settleMutex);
            pump();
        });

        for (TCPServer* server : std::initializer_list<TCPServer*>{controlServer, messageServer, dataServer})
        {
            server->setProblemCallback([this](const std::string& problem)
            {
                messageServer->send(Message{0, 0, 0, 0, MessageStatus::Error, MessageEvent::None, problem});
            });
        }

        // A new message client is told the camera's state first.
        messageServer->setGreeting([this]
        {
            std::lock_guard lock(cameraTextMutex);
            return cameraState_;
        });

        // Start the servers' threads now that they are fully set up, then the camera.
        controlServer->start();
        messageServer->start();
        dataServer->start();

        supervisor = std::thread([this] { supervise(); });
    }

    ~Main()
    {
        // The camera is left alone from here on.
        stopping = true;
        supervisorWake.notify_all();
        supervisor.join();

        // No more captures, so nothing new reaches the camera.
        delete controlServer;

        {
            std::lock_guard lock(settleMutex);
            cameraUsable = false;
        }

        // Stopping the camera cancels anything still in it; those completions run inside stop(), and
        // they use the pending list and the message server, so both must still exist.
        camera->stop();

        // The data worker may be reading a buffer, so it stops before the buffers are freed.
        delete dataServer;
        delete messageServer;

        camera->close();
    }

    /*
     * Wait until every pending frame has been delivered, or another shutdown signal arrives.
     * Captures are refused from now on.
     */
    void drain(const sigset_t& signals)
    {
        draining = true;

        size_t reported = SIZE_MAX;

        while (!frames.empty())
        {

            // Progress, whenever the count changes.
            const size_t remaining = frames.pending().size();

            if (remaining != reported)
            {
                std::cout << std::format(
                    "Waiting for {} frame(s) to be delivered (send the signal again to exit now)\n", remaining);

                reported = remaining;
            }

            // A second signal forces the exit.
            const timespec timeout{0, 200'000'000};

            if (sigtimedwait(&signals, nullptr, &timeout) > 0)
            {
                logUndelivered();
                return;
            }
        }

        std::cout << "All frames delivered\n";
    }

private:

    enum class CameraState { Closed, Open, Lost };

    static uint64_t randomStart()
    {
        // frame_seq starts at a random value, so it won't repeat across server restarts in practice.
        std::random_device random;

        return (uint64_t{random()} << 32) | random();
    }

    /*
     * Messages. publish() logs one and pushes it to every message client; report() does that for a
     * message that isn't about a frame.
     */
    void publish(const Message& message)
    {
        std::cout << std::format("{}: {}\n", protocol::statusName(message.status), message.text);
        messageServer->send(message);
    }

    void report(MessageStatus status, MessageEvent event, const std::string& text)
    {
        publish(Message{0, 0, 0, 0, status, event, text});
    }

    // An event about a frame. Held back if its capture's OK reply hasn't been sent yet.
    void frameEvent(MessageStatus status, MessageEvent event, const PendingFrames<int>::Frame& frame,
                    const std::string& text)
    {
        const Message message{0, 0, frame.image_id, frame.frame_seq, status, event, text};

        std::lock_guard lock(eventOrderMutex);

        if (awaitingReply.contains(frame.frame_seq))
        {
            heldEvents[frame.frame_seq].push_back(message);
            return;
        }

        publish(message);
    }

    // A command's reply, from the control server. A capture's reply releases its frame's held events.
    void sendReply(const Message& reply)
    {
        std::lock_guard lock(eventOrderMutex);

        messageServer->send(reply);

        if (reply.status != MessageStatus::Ok || !awaitingReply.erase(reply.frame_seq))
            return;

        const auto held = heldEvents.find(reply.frame_seq);

        if (held == heldEvents.end())
            return;

        for (const Message& event : held->second)
            publish(event);

        heldEvents.erase(held);
    }

    // What a new message client is told about the camera.
    void setCameraState(MessageStatus status, MessageEvent event, std::string text)
    {
        std::lock_guard lock(cameraTextMutex);
        cameraState_ = Message{0, 0, 0, 0, status, event, std::move(text)};
    }

    /*
     * The camera supervisor thread. Nothing it does may end it.
     */
    void supervise()
    {
        while (!stopping)
        {

            try
            {
                std::lock_guard lock(cameraMutex);
                superviseOnce();
            }
            catch (const std::exception& e)
            {
                report(MessageStatus::Error, MessageEvent::None, std::format("Camera supervisor: {}", e.what()));
            }
            catch (...)
            {
                report(MessageStatus::Error, MessageEvent::None, "Camera supervisor: unknown error");
            }

            std::unique_lock lock(supervisorWakeMutex);

            supervisorWake.wait_for(lock, std::chrono::milliseconds(200), [this]
            {
                return stopping || cameraDisconnected;
            });
        }
    }

    // cameraMutex held.
    void superviseOnce()
    {
        switch (cameraState)
        {
        case CameraState::Closed:
            if (std::chrono::steady_clock::now() >= nextAttempt)
                tryOpen();
            break;

        case CameraState::Open:
            if (cameraDisconnected.exchange(false))
                cameraLost("the camera was disconnected");
            break;

        case CameraState::Lost:
            if (frames.empty())
            {
                {
                    std::lock_guard lock(settleMutex);

                    frames.reclaimLent();
                    lentSettings.clear();
                }

                camera->close();
                cameraState = CameraState::Closed;
                nextAttempt = std::chrono::steady_clock::now();

                report(MessageStatus::Info, MessageEvent::None, "Camera released; trying to open it again");
            }
            break;
        }
    }

    // cameraMutex held.
    void tryOpen()
    {
        nextAttempt = std::chrono::steady_clock::now() + RETRY_INTERVAL;
        cameraDisconnected = false;

        std::string error = camera->open(CameraMode::Capture);

        // Fresh buffers: one handle each, and a record for each one's frame. Nothing is pending while
        // the camera is closed, so the pending list takes the new handles.
        if (error.empty())
        {
            std::vector<int> handles(camera->bufferCount());
            std::iota(handles.begin(), handles.end(), 0);

            records.assign(camera->bufferCount(), FrameRecord{});

            if (!frames.reset(std::move(handles)))
                error = "frames from the last camera are still pending";
        }

        if (error.empty())
            error = warmUp();

        // Still no camera. The same failure on every retry is only pushed once.
        if (!error.empty())
        {
            camera->stop();
            camera->close();

            const std::string text = std::format(
                "No camera: {}; trying again every {} s", error, RETRY_INTERVAL.count());

            if (error != lastOpenError)
                report(MessageStatus::Error, MessageEvent::CameraUnavailable, text);
            else
                std::cout << "ERROR: " << text << '\n';

            lastOpenError = error;
            setCameraState(MessageStatus::Error, MessageEvent::CameraUnavailable, text);

            return;
        }

        cameraState = CameraState::Open;
        lastOpenError.clear();

        // The warm-up frames carry its settings, so they may already have settled the camera at them.
        // If not, or if the settings have changed since, pump() settles.
        {
            std::lock_guard lock(settleMutex);

            startSettling(warmUpSettings);
            settled = warmUpApplied;
            cameraUsable = true;

            pump();
        }

        setCameraState(MessageStatus::Info, MessageEvent::CameraAvailable,
            std::format("Camera available: {}", camera->description()));

        report(MessageStatus::Info, MessageEvent::CameraAvailable,
            std::format("Camera opened: {}; {} startup frame(s) discarded", camera->description(), warmUpDiscarded));
    }

    // cameraMutex held.
    void cameraLost(const std::string& reason)
    {
        cameraState = CameraState::Lost;

        const std::string text = std::format(
            "Camera lost: {}; delivering the frames already captured before releasing it", reason);

        report(MessageStatus::Error, MessageEvent::CameraUnavailable, text);
        setCameraState(MessageStatus::Error, MessageEvent::CameraUnavailable, text);

        // Nothing more goes to the camera; settling stops. Released before stop(), whose cancelled
        // completions take it.
        {
            std::lock_guard lock(settleMutex);

            cameraUsable = false;
        }

        // After a disconnect, stop() returns nothing, so frames still in the camera are failed here and
        // sent to the data client as such. Waiting for them would keep the camera's buffers, and the
        // camera, forever.
        camera->stop();

        for (const PendingFrames<int>::Frame& frame : frames.pending())
        {
            if (frame.state != PendingFrames<int>::State::Capturing)
                continue;

            records[frame.handle] = FrameRecord{FrameStatus::Cancelled, FrameInfo{}};
            frames.markReady(frame.handle);

            frameEvent(MessageStatus::Error, MessageEvent::FrameFailed, frame,
                std::format("Frame {} (image ID {}) was lost with the camera; it will be sent with status CANCELLED",
                    frame.frame_seq, frame.image_id));
        }

        dataServer->frameReady();

        // Buffers lent for settling won't come back now. Waiting captures are failed as buffers free up.
        std::lock_guard lock(settleMutex);

        frames.reclaimLent();
        lentSettings.clear();

        pump();
    }

    FrameSettings settings(uint64_t image_id) const
    {
        return FrameSettings{exposureTime, analogueGain, image_id};
    }

    static bool sameSettings(const FrameSettings& a, const FrameSettings& b)
    {
        return a.exposureUs == b.exposureUs && a.gain == b.gain;
    }

    /*
     * Send whatever can go to the camera next, in order: throwaway frames while settling, then the
     * Waiting captures, oldest first. Called whenever something changes that could let one go ahead: a
     * settings change, a capture, a buffer freed by delivery, a throwaway frame back from the camera.
     * settleMutex held; any thread, including the camera's.
     *
     * The settings to settle at are those of the next capture to go, or the current settings if none is
     * waiting, so a capture always gets the settings in force when its CAPTURE arrived. Once the camera
     * isn't usable, Waiting captures are failed instead, as buffers free up, so they are still delivered.
     */
    void pump()
    {
        while (true)
        {

            const std::optional<PendingFrames<int>::Frame> next = frames.nextWaiting();

            // No camera: nothing is queued. A waiting capture becomes a failed frame once it has a buffer.
            if (!cameraUsable)
            {
                if (!next)
                    return;

                const std::optional<PendingFrames<int>::Frame> bound = frames.bindNext();

                if (!bound)
                    return;

                waitingSettings.erase(bound->frame_seq);
                failFrame(*bound, FrameStatus::Cancelled,
                    std::format("Frame {} (image ID {}) was lost with the camera; it will be sent with status CANCELLED",
                        bound->frame_seq, bound->image_id));

                continue;
            }

            // What the next frame should be taken with. A change starts settling again.
            const FrameSettings target = next ? waitingSettings.at(next->frame_seq) : settings(0);

            if (!sameSettings(target, settledAt))
            {
                startSettling(target);

                std::cout << std::format("Settling: throwaway frames at exposure {} us, gain {}\n",
                    target.exposureUs, target.gain);
            }

            // Throwaway frames, on lent buffers, until one shows the settings applied. No more than
            // MAX_SETTLE_FRAMES go to the camera for one change.
            if (!settled)
            {
                if (settleQueued >= MAX_SETTLE_FRAMES)
                    return;

                const std::optional<int> buffer = frames.lend();

                if (!buffer)
                    return;

                const std::string error = camera->queue(*buffer, settledAt);

                if (!error.empty())
                {
                    frames.giveBack(*buffer);
                    settled = true;

                    report(MessageStatus::Error, MessageEvent::None,
                        std::format("Settling: the camera refused a throwaway frame ({}); captures go ahead unsettled", error));

                    continue;
                }

                lentSettings[*buffer] = settledAt;
                settleQueued++;

                continue;
            }

            // Settled: the oldest waiting capture, once a buffer is free.
            if (!next)
                return;

            const std::optional<PendingFrames<int>::Frame> bound = frames.bindNext();

            if (!bound)
                return;

            FrameSettings frameSettings = waitingSettings.at(bound->frame_seq);
            frameSettings.image_id = bound->image_id;
            waitingSettings.erase(bound->frame_seq);

            const std::string error = camera->queue(bound->handle, frameSettings);

            if (!error.empty())
            {
                failFrame(*bound, FrameStatus::CameraError,
                    std::format("Frame {} (image ID {}) could not be queued on the camera ({}); it will be sent with no image",
                        bound->frame_seq, bound->image_id, error));
            }
        }
    }

    // A Capturing frame that will never come from the camera: it is sent to the data client as failed.
    void failFrame(const PendingFrames<int>::Frame& frame, FrameStatus status, const std::string& text)
    {
        records[frame.handle] = FrameRecord{status, FrameInfo{}};
        frames.markReady(frame.handle);

        frameEvent(MessageStatus::Error, MessageEvent::FrameFailed, frame, text);
        dataServer->frameReady();
    }

    // Settle at new settings: throwaway frames until one shows them applied. settleMutex held.
    void startSettling(const FrameSettings& target)
    {
        settledAt = target;
        settled = false;
        settleQueued = 0;
        settleReturned = 0;
        settleCheck.start();
    }

    // The camera's thread: a throwaway frame is back, and its buffer free again.
    void settleCompleted(const Completion& completion)
    {
        throwawayFrames++;

        std::lock_guard lock(settleMutex);

        const auto lent = lentSettings.find(completion.buffer);
        const std::optional<FrameSettings> queuedWith = lent == lentSettings.end()
            ? std::nullopt : std::optional<FrameSettings>(lent->second);

        if (lent != lentSettings.end())
            lentSettings.erase(lent);

        // Cancelled: the camera is stopping, and nothing more goes to it.
        if (completion.result == FrameResult::Cancelled)
            return;

        // Only a frame queued with the settings being settled at says anything about them; one left
        // over from an earlier change doesn't.
        if (!settled && queuedWith && sameSettings(*queuedWith, settledAt))
        {
            settleReturned++;

            const SettleCheck::Result result = settleCheck.applied(completion);

            if (result == SettleCheck::Result::Unknown)
            {
                settled = true;

                report(MessageStatus::Error, MessageEvent::None, std::format(
                    "Settling: the camera doesn't say which settings its frames were taken with, so exposure {} us, "
                    "gain {} can't be confirmed; captures go ahead unsettled", settledAt.exposureUs, settledAt.gain));
            }
            else if (result == SettleCheck::Result::Applied)
            {
                settled = true;

                std::cout << std::format("Settled at exposure {} us, gain {} after {} throwaway frame(s)\n",
                    settledAt.exposureUs, settledAt.gain, settleReturned);
            }
            else if (settleReturned >= MAX_SETTLE_FRAMES)
            {
                settled = true;

                report(MessageStatus::Error, MessageEvent::None, std::format(
                    "Settling: after {} throwaway frames the camera still hadn't applied exposure {} us, gain {} "
                    "(the last was taken with {} us, gain {}); captures go ahead unsettled",
                    settleReturned, settledAt.exposureUs, settledAt.gain, completion.info.exposure, completion.info.gain));
            }
        }

        pump();
    }

    // A setting has changed: settle at it as soon as possible.
    void settingsChanged()
    {
        std::lock_guard lock(settleMutex);
        pump();
    }

    /*
     * Run the camera until it produces a normal frame, before any client can capture. Returns an
     * error, or an empty string. cameraMutex held.
     *
     * After the camera starts, the Raspberry Pi pipeline marks its first frames as startup frames, or
     * as errors, while its algorithms settle. Those frames are captured here and thrown away, so a
     * client capture never gets one. Every buffer is queued; each one that comes back before a normal
     * frame has been seen is queued again. Once all have come back, they are idle.
     */
    std::string warmUp()
    {
        {
            std::lock_guard lock(warmUpMutex);

            warmUpSucceeded = false;
            warmUpDiscarded = 0;
            warmUpOutstanding = camera->bufferCount();

            warmUpStartup = 0;
            warmUpErrors = 0;
            warmUpCancelled = 0;
            warmUpQueueError.clear();

            warmUpSettings = settings(0);
            warmUpApplied = false;
            warmUpCheck.start();
        }

        warmingUp = true;

        std::string failure;

        for (size_t buffer = 0; buffer < camera->bufferCount(); buffer++)
        {
            const std::string error = camera->queue(static_cast<int>(buffer), warmUpSettings);

            if (!error.empty())
            {
                failure = error;

                std::lock_guard lock(warmUpMutex);
                warmUpOutstanding--;
            }
        }

        // Wait for every queued buffer to come back.
        {
            std::unique_lock lock(warmUpMutex);

            const bool finished = warmUpDone.wait_for(lock, WARM_UP_TIMEOUT, [this]
            {
                return warmUpOutstanding == 0;
            });

            if (!finished)
                failure = "the camera did not return its frames in time";
            else if (failure.empty() && !warmUpSucceeded)
                failure = "no normal frame from the camera";

            if (!failure.empty())
            {
                failure += std::format(" ({} startup, {} error and {} cancelled frames",
                    warmUpStartup, warmUpErrors, warmUpCancelled);

                if (!warmUpQueueError.empty())
                    failure += std::format("; requeueing failed: {}", warmUpQueueError);

                failure += ")";
            }
        }

        // On failure, warmingUp stays set until the caller has stopped the camera, so anything still
        // queued comes back to warmUpCompleted(), not to the pending list.
        if (!failure.empty())
            return std::format("warm-up failed: {}", failure);

        warmingUp = false;

        return "";
    }

    // The camera's thread, during warmUp().
    void warmUpCompleted(const Completion& completion)
    {
        std::lock_guard lock(warmUpMutex);

        if (completion.result != FrameResult::Cancelled
            && warmUpCheck.applied(completion) == SettleCheck::Result::Applied)
            warmUpApplied = true;

        if (completion.result == FrameResult::Ok)
            warmUpSucceeded = true;
        else
            warmUpDiscarded++;

        if (completion.result == FrameResult::Startup)
            warmUpStartup++;
        else if (completion.result == FrameResult::Error)
            warmUpErrors++;
        else if (completion.result == FrameResult::Cancelled)
            warmUpCancelled++;

        // Not yet settled: run this buffer again. Cancelled means the camera is stopping.
        if (!warmUpSucceeded && completion.result != FrameResult::Cancelled)
        {
            const std::string error = camera->queue(completion.buffer, warmUpSettings);

            if (error.empty())
                return;

            warmUpQueueError = error;
        }

        if (warmUpOutstanding > 0)
            warmUpOutstanding--;

        warmUpDone.notify_all();
    }

    // The camera's thread, and inside camera->stop(). No network I/O here (the message server only
    // queues), no cameraMutex, and nothing may escape into the camera.
    void frameCompleted(const Completion& completion)
    {
        try
        {
            if (warmingUp)
            {
                warmUpCompleted(completion);
                return;
            }

            // A throwaway frame, from settling: nothing to send.
            if (frames.giveBack(completion.buffer))
            {
                settleCompleted(completion);
                return;
            }

            if (completion.buffer < 0 || static_cast<size_t>(completion.buffer) >= records.size())
            {
                report(MessageStatus::Error, MessageEvent::None,
                    std::format("The camera returned buffer {}, which doesn't exist", completion.buffer));
                return;
            }

            // The record is written before the frame is marked Ready, so the data worker sees it. A
            // failed frame has no image; its header alone is sent, with the failure.
            const bool ok = completion.result == FrameResult::Ok;

            FrameRecord record{ok ? FrameStatus::Ok : failureStatus(completion.result), completion.info};

            if (!ok)
                record.info.bytesused = 0;

            records[completion.buffer] = record;

            const std::optional<PendingFrames<int>::Frame> frame = frames.markReady(completion.buffer);

            if (!frame)
            {
                report(MessageStatus::Error, MessageEvent::None,
                    std::format("The camera returned buffer {}, which no capture was waiting for", completion.buffer));
                return;
            }

            dataServer->frameReady();

            if (ok)
            {
                frameEvent(MessageStatus::Info, MessageEvent::FrameCaptured, *frame,
                    std::format("Frame {} (image ID {}) captured", frame->frame_seq, frame->image_id));
            }
            else
            {
                frameEvent(MessageStatus::Error, MessageEvent::FrameFailed, *frame,
                    std::format("Frame {} (image ID {}) failed in the camera ({}); it will be sent with no image",
                        frame->frame_seq, frame->image_id, failureReason(completion.result)));
            }
        }
        catch (const std::exception& e)
        {
            std::cerr << "Error handling a completed frame: " << e.what() << '\n';
        }
        catch (...)
        {
            std::cerr << "Error handling a completed frame: unknown exception\n";
        }
    }

    static FrameStatus failureStatus(FrameResult result)
    {
        return result == FrameResult::Cancelled ? FrameStatus::Cancelled : FrameStatus::CameraError;
    }

    static const char* failureReason(FrameResult result)
    {
        switch (result)
        {
        case FrameResult::Ok:        return "no error";
        case FrameResult::Startup:   return "startup frame";
        case FrameResult::Error:     return "frame error";
        case FrameResult::Cancelled: return "cancelled";
        }

        return "unknown";
    }

    void logUndelivered()
    {
        const std::vector<PendingFrames<int>::Frame> pending = frames.pending();

        std::string ids;

        for (const PendingFrames<int>::Frame& frame : pending)
            ids += std::format(" {}", frame.image_id);

        std::cout << std::format("Forced exit: {} frame(s) not delivered, image IDs:{}\n", pending.size(), ids);
    }

    // Values have already been checked by the control server.
    std::string exposureCallback(int64_t exposure)
    {
        exposureTime = exposure;
        settingsChanged();

        return std::format("Exposure set to {} us", exposure);
    }

    std::string analogueGainCallback(float gain)
    {
        analogueGain = gain;
        settingsChanged();

        return std::format("Gain set to {}", gain);
    }

    // The STATUS text: one "key: value" per line, in the order protocol.md §4.5 gives.
    std::string statusCallback()
    {
        bool available = false;

        {
            std::lock_guard lock(cameraMutex);
            available = cameraState == CameraState::Open;
        }

        const PendingFrames<int>::Counts counts = frames.counts();

        // The gain always has a decimal point, e.g. "2.0".
        std::string gain = std::format("{}", analogueGain.load());

        if (gain.find_first_of(".eEn") == std::string::npos)
            gain += ".0";

        return std::format(
            "camera: {}\n"
            "exposure_us: {}\n"
            "gain: {}\n"
            "buffers_total: {}\n"
            "buffers_free: {}\n"
            "capturing: {}\n"
            "ready: {}\n"
            "in_flight: {}\n"
            "data_client: {}\n"
            "settling: {}\n"
            "waiting: {}",
            available ? "available" : "unavailable",
            exposureTime.load(),
            gain,
            frames.capacity(),
            counts.free,
            counts.capturing,
            counts.ready,
            counts.inFlight,
            dataServer->connected() ? "connected" : "disconnected",
            counts.lent,
            counts.waiting);
    }

    ControlServer::CaptureResult captureCallback(uint64_t image_id)
    {
        if (draining)
            return {false, "Capture refused: draining for shutdown"};

        std::lock_guard lock(cameraMutex);

        if (cameraState == CameraState::Closed)
            return {false, std::format("Capture refused: no camera ({})", lastOpenError)};

        if (cameraState == CameraState::Lost)
            return {false, "Capture refused: the camera was lost"};

        std::lock_guard settle(settleMutex);

        // Settling, or captures already waiting: this one waits behind them, without a buffer yet.
        // It is refused only if every buffer holds a frame for the client (or is taken by those ahead).
        const bool ready = settled && sameSettings(settings(0), settledAt);

        if (!ready || frames.counts().waiting > 0 || frames.counts().free == 0)
        {
            const std::optional<PendingFrames<int>::Frame> waiting = frames.reserve(image_id);

            if (!waiting)
                return {false, std::format("Capture refused: all {} camera buffers in use", frames.capacity())};

            {
                std::lock_guard order(eventOrderMutex);
                awaitingReply.insert(waiting->frame_seq);
            }

            waitingSettings[waiting->frame_seq] = settings(image_id);
            pump();

            if (!dataServer->connected())
                return {true, "Capture requested (no data client connected; the frame will be held)", waiting->frame_seq};

            return {true, "Capture requested", waiting->frame_seq};
        }

        // Taking a free buffer and adding the frame to the pending list is one step.
        const std::optional<PendingFrames<int>::Frame> frame = frames.acquire(image_id);

        if (!frame)
            return {false, std::format("Capture refused: all {} camera buffers in use", frames.capacity())};

        // Events about this frame wait for its reply.
        {
            std::lock_guard order(eventOrderMutex);
            awaitingReply.insert(frame->frame_seq);
        }

        // If the camera doesn't take it, the buffer goes straight back to the pool.
        const std::string error = camera->queue(frame->handle, settings(image_id));

        if (!error.empty())
        {
            frames.abandon(frame->handle);

            std::lock_guard order(eventOrderMutex);
            awaitingReply.erase(frame->frame_seq);

            return {false, std::format("Capture refused: the camera refused the request ({})", error)};
        }

        if (!dataServer->connected())
            return {true, "Capture requested (no data client connected; the frame will be held)", frame->frame_seq};

        return {true, "Capture requested", frame->frame_seq};
    }

    // The camera, and what Main keeps about each of its buffers (sized when it opens).
    std::unique_ptr<CameraBackend> camera;
    std::vector<FrameRecord> records;
    PendingFrames<int> frames;

    ControlServer* controlServer = nullptr;
    MessageServer* messageServer = nullptr;
    DataServer* dataServer = nullptr;

    std::atomic<int64_t> exposureTime{10000};
    std::atomic<float> analogueGain{2.0f};

    // Set on the first shutdown signal: no more captures, while what is pending is delivered.
    std::atomic<bool> draining{false};

    // Settling: see pump(). Taken after cameraMutex and before eventOrderMutex, never the other way.
    // cameraUsable is set while the camera is open and can be given frames; it is only changed with the
    // lock held, so no frame is queued once it is cleared.
    std::mutex settleMutex;
    bool cameraUsable = false;
    FrameSettings settledAt;                              // what the sensor is, or will be, settled at
    bool settled = false;                                 // a frame has shown settledAt applied (or gave up)
    int settleQueued = 0;                                 // throwaway frames sent to the camera for settledAt
    int settleReturned = 0;                               // ... and back from it
    SettleCheck settleCheck;
    std::unordered_map<int, FrameSettings> lentSettings;   // lent buffer -> what its throwaway frame was queued with
    std::unordered_map<uint64_t, FrameSettings> waitingSettings;   // frame_seq -> the capture's settings
    std::atomic<uint64_t> throwawayFrames{0};

    // The camera's state. open(), stop(), close(), and queue() for captures, happen under cameraMutex.
    std::mutex cameraMutex;
    CameraState cameraState = CameraState::Closed;
    std::string lastOpenError = "not opened yet";
    std::chrono::steady_clock::time_point nextAttempt{};

    // What a new message client is told first: the camera's state.
    std::mutex cameraTextMutex;
    Message cameraState_;

    // Frame events held back until their capture's reply has been sent (frame_seq -> events, in order).
    // Taken after cameraMutex, never before it.
    std::mutex eventOrderMutex;
    std::unordered_set<uint64_t> awaitingReply;
    std::unordered_map<uint64_t, std::vector<Message>> heldEvents;

    // The supervisor thread.
    std::thread supervisor;
    std::atomic<bool> stopping{false};
    std::atomic<bool> cameraDisconnected{false};
    std::mutex supervisorWakeMutex;
    std::condition_variable supervisorWake;

    // Warm-up: see warmUp().
    std::atomic<bool> warmingUp{false};
    std::mutex warmUpMutex;
    std::condition_variable warmUpDone;
    bool warmUpSucceeded = false;
    size_t warmUpOutstanding = 0;
    size_t warmUpDiscarded = 0;

    // What the frames that weren't normal came back as, for the error when warm-up fails.
    size_t warmUpStartup = 0;
    size_t warmUpErrors = 0;
    size_t warmUpCancelled = 0;
    std::string warmUpQueueError;

    // The settings every warm-up frame is taken with, and whether one came back taken with them; if so,
    // the camera needn't settle at them again.
    FrameSettings warmUpSettings;
    SettleCheck warmUpCheck;
    bool warmUpApplied = false;
};


int main(int argc, char* argv[])
{
    cxxopts::Options options("raw-camera", "Serves raw camera data");

    options.add_options()
        ("h,help", "Print usage")
        ("c,control",
            "TCP port for control signals",
            cxxopts::value<int>()->default_value(std::to_string(DEFAULT_CONTROL_PORT)))
        ("m,message",
            "TCP port for messages",
            cxxopts::value<int>()->default_value(std::to_string(DEFAULT_MESSAGE_PORT)))
        ("d,data",
            "TCP port for data",
            cxxopts::value<int>()->default_value(std::to_string(DEFAULT_DATA_PORT)));

#ifdef REMOTE_CAMERA_SIM
    options.add_options("Simulated camera")
        ("sim-buffers", "Number of buffers", cxxopts::value<size_t>()->default_value("2"))
        ("sim-frame-bytes", "Bytes per frame", cxxopts::value<size_t>()->default_value("1048576"))
        ("sim-fail-opens", "The first N opens fail", cxxopts::value<int>()->default_value("0"))
        ("sim-startup-frames", "Startup frames after each open", cxxopts::value<int>()->default_value("3"))
        ("sim-fail-every", "Every Nth frame after startup has an error (0: none)",
            cxxopts::value<int>()->default_value("0"))
        ("sim-disconnect-after-image", "Disconnect after the frame for this image ID (0: never)",
            cxxopts::value<uint64_t>()->default_value("0"))
        ("sim-settings-delay", "Frames before a new exposure or gain takes effect",
            cxxopts::value<int>()->default_value("2"))
        ("sim-no-settings-report", "Don't say which request each frame's settings came from, as a camera "
            "other than the Pi's wouldn't");
#endif

    cxxopts::ParseResult result;

    try
    {
        result = options.parse(argc, argv);
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n' << options.help() << '\n';
        return 1;
    }

    // Help
    if (result.count("help")) {
        std::cout << options.help() << "\n";
        return 0;
    }

    int control_port = result["control"].as<int>();
    int data_port = result["data"].as<int>();
    int message_port = result["message"].as<int>();

#ifdef REMOTE_CAMERA_SIM
    SimOptions sim;
    sim.buffers = result["sim-buffers"].as<size_t>();
    sim.frameBytes = result["sim-frame-bytes"].as<size_t>();
    sim.failOpens = result["sim-fail-opens"].as<int>();
    sim.startupFrames = result["sim-startup-frames"].as<int>();
    sim.failEvery = result["sim-fail-every"].as<int>();
    sim.disconnectAfterImage = result["sim-disconnect-after-image"].as<uint64_t>();
    sim.settingsDelay = result["sim-settings-delay"].as<int>();
    sim.reportSettingsFrom = result.count("sim-no-settings-report") == 0;

    std::unique_ptr<CameraBackend> backend = std::make_unique<SimBackend>(sim);
#else
    std::unique_ptr<CameraBackend> backend = std::make_unique<LibcameraBackend>();
#endif

    // A write to a closed connection fails with an error instead of killing the process.
    std::signal(SIGPIPE, SIG_IGN);

    // Block Ctrl-C (SIGINT) and SIGTERM before any thread starts. Every thread inherits the mask,
    // so the signals only arrive at the sigwait below, and shutdown runs in normal code.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);

    pthread_sigmask(SIG_BLOCK, &set, nullptr);

    try
    {
        Main main(control_port, message_port, data_port, std::move(backend));

        int sig;
        sigwait(&set, &sig);

        std::cout << std::format("{} received, exiting ...\n", sig == SIGINT ? "Ctrl+C (SIGINT)" : "SIGTERM");

        // Deliver what the server holds first; a second signal skips the wait.
        main.drain(set);

    } catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }

}
