#include <libcamera/libcamera.h>
#include <libcamera/control_ids.h>
#include <libcamera/framebuffer_allocator.h>
#include <libcamera/framebuffer.h>

#include <iostream>
#include <thread>
#include <fstream>
#include <csignal>
#include <sys/mman.h>
#include <random>
#include <condition_variable>
#include <mutex>

#include "lib/cxxopts.hpp"

#include "constants.h"
#include "pending_frames.h"
#include "servers.h"
#include "rc_utils.h"
#include "serialisation.h"

/*
 * The data port: sends each frame in the pending list, oldest first, as a header and the plane data
 * straight from its camera buffer.
 */
class DataServer : public FrameSendServer<libcamera::Request*>
{
public:

    DataServer(int port, Frames& frames) : FrameSendServer(port, frames) {}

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
            // Really should only ever be one buffer here, but a for loop works
            for (const auto &[stream, buffer] : frame.handle->buffers())
            {
                const ImageDataHeader header = makeHeader(frame, *buffer);

                write_all_bytes(getClientFd(), std::as_bytes(std::span{&header, 1}));

                // Write the main data
                for (const auto& plane : buffer->planes())
                    sendPlane(plane);
            }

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

    ImageDataHeader makeHeader(const Frame& frame, const libcamera::FrameBuffer& buffer) const
    {
        const libcamera::ControlList &metadata = frame.handle->metadata();
        const libcamera::FrameMetadata &frameMetadata = buffer.metadata();

        ImageDataHeader header;

        // ID: the client's own value (truncated to the 32 bits today's header has room for)
        header.image_id = frame.image_id;

        // Bytes - should only be one plane in our case
        header.bytesused = 0;
        for (const libcamera::FrameMetadata::Plane& plane : frameMetadata.planes())
            header.bytesused += plane.bytesused;

        // Timestamp
        header.timestamp = 0;
        if (const auto value = metadata.get(libcamera::controls::FrameWallClock))
            header.timestamp = *value;

        // Frame duration
        header.frameDuration = 0;
        if (const auto value = metadata.get(libcamera::controls::FrameDuration))
            header.frameDuration = *value;

        // Exposure time
        header.exposure = 0;
        if (const auto value = metadata.get(libcamera::controls::ExposureTime))
            header.exposure = *value;

        return header;
    }

    /*
     * Write one plane. Throws if the plane can't be mapped or the write fails.
     */
    void sendPlane(const libcamera::FrameBuffer::Plane &plane)
    {
        const int fd = plane.fd.get();
        const size_t offset = plane.offset;
        const size_t length = plane.length;

        const long page_size = sysconf(_SC_PAGESIZE);
        const size_t map_offset = offset & ~(page_size - 1);
        const size_t delta = offset - map_offset;
        const size_t map_length = delta + length;

        void *mapping = mmap(
            nullptr,
            map_length,
            PROT_READ,
            MAP_SHARED,
            fd,
            map_offset);

        if (mapping == MAP_FAILED)
            throw std::runtime_error(std::format("mmap failed: {}", std::strerror(errno)));

        auto *data = static_cast<const std::byte *>(mapping) + delta;

        try {
            write_all_bytes(
                getClientFd(),
                std::span<const std::byte>(data, length));
        } catch (...) {
            munmap(mapping, map_length);
            throw;
        }

        munmap(mapping, map_length);
    }
};



class Main
{
public:

    int exposureTime = 10000;
    float analogueGain = 2.0f;

    libcamera::CameraManager cameraManager;
    std::shared_ptr<libcamera::Camera> camera;

    ControlServer* controlServer = nullptr;
    MessageServer* messageServer = nullptr;
    DataServer* dataServer = nullptr;

    std::unique_ptr<libcamera::FrameBufferAllocator> allocator;
    libcamera::Stream* stream = nullptr;

    // One request per framebuffer, created once and reused for the whole run. Main owns them; the
    // pending list only points at them.
    std::vector<std::unique_ptr<libcamera::Request>> requests;
    std::unique_ptr<PendingFrames<libcamera::Request*>> frames;

