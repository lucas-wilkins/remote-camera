#include <iostream>
#include <thread>
#include <fstream>
#include <csignal>
#include <random>
#include <condition_variable>
#include <mutex>
#include <numeric>

#include "lib/cxxopts.hpp"

#include "camera_backend.h"
#include "constants.h"
#include "pending_frames.h"
#include "servers.h"
#include "rc_utils.h"
#include "serialisation.h"

// server_sim is this file built with REMOTE_CAMERA_SIM: the same server, with a simulated camera.
#ifdef REMOTE_CAMERA_SIM
#include "sim_backend.h"
#else
#include "libcamera_backend.h"
#endif


/*
 * The data port: sends each frame in the pending list, oldest first, as a header and the plane data
 * straight from its camera buffer.
 */
class DataServer : public FrameSendServer<int>
{
public:

    // camera and infos belong to Main. A frame's buffer and info stay valid while it is pending.
    DataServer(int port, Frames& frames, const CameraBackend& camera, const std::vector<FrameInfo>& infos)
        : FrameSendServer(port, frames, "Data"), camera_(camera), infos_(infos) {}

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
        std::cout << std::format("Sending frame {} (image ID {})\n", frame.frame_seq, frame.image_id);

        try
        {
            const ImageDataHeader header = makeHeader(frame);

            write_all_bytes(getClientFd(), std::as_bytes(std::span{&header, 1}));

            // The planes, straight from the buffer's mapping
            for (const std::span<const std::byte>& plane : camera_.planes(frame.handle))
                write_all_bytes(getClientFd(), plane);

            return true;
        }
        catch (const std::exception& e)
        {
            std::cerr << "Error sending camera data: " << e.what() << '\n';
        }
        catch (...)
        {
            std::cerr << "Unknown error while sending camera data\n";
        }

        return false;
    }

private:

    ImageDataHeader makeHeader(const Frame& frame) const
    {
        const FrameInfo& info = infos_[frame.handle];

        ImageDataHeader header;

        // ID: the client's own value (truncated to the 32 bits today's header has room for)
        header.image_id = frame.image_id;

        header.bytesused = info.bytesused;
        header.timestamp = info.timestamp;
        header.frameDuration = info.frameDuration;
        header.exposure = info.exposure;

        return header;
    }

    const CameraBackend& camera_;
    const std::vector<FrameInfo>& infos_;
};



/*
 * The server: three ports, and the camera behind them.
 *
 * The ports come up first and stay up. A supervisor thread looks after the camera:
 *  - Closed: no camera. It tries to open one every few seconds; captures are refused with the reason.
 *  - Open:   captures are taken. If the camera disconnects, it moves to Lost.
 *  - Lost:   the camera is stopped. Frames still in it are reported as failed: libcamera never returns
 *            them after a disconnect. Frames already captured are still delivered from their buffers.
 *            Once none are left, the camera is closed (its buffers freed) and it is back to Closed.
 * Buffers are created when the camera opens and freed when it closes: once per run, unless the camera
 * is lost.
 */
class Main
{
public:

    static constexpr std::chrono::seconds RETRY_INTERVAL{3};
    static constexpr std::chrono::seconds WARM_UP_TIMEOUT{20};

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

        /*
         * Network first: the servers start before the camera is touched, and stay up.
         */

        controlServer = new ControlServer(control_port);
        messageServer = new MessageServer(message_port);
        dataServer = new DataServer(data_port, frames, *camera, infos);

        // Control server callbacks
        controlServer->setCaptureCallback([this](uint64_t image_id)
        {
            return captureCallback(image_id);
        });

        controlServer->setExposureCallback([this](int exposure)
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

        controlServer->setResponseCallback([this](std::string msg)
        {
           messageServer->send(msg);
        });

        // A new message client is told straight away if there is no camera.
        messageServer->setGreeting([this]
        {
            std::lock_guard lock(cameraTextMutex);
            return cameraProblem;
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
     * Log, and push to every message client.
     */
    void report(const std::string& text)
    {
        std::cout << text << '\n';
        messageServer->send(text);
    }

    void setCameraProblem(std::string text)
    {
        std::lock_guard lock(cameraTextMutex);
        cameraProblem = std::move(text);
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
                report(std::format("ERROR: Camera supervisor: {}", e.what()));
            }
            catch (...)
            {
                report("ERROR: Camera supervisor: unknown error");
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
                camera->close();
                cameraState = CameraState::Closed;
                nextAttempt = std::chrono::steady_clock::now();

                report("INFO: Camera released; trying to open it again");
            }
            break;
        }
    }

    // cameraMutex held.
    void tryOpen()
    {
        nextAttempt = std::chrono::steady_clock::now() + RETRY_INTERVAL;
        cameraDisconnected = false;

        std::string error = camera->open();

        // Fresh buffers: one handle each, and room for each one's frame info. Nothing is pending while
        // the camera is closed, so the pending list takes the new handles.
        if (error.empty())
        {
            std::vector<int> handles(camera->bufferCount());
            std::iota(handles.begin(), handles.end(), 0);

            infos.assign(camera->bufferCount(), FrameInfo{});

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
                "ERROR: No camera: {}; trying again every {} s", error, RETRY_INTERVAL.count());

            if (error != lastOpenError)
                report(text);
            else
                std::cout << text << '\n';

            lastOpenError = error;
            setCameraProblem(text);

            return;
        }

        cameraState = CameraState::Open;
        lastOpenError.clear();
        setCameraProblem("");

        report(std::format("INFO: Camera opened: {}; {} startup frame(s) discarded",
            camera->description(), warmUpDiscarded));
    }

