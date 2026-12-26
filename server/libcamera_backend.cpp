//
// LibcameraBackend: every libcamera call is checked, and a failure is returned as text.
//

#include "libcamera_backend.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>
#include <iostream>

#include <libcamera/control_ids.h>
#include <libcamera/framebuffer.h>


LibcameraBackend::LibcameraBackend() = default;


LibcameraBackend::~LibcameraBackend()
{
    stop();
    close();
}


std::string LibcameraBackend::open(CameraMode mode)
{
    mode_ = mode;

    // Anything that fails below undoes what was done before it.
    auto fail = [this](std::string reason)
    {
        stop();
        close();

        return reason;
    };

    // A fresh camera manager for every open, so the sensor is set up as it is now (see cameraManager_).
    cameraManager_ = std::make_unique<libcamera::CameraManager>();

    if (const int ret = cameraManager_->start(); ret < 0)
        return fail(std::format("the camera manager failed to start: {}", std::strerror(-ret)));

    // Find the camera. The list is dropped straight away: close() destroys the manager, and nothing but
    // camera_ (which close() resets first) may still refer to one of its cameras by then.
    {
        const std::vector<std::shared_ptr<libcamera::Camera>> cameras = cameraManager_->cameras();

        if (!cameras.empty())
            camera_ = cameras[0];
    }

    if (!camera_)
        return fail("no cameras found");

    // Acquire it.
    if (const int ret = camera_->acquire(); ret < 0)
        return fail(std::format("acquire() failed: {}", std::strerror(-ret)));

    acquired_ = true;

    // Configure it for the mode.
    if (std::string error = configure(); !error.empty())
        return fail(error);

    const libcamera::StreamConfiguration& cfg = config_->at(0);
    stream_ = cfg.stream();

    // The highest gain the preview may raise to.
    if (const auto found = camera_->controls().find(&libcamera::controls::AnalogueGain); found != camera_->controls().end())
        maxGain_ = found->second.max().get<float>();

    // Buffers, one request per buffer, and the buffers mapped once.
    allocator_ = std::make_unique<libcamera::FrameBufferAllocator>(camera_);

    if (const int ret = allocator_->allocate(stream_); ret < 0)
        return fail(std::format("buffer allocation failed: {}", std::strerror(-ret)));

    const std::vector<std::unique_ptr<libcamera::FrameBuffer>>& buffers = allocator_->buffers(stream_);

    if (buffers.empty())
        return fail("no buffers were allocated");

    for (size_t i = 0; i < buffers.size(); i++)
    {
        std::unique_ptr<libcamera::Request> request = camera_->createRequest(i);

        if (!request)
            return fail("createRequest() failed");

        if (const int ret = request->addBuffer(stream_, buffers[i].get()); ret < 0)
            return fail(std::format("addBuffer() failed: {}", std::strerror(-ret)));

        requests_.push_back(std::move(request));
    }

    if (std::string error = mapBuffers(); !error.empty())
        return fail(error);

    // Signals, then start.
    camera_->requestCompleted.connect(this, &LibcameraBackend::requestCompleted);
    camera_->disconnected.connect(this, &LibcameraBackend::disconnected);

    delivering_ = true;

    libcamera::ControlList startControls(libcamera::controls::controls);
    addControls(startControls);

    if (const int ret = camera_->start(&startControls); ret < 0)
    {
        delivering_ = false;
        return fail(std::format("start() failed: {}", std::strerror(-ret)));
    }

    started_ = true;

    format_ = StreamFormat{
        cfg.size.width,
        cfg.size.height,
        cfg.stride,
        cfg.pixelFormat.fourcc(),
        cfg.pixelFormat.modifier(),
    };

    description_ = std::format("{}: {} x {}, {} (fourcc 0x{:08X}, modifier 0x{:016X}), stride {}, {} buffers",
        mode_ == CameraMode::Preview ? "preview mode" : "capture mode", cfg.size.width, cfg.size.height,
        cfg.pixelFormat.toString(), format_.pixelFormat, format_.modifier, cfg.stride, buffers.size());

    return "";
}


/*
 * Capture mode: the one raw stream. Preview mode: one 640x480 YUV420 stream from the binned sensor mode,
 * which keeps the whole field of view.
 */