    // Set on the first shutdown signal: no more captures, while what is pending is delivered.
    std::atomic<bool> draining{false};

    // Warm-up, before the servers exist: see warmUp().
    static constexpr std::chrono::seconds WARM_UP_TIMEOUT{20};

    std::mutex warmUpMutex;
    std::condition_variable warmUpDone;
    std::atomic<bool> warmingUp{false};
    bool warmUpSucceeded = false;
    size_t warmUpOutstanding = 0;
    size_t warmUpDiscarded = 0;

    Main(int control_port, int message_port, int data_port)
    {
        cameraManager.start();

        {
            /* Get first camera */
            auto cameras = cameraManager.cameras();

            if (cameras.empty())
            {
                throw std::runtime_error("No cameras found");
            }

            camera = cameras[0];
            camera->acquire();

            /* Configure camera */

            auto config =
                camera->generateConfiguration({libcamera::StreamRole::Raw});

            libcamera::CameraConfiguration::Status status = config->validate();

            if (status == libcamera::CameraConfiguration::Invalid)
            {
                throw std::runtime_error("Configuration is invalid");
            }

            if (status == libcamera::CameraConfiguration::Adjusted)
            {
                std::cout << "Configuration was adjusted\n";
            }

            int ret = camera->configure(config.get());
            if (ret)
            {
                throw std::runtime_error(std::format("configure() failed: {}", ret));
            }

            // Info about format
            const auto& cfg = config->at(0);

            std::cout << "Size: "
                << cfg.size.width << " x "
                << cfg.size.height << '\n';

            std::cout << "Pixel format: "
                << cfg.pixelFormat.toString() << '\n';

            std::cout << "Stride: "
                << cfg.stride << '\n';

            /*
             * Set up data stream and buffers for camera
             */

            stream = config->at(0).stream();

            allocator =
                std::make_unique<libcamera::FrameBufferAllocator>(camera);

            if (allocator->allocate(stream) < 0)
            {
                throw std::runtime_error("Failed to allocate camera buffers");
            }

            createRequests();

            camera->requestCompleted.connect(
                this,
                &Main::requestCallback
            );

            camera->start();

            warmUp();

            /*
             * Create servers and wire them up
             */

            controlServer = new ControlServer(control_port);
            messageServer = new MessageServer(message_port);
            dataServer = new DataServer(data_port, *frames);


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

            // Start the servers' threads now that they are fully set up.
            controlServer->start();
            messageServer->start();
            dataServer->start();


        }

    }

    ~Main()
    {
        // No more captures, so nothing new reaches the camera.
        delete controlServer;

        // Stopping the camera cancels any request still in it; those completions run inside stop(),
        // and they use the pending list and the message server, so both must still exist.
        camera->stop();

        // The data worker may be reading a request's buffer, so it stops before they are freed.
        delete dataServer;
        delete messageServer;

        // Requests before the buffers they point at, and the buffers before the camera is released.
        requests.clear();
        allocator.reset();

        camera->release();
        camera.reset();
    }

    /*
     * One request per framebuffer, each with its buffer attached for good.
     */
    void createRequests()
    {
        const std::vector<std::unique_ptr<libcamera::FrameBuffer>>& buffers = allocator->buffers(stream);

        std::vector<libcamera::Request*> handles;

        for (const std::unique_ptr<libcamera::FrameBuffer>& buffer : buffers)
        {
            std::unique_ptr<libcamera::Request> request = camera->createRequest();

            if (!request)
                throw std::runtime_error("Failed to create a camera request");

            if (request->addBuffer(stream, buffer.get()) < 0)
                throw std::runtime_error("Failed to attach a buffer to a camera request");

            handles.push_back(request.get());
            requests.push_back(std::move(request));
        }

        std::cout << "Buffer Count: " << buffers.size() << '\n';

        // frame_seq starts at a random value, so it won't repeat across server restarts in practice.
        std::random_device random;
        const uint64_t firstSeq = (uint64_t{random()} << 32) | random();

        frames = std::make_unique<PendingFrames<libcamera::Request*>>(std::move(handles), firstSeq);
    }