    // cameraMutex held.
    void cameraLost(const std::string& reason)
    {
        cameraState = CameraState::Lost;

        report(std::format(
            "ERROR: Camera lost: {}; delivering the frames already captured before releasing it", reason));

        setCameraProblem(std::format("ERROR: No camera: {}", reason));

        // After a disconnect, stop() returns nothing, so frames still in the camera are written off here.
        // Waiting for them would keep the camera's buffers, and the camera, forever.
        camera->stop();

        for (const PendingFrames<int>::Frame& frame : frames.discardCapturing())
        {
            report(std::format(
                "ERROR: Frame for image ID {} was lost with the camera, it will not be sent", frame.image_id));
        }
    }

    FrameSettings settings(uint64_t image_id) const
    {
        return FrameSettings{exposureTime, analogueGain, image_id};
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
        }

        warmingUp = true;

        std::string failure;

        for (size_t buffer = 0; buffer < camera->bufferCount(); buffer++)
        {
            const std::string error = camera->queue(static_cast<int>(buffer), settings(0));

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

        if (completion.result == FrameResult::Ok)
            warmUpSucceeded = true;
        else
            warmUpDiscarded++;

        // Not yet settled: run this buffer again. Cancelled means the camera is stopping.
        if (!warmUpSucceeded && completion.result != FrameResult::Cancelled)
        {
            if (camera->queue(completion.buffer, settings(0)).empty())
                return;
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

            if (completion.result == FrameResult::Ok)
            {
                // The info is written before the frame is marked Ready, so the data worker sees it.
                if (completion.buffer >= 0 && static_cast<size_t>(completion.buffer) < infos.size())
                    infos[completion.buffer] = completion.info;

                if (frames.markReady(completion.buffer))
                    dataServer->frameReady();
                else
                    report(std::format("ERROR: The camera returned buffer {}, which no capture was waiting for",
                        completion.buffer));

                return;
            }

            // Cancelled or failed: no image to send. Its buffer goes straight back to the pool.
            const std::optional<PendingFrames<int>::Frame> frame = frames.discard(completion.buffer);

            if (frame)
            {
                report(std::format(
                    "ERROR: Frame for image ID {} failed in the camera ({}), it will not be sent",
                    frame->image_id,
                    failureReason(completion.result)));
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

    std::string exposureCallback(int exposure)
    {
        exposureTime = exposure;
        return std::format("Set exposure time to {} microseconds", exposure);
    }

    std::string analogueGainCallback(float gain)
    {
        analogueGain = gain;
        return std::format("Set analogue gain to {}", gain);
    }

    std::string statusCallback()
    {
        std::string cameraText;

        {
            std::lock_guard lock(cameraMutex);

            switch (cameraState)
            {
            case CameraState::Open:   cameraText = "open"; break;
            case CameraState::Lost:   cameraText = "lost, delivering the frames already captured"; break;
            case CameraState::Closed: cameraText = std::format("none ({})", lastOpenError); break;
            }
        }

        const PendingFrames<int>::Counts counts = frames.counts();

        return std::format(
            "Camera: {}\n"
            "Buffers: {} capturing, {} ready, {} in flight, {} free (of {})\n"
            "Data client: {}\nExposure: {}us\nGain: {}",
            cameraText,
            counts.capturing,
            counts.ready,
            counts.inFlight,
            counts.free,
            frames.capacity(),
            dataServer->connected() ? "connected" : "not connected",
            exposureTime.load(),
            analogueGain.load());
    }

    std::string captureCallback(uint64_t image_id)
    {
        if (draining)
            return "ERROR: Capture refused: draining for shutdown";

        std::lock_guard lock(cameraMutex);

        if (cameraState == CameraState::Closed)
            return std::format("ERROR: Capture refused: no camera ({})", lastOpenError);

        if (cameraState == CameraState::Lost)
            return "ERROR: Capture refused: the camera was lost";

        // Taking a free buffer and adding the frame to the pending list is one step.
        const std::optional<PendingFrames<int>::Frame> frame = frames.acquire(image_id);

        if (!frame)
            return std::format("ERROR: Capture refused: all {} camera buffers in use", frames.capacity());

        // If the camera doesn't take it, the buffer goes straight back to the pool.
        const std::string error = camera->queue(frame->handle, settings(image_id));

        if (!error.empty())
        {
            frames.abandon(frame->handle);
            return std::format("ERROR: Capture refused: the camera refused the request ({})", error);
        }

        if (!dataServer->connected())
            return "Capture requested (no data client connected; frame will be held)";

        return "Capture Requested\n";
    }

    // The camera, and what Main keeps about each of its buffers (sized when it opens).
    std::unique_ptr<CameraBackend> camera;
    std::vector<FrameInfo> infos;
    PendingFrames<int> frames;

    ControlServer* controlServer = nullptr;
    MessageServer* messageServer = nullptr;
    DataServer* dataServer = nullptr;

    std::atomic<int64_t> exposureTime{10000};
    std::atomic<float> analogueGain{2.0f};

    // Set on the first shutdown signal: no more captures, while what is pending is delivered.
    std::atomic<bool> draining{false};

    // The camera's state. open(), stop(), close(), and queue() for captures, happen under cameraMutex.
    std::mutex cameraMutex;
    CameraState cameraState = CameraState::Closed;
    std::string lastOpenError = "not opened yet";
    std::chrono::steady_clock::time_point nextAttempt{};

    // What a new message client is told: empty while the camera is open.
    std::mutex cameraTextMutex;
    std::string cameraProblem;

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
        ("sim-disconnect-after", "Disconnect after N frames in total (0: never)",
            cxxopts::value<int>()->default_value("0"));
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
    sim.disconnectAfter = result["sim-disconnect-after"].as<int>();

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