std::string LibcameraBackend::configure()
{
    if (mode_ == CameraMode::Capture)
    {
        config_ = camera_->generateConfiguration({libcamera::StreamRole::Raw});
    }
    else
    {
        config_ = camera_->generateConfiguration({libcamera::StreamRole::Viewfinder});

        if (config_ && config_->size() == 1)
        {
            libcamera::StreamConfiguration& cfg = config_->at(0);
            cfg.pixelFormat = libcamera::formats::YUV420;
            cfg.size = {PREVIEW_WIDTH, PREVIEW_HEIGHT};

            libcamera::SensorConfiguration sensor;
            sensor.bitDepth = PREVIEW_SENSOR_BIT_DEPTH;
            sensor.outputSize = {PREVIEW_SENSOR_WIDTH, PREVIEW_SENSOR_HEIGHT};
            config_->sensorConfig = sensor;
        }
    }

    if (!config_ || config_->size() != 1)
        return mode_ == CameraMode::Capture ? "no raw configuration available" : "no preview configuration available";

    const libcamera::CameraConfiguration::Status status = config_->validate();

    if (status == libcamera::CameraConfiguration::Invalid)
        return "the configuration is invalid";

    if (status == libcamera::CameraConfiguration::Adjusted)
        std::cout << std::format("Configuration was adjusted to {}\n", config_->at(0).toString());

    // The preview must be exactly what was asked for: the rest of the server relies on its size and format.
    if (mode_ == CameraMode::Preview)
    {
        const libcamera::StreamConfiguration& cfg = config_->at(0);

        if (cfg.size.width != PREVIEW_WIDTH || cfg.size.height != PREVIEW_HEIGHT || cfg.pixelFormat != libcamera::formats::YUV420)
            return std::format("the preview configuration was adjusted to {}", cfg.toString());
    }

    if (const int ret = camera_->configure(config_.get()); ret < 0)
        return std::format("configure() failed: {}", std::strerror(-ret));

    return "";
}


/*
 * Controls every request carries, and start() too. Preview mode fixes the frame rate.
 */
void LibcameraBackend::addControls(libcamera::ControlList& controls) const
{
    if (mode_ != CameraMode::Preview)
        return;

    // The control's own span type: libcamera::Span in older libcamera, std::span in newer.
    using FrameLimits = decltype(libcamera::controls::FrameDurationLimits)::type;

    static const int64_t limits[2] = {PREVIEW_FRAME_PERIOD_US, PREVIEW_FRAME_PERIOD_US};

    controls.set(libcamera::controls::FrameDurationLimits, FrameLimits(limits));
}


/*
 * Map every plane of every buffer, read-only. A preview buffer may come as one plane holding all three; it
 * is split, so the rest of the server always sees Y, U and V.
 */
std::string LibcameraBackend::mapBuffers()
{
    const long pageSize = sysconf(_SC_PAGESIZE);
    const libcamera::StreamConfiguration& cfg = config_->at(0);

    for (const std::unique_ptr<libcamera::FrameBuffer>& buffer : allocator_->buffers(stream_))
    {
        std::vector<std::span<const std::byte>> planes;

        for (const libcamera::FrameBuffer::Plane& plane : buffer->planes())
        {
            const size_t mapOffset = plane.offset & ~static_cast<size_t>(pageSize - 1);
            const size_t delta = plane.offset - mapOffset;
            const size_t mapLength = delta + plane.length;

            void* address = mmap(nullptr, mapLength, PROT_READ, MAP_SHARED, plane.fd.get(), mapOffset);

            if (address == MAP_FAILED)
                return std::format("mmap of a buffer failed: {}", std::strerror(errno));

            mappings_.push_back({address, mapLength});
            planes.emplace_back(static_cast<const std::byte*>(address) + delta, plane.length);
        }

        if (mode_ == CameraMode::Preview && planes.size() == 1)
        {
            const size_t ySize = static_cast<size_t>(cfg.stride) * cfg.size.height;
            const size_t cSize = static_cast<size_t>(cfg.stride / 2) * (cfg.size.height / 2);

            const std::span<const std::byte> all = planes[0];

            if (all.size() < ySize + 2 * cSize)
                return std::format("a preview buffer is {} bytes, too small for 640x480 YUV420", all.size());

            planes = {all.subspan(0, ySize), all.subspan(ySize, cSize), all.subspan(ySize + cSize, cSize)};
        }

        if (mode_ == CameraMode::Preview && planes.size() != 3)
            return std::format("a preview buffer has {} planes, not 3", planes.size());

        planes_.push_back(std::move(planes));
    }

    return "";
}


void LibcameraBackend::stop()
{
    if (!started_)
        return;

    // Requests still queued complete as cancelled, inside stop(). After a disconnect libcamera has already
    // left the running state, so its stop() does nothing and those requests never complete.
    if (const int ret = camera_->stop(); ret < 0)
        std::cerr << std::format("Camera stop() failed: {}\n", std::strerror(-ret));

    // Anything that still arrives is too late: the server has written those frames off.
    delivering_ = false;
    started_ = false;
}