    /*
     * Reset an idle request and give it the current exposure settings, ready to queue.
     */
    void prepareRequest(libcamera::Request* request)
    {
        request->reuse(libcamera::Request::ReuseBuffers);

        // Manual exposure settings
        request->controls().set(libcamera::controls::AeEnable, false);
        request->controls().set(libcamera::controls::ExposureTime, exposureTime);
        request->controls().set(libcamera::controls::AnalogueGain, analogueGain);
    }

    /*
     * Run the camera until it produces a normal frame, before any client can capture.
     *
     * After start(), the Raspberry Pi pipeline marks its first frames as startup frames (FrameStartup)
     * or invalid (FrameError) while its algorithms settle. Those frames are captured here and thrown
     * away, so a client capture never gets one. Every request is queued; each one that comes back
     * before a normal frame has been seen is queued again. Once all have come back, they are idle
     * and go into the pool.
     */
    void warmUp()
    {
        {
            std::lock_guard lock(warmUpMutex);

            warmingUp = true;
            warmUpOutstanding = requests.size();
        }

        std::string failure;

        for (const std::unique_ptr<libcamera::Request>& request : requests)
        {
            prepareRequest(request.get());

            const int ret = camera->queueRequest(request.get());

            if (ret < 0)
            {
                failure = std::format("queueRequest failed: {}", std::strerror(-ret));

                std::lock_guard lock(warmUpMutex);
                warmUpOutstanding--;
            }
        }

        // Wait for every queued request to come back.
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

        // On failure, stop the camera so no request is still queued when Main's members are destroyed.
        if (!failure.empty())
        {
            camera->stop();
            throw std::runtime_error(std::format("Camera warm-up failed: {}", failure));
        }

        warmingUp = false;

        std::cout << std::format("Camera warm-up: {} startup frame(s) discarded\n", warmUpDiscarded);
    }

    // Runs on libcamera's thread, during warmUp().
    void warmUpCallback(libcamera::Request* request)
    {
        std::lock_guard lock(warmUpMutex);

        const bool succeeded = frameSucceeded(*request);

        if (succeeded)
            warmUpSucceeded = true;
        else
            warmUpDiscarded++;

        // Not yet settled: run this request again. Cancelled means the camera is stopping.
        if (!warmUpSucceeded && request->status() != libcamera::Request::RequestCancelled)
        {
            prepareRequest(request);

            if (camera->queueRequest(request) == 0)
                return;
        }

        warmUpOutstanding--;
        warmUpDone.notify_all();
    }