void LibcameraBackend::close()
{
    if (camera_)
    {
        camera_->requestCompleted.disconnect(this);
        camera_->disconnected.disconnect(this);
    }

    // Requests before the buffers they point at, and the buffers before the camera is released. After a
    // disconnect some requests may still be queued in libcamera; destroying one cancels it through the
    // camera, which is still alive here.
    requests_.clear();

    for (const Mapping& mapping : mappings_)
        munmap(mapping.address, mapping.length);

    mappings_.clear();
    planes_.clear();

    allocator_.reset();
    config_.reset();
    stream_ = nullptr;

    if (acquired_)
        camera_->release();

    acquired_ = false;
    camera_.reset();

    // The manager last, once nothing refers to its camera. Its destructor stops it if it was started.
    cameraManager_.reset();

    format_ = StreamFormat{};
    description_.clear();
    maxGain_ = 1.0f;
}


std::string LibcameraBackend::queue(int buffer, const FrameSettings& settings)
{
    if (buffer < 0 || static_cast<size_t>(buffer) >= requests_.size())
        return std::format("no buffer {}", buffer);

    libcamera::Request* request = requests_[buffer].get();

    // The request is idle, so it is safe to reset and requeue.
    request->reuse(libcamera::Request::ReuseBuffers);

    // Manual exposure settings; the preview's own, worked out from them, in preview mode.
    const FrameSettings used = mode_ == CameraMode::Preview ? previewSettings(settings, maxGain_) : settings;

    request->controls().set(libcamera::controls::AeEnable, false);
    request->controls().set(libcamera::controls::ExposureTime, static_cast<int32_t>(used.exposureUs));
    request->controls().set(libcamera::controls::AnalogueGain, used.gain);

    addControls(request->controls());

    if (const int ret = camera_->queueRequest(request); ret < 0)
        return std::format("queueRequest() failed: {}", std::strerror(-ret));

    return "";
}


CameraMode LibcameraBackend::mode() const
{
    return mode_;
}


size_t LibcameraBackend::bufferCount() const
{
    return requests_.size();
}


const std::vector<std::span<const std::byte>>& LibcameraBackend::planes(int buffer) const
{
    return planes_[buffer];
}


StreamFormat LibcameraBackend::format() const
{
    return format_;
}


std::string LibcameraBackend::description() const
{
    return description_;
}


// Runs on libcamera's thread.
void LibcameraBackend::requestCompleted(libcamera::Request* request)
{
    if (!delivering_)
        return;

    Completion completion;
    completion.buffer = static_cast<int>(request->cookie());
    completion.result = FrameResult::Ok;

    if (request->status() == libcamera::Request::RequestCancelled)
        completion.result = FrameResult::Cancelled;

    // The frame's own status, and its size.
    for (const auto& [stream, buffer] : request->buffers())
    {
        const libcamera::FrameMetadata& frameMetadata = buffer->metadata();

        switch (frameMetadata.status)
        {
        case libcamera::FrameMetadata::FrameSuccess:
            break;

        case libcamera::FrameMetadata::FrameStartup:
            if (completion.result == FrameResult::Ok)
                completion.result = FrameResult::Startup;
            break;

        case libcamera::FrameMetadata::FrameError:
            if (completion.result != FrameResult::Cancelled)
                completion.result = FrameResult::Error;
            break;

        case libcamera::FrameMetadata::FrameCancelled:
            completion.result = FrameResult::Cancelled;
            break;
        }

        for (const libcamera::FrameMetadata::Plane& plane : frameMetadata.planes())
            completion.info.bytesused += plane.bytesused;
    }

    // Metadata that may be missing is left at 0.
    const libcamera::ControlList& metadata = request->metadata();

    if (const auto value = metadata.get(libcamera::controls::FrameWallClock))
        completion.info.timestamp = *value;

    if (const auto value = metadata.get(libcamera::controls::FrameDuration))
        completion.info.frameDuration = *value;

    if (const auto value = metadata.get(libcamera::controls::ExposureTime))
        completion.info.exposure = *value;

    if (const auto value = metadata.get(libcamera::controls::AnalogueGain))
        completion.info.gain = *value;

    completion.request = request->sequence();

    // Which request's exposure and gain this frame was taken with. Only the Raspberry Pi pipeline
    // reports it; headers without its controls (e.g. the PC's compile check) leave it unknown.
#ifdef LIBCAMERA_HAS_RPI_VENDOR_CONTROLS_CONTROL_LIST_SEQUENCE
    if (const auto value = metadata.get(libcamera::controls::rpi::ControlListSequence))
        completion.info.settingsFrom = static_cast<uint64_t>(*value);
#endif

    onComplete(completion);
}


// Runs on libcamera's thread.
void LibcameraBackend::disconnected()
{
    onDisconnect();
}