    /*
     * Wait until every pending frame has been delivered, or another shutdown signal arrives.
     * Captures are refused from now on.
     */
    void drain(const sigset_t& signals)
    {
        draining = true;

        size_t reported = SIZE_MAX;

        while (!frames->empty())
        {

            // Progress, whenever the count changes.
            const size_t remaining = frames->pending().size();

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

    void logUndelivered()
    {
        const std::vector<PendingFrames<libcamera::Request*>::Frame> pending = frames->pending();

        std::string ids;

        for (const PendingFrames<libcamera::Request*>::Frame& frame : pending)
            ids += std::format(" {}", frame.image_id);

        std::cout << std::format("Forced exit: {} frame(s) not delivered, image IDs:{}\n", pending.size(), ids);
    }

    // Runs on libcamera's thread. No network I/O here, and nothing may escape into libcamera.
    void requestCallback(libcamera::Request* request)
    {
        try
        {
            // warmingUp only changes while no request is queued, so reading it here is safe.
            if (warmingUp)
            {
                warmUpCallback(request);
                return;
            }

            if (frameSucceeded(*request))
            {
                if (frames->markReady(request))
                    dataServer->frameReady();

                return;
            }

            // Cancelled or failed: no image to send. Its request goes straight back to the pool.
            const std::optional<PendingFrames<libcamera::Request*>::Frame> frame = frames->discard(request);

            if (frame)
            {
                const std::string text = std::format(
                    "ERROR: Frame for image ID {} failed in the camera ({}), it will not be sent",
                    frame->image_id,
                    failureReason(*request));

                std::cout << text << '\n';
                messageServer->send(text);
            }
        }
        catch (const std::exception& e)
        {
            std::cerr << "Error handling completed request: " << e.what() << '\n';
        }
        catch (...)
        {
            std::cerr << "Error handling completed request: unknown exception\n";
        }
    }

    static std::string failureReason(const libcamera::Request& request)
    {
        if (request.status() == libcamera::Request::RequestCancelled)
            return "cancelled";

        for (const auto &[stream, buffer] : request.buffers())
        {
            switch (buffer->metadata().status)
            {
            case libcamera::FrameMetadata::FrameSuccess:   break;
            case libcamera::FrameMetadata::FrameError:     return "frame error";
            case libcamera::FrameMetadata::FrameCancelled: return "frame cancelled";
            case libcamera::FrameMetadata::FrameStartup:   return "startup frame";
            }
        }

        return "unknown";
    }

    static bool frameSucceeded(const libcamera::Request& request)
    {
        if (request.status() != libcamera::Request::RequestComplete)
            return false;

        for (const auto &[stream, buffer] : request.buffers())
        {
            if (buffer->metadata().status != libcamera::FrameMetadata::FrameSuccess)
                return false;
        }

        return true;
    }

    std::string exposureCallback(int exposure)
    {
        exposureTime = exposure;
        return std::format("Set exposure time to {} microseconds", exposureTime);
    }

    std::string analogueGainCallback(float gain)
    {
        analogueGain = gain;
        return std::format("Set analogue gain to {}", analogueGain);
    }

    std::string statusCallback()
    {
        const PendingFrames<libcamera::Request*>::Counts counts = frames->counts();

        return std::format(
            "Buffers: {} capturing, {} ready, {} in flight, {} free (of {})\n"
            "Data client: {}\nExposure: {}us\nGain: {}",
            counts.capturing,
            counts.ready,
            counts.inFlight,
            counts.free,
            frames->capacity(),
            dataServer->connected() ? "connected" : "not connected",
            exposureTime,
            analogueGain);
    }

    std::string captureCallback(uint64_t image_id)
    {
        if (draining)
            return "ERROR: Capture refused: draining for shutdown";

        // Taking a free request and adding the frame to the pending list is one step.
        const std::optional<PendingFrames<libcamera::Request*>::Frame> frame = frames->acquire(image_id);

        if (!frame)
            return std::format("ERROR: Capture refused: all {} camera buffers in use", frames->capacity());

        libcamera::Request* request = frame->handle;

        // The request is idle (it was on the free list), so it is safe to reset and requeue. If the
        // camera doesn't take it, it goes straight back to the pool.
        try
        {
            prepareRequest(request);

            const int ret = camera->queueRequest(request);

            if (ret < 0)
            {
                frames->abandon(request);
                return std::format("ERROR: Capture refused: the camera refused the request ({})", std::strerror(-ret));
            }
        }
        catch (...)
        {
            frames->abandon(request);
            throw;
        }

        if (!dataServer->connected())
            return "Capture requested (no data client connected; frame will be held)";

        return "Capture Requested\n";
    }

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

    auto result = options.parse(argc, argv);

    options.parse_positional({"control", "data"});

    // Help
    if (result.count("help")) {
        std::cout << options.help() << "\n";
        return 0;
    }

    // Get the positional integer (uses default if not provided)
    int control_port = result["control"].as<int>();
    int data_port = result["data"].as<int>();
    int message_port = result["message"].as<int>();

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
        Main main(control_port, message_port, data_port);

        int sig;
        sigwait(&set, &sig);

        std::cout << std::format("{} received, exiting ...\n", sig == SIGINT ? "Ctrl+C (SIGINT)" : "SIGTERM");

        // Deliver what the server holds first; a second signal skips the wait.
        main.drain(set);

    } catch (const std::runtime_error e)
    {
        std::cerr << e.what() << '\n';
    }

}