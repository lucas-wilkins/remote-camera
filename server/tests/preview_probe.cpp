//
// Probe for the preview plan (docs/preview_plan.md): finds out, on the Raspberry Pi, whether the preview mode works
// as planned before any of it is built into the server. Run on the Pi with the camera attached, nothing else
// using it, and the camera pointed at a still, evenly lit scene that isn't overexposed:
//
//     server/build/preview_probe [folder for sample JPEGs]
//
// It goes capture mode -> preview mode -> capture mode, opening the camera afresh for each, as the server would,
// and reports:
//  - each mode's configuration: stream, sensor mode, buffers, field of view;
//  - the camera memory (CMA) each mode uses;
//  - how long each switch takes, from closing one mode to the first good frame in the next;
//  - the preview's frame rate at several exposures, with the exposure capped at the frame period and the gain
//    raised to make up for it;
//  - whether the brightness follows exposure x gain, in the raw frames and in the preview;
//  - the JPEG encoding time and size.
//
// Lines start PASS or FAIL where there is something to judge, and INFO otherwise. Exits non-zero if any fails.
//

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <libcamera/libcamera.h>
#include <turbojpeg.h>


namespace
{

using Clock = std::chrono::steady_clock;

// The preview as planned: 640x480 YUV420 at 40 fps, from the binned 2028x1520 12-bit sensor mode.
constexpr unsigned PREVIEW_WIDTH = 640;
constexpr unsigned PREVIEW_HEIGHT = 480;
constexpr unsigned SENSOR_WIDTH = 2028;
constexpr unsigned SENSOR_HEIGHT = 1520;
constexpr unsigned SENSOR_BIT_DEPTH = 12;
constexpr int64_t FRAME_PERIOD_US = 25000;
constexpr int JPEG_QUALITY = 80;

constexpr int PREVIEW_FRAMES = 80;
constexpr int RAW_FRAMES = 2;
constexpr int MAX_THROWAWAY_FRAMES = 12;
constexpr std::chrono::seconds FRAME_TIMEOUT{10};

// What counts as working.
constexpr double MIN_FPS = 36.0;
constexpr double BRIGHTNESS_TOLERANCE = 0.10;
constexpr double MAX_ENCODE_MS = 12.5;  // half the frame period


struct Settings
{
    int64_t exposureUs = 0;
    float gain = 0.0f;
};


// One completed frame, as the probe needs it.
struct Frame
{
    libcamera::Request* request = nullptr;
    bool good = false;
    std::optional<int64_t> settingsFrom;
    int64_t sensorTimestamp = 0;
    int32_t exposureUs = 0;
    float gain = 0.0f;
    std::optional<int32_t> blackLevel;
    std::optional<libcamera::Rectangle> scalerCrop;
};


int failures = 0;


void pass(bool ok, const std::string& text)
{
    std::cout << (ok ? "PASS  " : "FAIL  ") << text << "\n";

    if (!ok)
        failures++;
}


void info(const std::string& text)
{
    std::cout << "INFO  " << text << "\n";
}


// Free camera memory (CMA) in kB, from /proc/meminfo; 0 if it isn't there.
long cmaFreeKb()
{
    std::ifstream meminfo("/proc/meminfo");
    std::string name;
    long value = 0;
    std::string unit;

    while (meminfo >> name >> value >> unit)
    {
        if (name == "CmaFree:")
            return value;
    }

    return 0;
}


double milliseconds(Clock::duration duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}


bool near(double a, double b, double tolerance)
{
    return std::abs(a - b) <= tolerance * std::max(std::abs(a), std::abs(b));
}


enum class Mode { Capture, Preview };


// The camera opened in one mode, with its buffers mapped once. Opening makes a fresh camera manager, as the
// server's backend does.
class Session
{
public:

    ~Session()
    {
        close();
    }

    std::string open(Mode mode)
    {
        mode_ = mode;

        manager_ = std::make_unique<libcamera::CameraManager>();

        if (const int ret = manager_->start(); ret < 0)
            return std::format("the camera manager failed to start: {}", std::strerror(-ret));

        {
            const std::vector<std::shared_ptr<libcamera::Camera>> cameras = manager_->cameras();

            if (cameras.empty())
                return "no cameras found";

            camera_ = cameras[0];
        }

        if (const int ret = camera_->acquire(); ret < 0)
            return std::format("acquire() failed: {}", std::strerror(-ret));

        acquired_ = true;

        if (std::string error = configure(); !error.empty())
            return error;

        if (std::string error = allocate(); !error.empty())
            return error;

        camera_->requestCompleted.connect(this, &Session::requestCompleted);

        // The preview's frame rate is fixed; capture mode leaves it to the exposure, as the server does.
        libcamera::ControlList startControls(libcamera::controls::controls);

        if (mode_ == Mode::Preview)
            startControls.set(libcamera::controls::FrameDurationLimits, frameLimits());

        if (const int ret = camera_->start(&startControls); ret < 0)
            return std::format("start() failed: {}", std::strerror(-ret));

        started_ = true;

        return "";
    }

    void close()
    {
        if (started_)
            camera_->stop();

        started_ = false;

        if (camera_)
            camera_->requestCompleted.disconnect(this);

        {
            std::lock_guard lock(mutex_);
            completed_.clear();
        }

        idle_.clear();
        requests_.clear();

        for (const auto& [address, length] : mappings_)
            munmap(address, length);

        mappings_.clear();
        planes_.clear();

        allocator_.reset();
        config_.reset();
        stream_ = nullptr;

        if (acquired_)
            camera_->release();

        acquired_ = false;
        camera_.reset();
        manager_.reset();

        queued_ = 0;
    }

    // Queue a request with these settings. Requests are counted in the order they are queued, from 0 at each start,
    // as libcamera numbers them.
    std::string queue(libcamera::Request* request, const Settings& settings)
    {
        request->reuse(libcamera::Request::ReuseBuffers);

        libcamera::ControlList& controls = request->controls();
        controls.set(libcamera::controls::AeEnable, false);
        controls.set(libcamera::controls::ExposureTime, static_cast<int32_t>(settings.exposureUs));
        controls.set(libcamera::controls::AnalogueGain, settings.gain);

        if (mode_ == Mode::Preview)
            controls.set(libcamera::controls::FrameDurationLimits, frameLimits());

        if (const int ret = camera_->queueRequest(request); ret < 0)
            return std::format("queueRequest() failed: {}", std::strerror(-ret));

        queued_++;

        return "";
    }

    // Queue every idle request with these settings. Returns the number the first one will get.
    std::string queueIdle(const Settings& settings, uint64_t& first)
    {
        first = queued_;

        while (!idle_.empty())
        {
            libcamera::Request* request = idle_.front();
            idle_.pop_front();

            if (std::string error = queue(request, settings); !error.empty())
                return error;
        }

        return "";
    }

    // The next completed frame, or nothing after FRAME_TIMEOUT.
    std::optional<Frame> next()
    {
        std::unique_lock lock(mutex_);

        if (!changed_.wait_for(lock, FRAME_TIMEOUT, [this] { return !completed_.empty(); }))
            return std::nullopt;

        libcamera::Request* request = completed_.front();
        completed_.pop_front();

        lock.unlock();

        return describe(request);
    }

    // Hand a frame's request back to be queued again.
    void giveBack(const Frame& frame)
    {
        idle_.push_back(frame.request);
    }

    const libcamera::StreamConfiguration& stream() const
    {
        return config_->at(0);
    }

    std::string sensorMode() const
    {
        if (!config_->sensorConfig)
            return "not reported";

        const libcamera::SensorConfiguration& sensor = *config_->sensorConfig;

        return std::format("{}, {}-bit", sensor.outputSize.toString(), sensor.bitDepth);
    }

    size_t bufferCount() const
    {
        return requests_.size();
    }

    const std::vector<std::span<const uint8_t>>& planes(const libcamera::Request* request) const
    {
        return planes_[request->cookie()];
    }

    std::optional<libcamera::Rectangle> activeArea() const
    {
        const auto areas = camera_->properties().get(libcamera::properties::PixelArrayActiveAreas);

        if (!areas || areas->empty())
            return std::nullopt;

        return (*areas)[0];
    }

    float maxGain() const
    {
        const auto found = camera_->controls().find(&libcamera::controls::AnalogueGain);

        if (found == camera_->controls().end())
            return 1.0f;

        return found->second.max().get<float>();
    }

private:

    // The control's own span type: libcamera::Span in older libcamera, std::span in newer.
    using FrameLimits = decltype(libcamera::controls::FrameDurationLimits)::type;

    static FrameLimits frameLimits()
    {
        static const int64_t limits[2] = {FRAME_PERIOD_US, FRAME_PERIOD_US};

        return FrameLimits(limits);
    }

    std::string configure()
    {
        if (mode_ == Mode::Capture)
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
                sensor.bitDepth = SENSOR_BIT_DEPTH;
                sensor.outputSize = {SENSOR_WIDTH, SENSOR_HEIGHT};
                config_->sensorConfig = sensor;
            }
        }

        if (!config_ || config_->size() != 1)
            return "no configuration with one stream available";

        const libcamera::CameraConfiguration::Status status = config_->validate();

        if (status == libcamera::CameraConfiguration::Invalid)
            return "the configuration is invalid";

        if (status == libcamera::CameraConfiguration::Adjusted)
            info(std::format("the configuration was adjusted to {}", config_->at(0).toString()));

        if (const int ret = camera_->configure(config_.get()); ret < 0)
            return std::format("configure() failed: {}", std::strerror(-ret));

        stream_ = config_->at(0).stream();

        return "";
    }

    std::string allocate()
    {
        allocator_ = std::make_unique<libcamera::FrameBufferAllocator>(camera_);

        if (const int ret = allocator_->allocate(stream_); ret < 0)
            return std::format("buffer allocation failed: {}", std::strerror(-ret));

        const std::vector<std::unique_ptr<libcamera::FrameBuffer>>& buffers = allocator_->buffers(stream_);

        if (buffers.empty())
            return "no buffers were allocated";

        const long pageSize = sysconf(_SC_PAGESIZE);

        for (size_t i = 0; i < buffers.size(); i++)
        {
            std::unique_ptr<libcamera::Request> request = camera_->createRequest(i);

            if (!request)
                return "createRequest() failed";

            if (const int ret = request->addBuffer(stream_, buffers[i].get()); ret < 0)
                return std::format("addBuffer() failed: {}", std::strerror(-ret));

            // Map every plane once, read-only.
            std::vector<std::span<const uint8_t>> planes;

            for (const libcamera::FrameBuffer::Plane& plane : buffers[i]->planes())
            {
                const size_t mapOffset = plane.offset & ~static_cast<size_t>(pageSize - 1);
                const size_t delta = plane.offset - mapOffset;
                const size_t mapLength = delta + plane.length;

                void* address = mmap(nullptr, mapLength, PROT_READ, MAP_SHARED, plane.fd.get(), mapOffset);

                if (address == MAP_FAILED)
                    return std::format("mmap of a buffer failed: {}", std::strerror(errno));

                mappings_.emplace_back(address, mapLength);
                planes.emplace_back(static_cast<const uint8_t*>(address) + delta, plane.length);
            }

            planes_.push_back(std::move(planes));
            idle_.push_back(request.get());
            requests_.push_back(std::move(request));
        }

        return "";
    }

    Frame describe(libcamera::Request* request) const
    {
        Frame frame;
        frame.request = request;
        frame.good = request->status() == libcamera::Request::RequestComplete;

        for (const auto& [stream, buffer] : request->buffers())
        {
            if (buffer->metadata().status != libcamera::FrameMetadata::FrameSuccess)
                frame.good = false;
        }

        const libcamera::ControlList& metadata = request->metadata();

        if (const auto value = metadata.get(libcamera::controls::SensorTimestamp))
            frame.sensorTimestamp = *value;

        if (const auto value = metadata.get(libcamera::controls::ExposureTime))
            frame.exposureUs = *value;

        if (const auto value = metadata.get(libcamera::controls::AnalogueGain))
            frame.gain = *value;

        // In 16-bit units; the same for all four colours on this sensor.
        if (const auto value = metadata.get(libcamera::controls::SensorBlackLevels))
            frame.blackLevel = (*value)[0];

        if (const auto value = metadata.get(libcamera::controls::ScalerCrop))
            frame.scalerCrop = *value;

#ifdef LIBCAMERA_HAS_RPI_VENDOR_CONTROLS_CONTROL_LIST_SEQUENCE
        if (const auto value = metadata.get(libcamera::controls::rpi::ControlListSequence))
            frame.settingsFrom = *value;
#endif

        return frame;
    }

    // Runs on libcamera's thread.
    void requestCompleted(libcamera::Request* request)
    {
        if (request->status() == libcamera::Request::RequestCancelled)
            return;

        {
            std::lock_guard lock(mutex_);
            completed_.push_back(request);
        }

        changed_.notify_all();
    }

    Mode mode_ = Mode::Capture;

    std::unique_ptr<libcamera::CameraManager> manager_;
    std::shared_ptr<libcamera::Camera> camera_;
    bool acquired_ = false;
    bool started_ = false;

    std::unique_ptr<libcamera::CameraConfiguration> config_;
    libcamera::Stream* stream_ = nullptr;
    std::unique_ptr<libcamera::FrameBufferAllocator> allocator_;
    std::vector<std::unique_ptr<libcamera::Request>> requests_;
    std::vector<std::pair<void*, size_t>> mappings_;
    std::vector<std::vector<std::span<const uint8_t>>> planes_;

    std::deque<libcamera::Request*> idle_;
    uint64_t queued_ = 0;

    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<libcamera::Request*> completed_;
};


// Frames with these settings: queues every idle request, throws frames away until one shows the settings applied
// (ControlListSequence; without it, a fixed number), then hands each good frame to use(), until it returns false.
// Every frame's request is queued again. Returns an empty string, or what went wrong.
template <typename Use>
std::string frames(Session& session, const Settings& settings, Use use)
{
    uint64_t first = 0;

    if (std::string error = session.queueIdle(settings, first); !error.empty())
        return error;

    // Request 0 has no earlier request, so it can't show that anything changed.
    first = std::max<uint64_t>(first, 1);

    bool settled = false;
    int thrownAway = 0;

    while (true)
    {
        const std::optional<Frame> frame = session.next();

        if (!frame)
            return std::format("no frame within {} s", FRAME_TIMEOUT.count());

        session.giveBack(*frame);

        if (!settled && frame->good)
        {
            if (frame->settingsFrom)
                settled = static_cast<uint64_t>(*frame->settingsFrom) >= first;
            else
                settled = thrownAway >= 6;
        }

        bool more = true;

        if (settled && frame->good)
            more = use(*frame);
        else if (++thrownAway > MAX_THROWAWAY_FRAMES)
            return std::format("the settings weren't applied after {} frames", MAX_THROWAWAY_FRAMES);

        if (!more)
            return "";

        uint64_t unused = 0;

        if (std::string error = session.queueIdle(settings, unused); !error.empty())
            return error;
    }
}


// The mean of a 12-bit packed raw frame (CSI2P: 3 bytes for 2 pixels), black level taken off, from 0 to 1.
// Every 8th row; all four colours together.
double rawBrightness(const Session& session, const Frame& frame)
{
    const libcamera::StreamConfiguration& cfg = session.stream();
    const std::span<const uint8_t> data = session.planes(frame.request)[0];

    const double black = frame.blackLevel ? *frame.blackLevel / 16.0 : 0.0;
    const double white = 4095.0;

    double sum = 0.0;
    size_t count = 0;

    for (unsigned row = 0; row < cfg.size.height; row += 8)
    {
        const uint8_t* line = data.data() + static_cast<size_t>(row) * cfg.stride;

        for (unsigned pair = 0; pair < cfg.size.width / 2; pair++)
        {
            const uint8_t* p = line + pair * 3;

            sum += (p[0] << 4) | (p[2] & 0x0F);
            sum += (p[1] << 4) | (p[2] >> 4);
            count += 2;
        }
    }

    return (sum / count - black) / (white - black);
}


// The YUV420 planes of a preview frame: libcamera gives either three planes or one with all three in it.
struct Yuv
{
    const uint8_t* planes[3] = {};
    int strides[3] = {};
};


Yuv yuvPlanes(const Session& session, const Frame& frame)
{
    const libcamera::StreamConfiguration& cfg = session.stream();
    const std::vector<std::span<const uint8_t>>& planes = session.planes(frame.request);

    Yuv yuv;
    yuv.strides[0] = static_cast<int>(cfg.stride);
    yuv.strides[1] = yuv.strides[2] = static_cast<int>(cfg.stride / 2);

    if (planes.size() >= 3)
    {
        for (int i = 0; i < 3; i++)
            yuv.planes[i] = planes[i].data();
    }
    else
    {
        yuv.planes[0] = planes[0].data();
        yuv.planes[1] = yuv.planes[0] + static_cast<size_t>(cfg.stride) * cfg.size.height;
        yuv.planes[2] = yuv.planes[1] + static_cast<size_t>(cfg.stride / 2) * (cfg.size.height / 2);
    }

    return yuv;
}


// The mean of the Y plane, from 0 to 1. Every 4th pixel of every 4th row.
double previewBrightness(const Session& session, const Yuv& yuv)
{
    const libcamera::StreamConfiguration& cfg = session.stream();

    double sum = 0.0;
    size_t count = 0;

    for (unsigned row = 0; row < cfg.size.height; row += 4)
    {
        const uint8_t* line = yuv.planes[0] + static_cast<size_t>(row) * yuv.strides[0];

        for (unsigned column = 0; column < cfg.size.width; column += 4)
        {
            sum += line[column];
            count++;
        }
    }

    return sum / count / 255.0;
}


std::string describeSettings(const Settings& settings)
{
    return std::format("{} us at gain {:.2f}", settings.exposureUs, settings.gain);
}


// The preview's own settings for a set exposure and gain: the exposure capped at the frame period, the gain raised
// to make up for it, up to the sensor's maximum.
Settings previewSettings(const Settings& set, float maxGain)
{
    Settings preview;
    preview.exposureUs = std::min(set.exposureUs, FRAME_PERIOD_US);
    preview.gain = std::min(maxGain, set.gain * static_cast<float>(set.exposureUs) / static_cast<float>(preview.exposureUs));

    return preview;
}


// Open a mode, timing it to the first good frame. Prints the configuration and memory.
std::string openMode(Session& session, Mode mode, long cmaBaselineKb, const Settings& settings, const std::string& name)
{
    const Clock::time_point start = Clock::now();

    if (std::string error = session.open(mode); !error.empty())
        return error;

    const Clock::time_point opened = Clock::now();

    uint64_t first = 0;

    if (std::string error = session.queueIdle(settings, first); !error.empty())
        return error;

    // Up to the first good frame.
    while (true)
    {
        const std::optional<Frame> frame = session.next();

        if (!frame)
            return std::format("no frame within {} s of starting", FRAME_TIMEOUT.count());

        session.giveBack(*frame);

        if (frame->good)
            break;

        if (std::string error = session.queueIdle(settings, first); !error.empty())
            return error;
    }

    const Clock::time_point firstFrame = Clock::now();

    const libcamera::StreamConfiguration& cfg = session.stream();

    info(std::format("{}: stream {}, stride {}, colour space {}, {} buffers; sensor mode {}", name, cfg.toString(),
        cfg.stride, cfg.colorSpace ? cfg.colorSpace->toString() : "not set", session.bufferCount(), session.sensorMode()));

    info(std::format("{}: opened in {:.0f} ms, first good frame {:.0f} ms after that", name,
        milliseconds(opened - start), milliseconds(firstFrame - opened)));

    if (const long free = cmaFreeKb(); cmaBaselineKb > 0)
        info(std::format("{}: camera memory (CMA) in use {:.1f} MB", name, (cmaBaselineKb - free) / 1024.0));

    return "";
}


// Capture mode: the raw brightness at each setting, the mean of RAW_FRAMES frames.
std::string measureRaw(Session& session, const std::vector<Settings>& settings, std::vector<double>& brightness)
{
    for (const Settings& setting : settings)
    {
        double sum = 0.0;
        int count = 0;
        Frame last;

        const std::string error = frames(session, setting, [&](const Frame& frame)
        {
            sum += rawBrightness(session, frame);
            last = frame;

            return ++count < RAW_FRAMES;
        });

        if (!error.empty())
            return std::format("at {}: {}", describeSettings(setting), error);

        brightness.push_back(sum / count);

        info(std::format("capture at {}: raw brightness {:.4f} (taken with {} us at gain {:.2f}; black level {})",
            describeSettings(setting), brightness.back(), last.exposureUs, last.gain,
            last.blackLevel ? std::format("{}", *last.blackLevel / 16) : "not reported"));
    }

    return "";
}


struct PreviewResult
{
    double fps = 0.0;
    double brightness = 0.0;
    int32_t exposureUs = 0;
    float gain = 0.0f;
};


// Encoding times, in ms.
struct Timing
{
    double total = 0.0;
    double most = 0.0;
    int count = 0;

    void add(double ms)
    {
        total += ms;
        most = std::max(most, ms);
        count++;
    }

    double mean() const
    {
        return count > 0 ? total / count : 0.0;
    }
};


// Preview mode: PREVIEW_FRAMES frames at one setting, each encoded to JPEG. Alternate frames are encoded straight
// from the camera's buffer, and from a copy in ordinary memory, to show whether reading the camera's memory is
// what takes the time.
std::string measurePreview(Session& session, tjhandle encoder, const Settings& set, float maxGain,
                           const std::string& sampleFolder, int index, PreviewResult& result)
{
    const Settings preview = previewSettings(set, maxGain);
    const libcamera::StreamConfiguration& cfg = session.stream();

    // Room for one frame's three planes.
    const size_t planeBytes[3] = {
        static_cast<size_t>(cfg.stride) * cfg.size.height,
        static_cast<size_t>(cfg.stride / 2) * (cfg.size.height / 2),
        static_cast<size_t>(cfg.stride / 2) * (cfg.size.height / 2),
    };

    std::vector<uint8_t> copy(planeBytes[0] + planeBytes[1] + planeBytes[2]);

    std::vector<int64_t> timestamps;
    double brightness = 0.0;
    Timing direct;
    Timing copying;
    Timing fromCopy;
    size_t jpegBytes = 0;
    Frame last;
    std::string encodeError;

    const std::string error = frames(session, preview, [&](const Frame& frame)
    {
        const Yuv mapped = yuvPlanes(session, frame);
        Yuv source = mapped;

        const bool copied = timestamps.size() % 2 == 1;

        // Odd frames: copied into ordinary memory first, timed.
        if (copied)
        {
            const Clock::time_point start = Clock::now();

            uint8_t* to = copy.data();

            for (int i = 0; i < 3; i++)
            {
                std::memcpy(to, mapped.planes[i], planeBytes[i]);
                source.planes[i] = to;
                to += planeBytes[i];
            }

            copying.add(milliseconds(Clock::now() - start));
        }

        // Encode, timed.
        unsigned char* jpeg = nullptr;
        unsigned long length = 0;

        const Clock::time_point start = Clock::now();

        const int ret = tjCompressFromYUVPlanes(encoder, source.planes, static_cast<int>(cfg.size.width), source.strides,
            static_cast<int>(cfg.size.height), TJSAMP_420, &jpeg, &length, JPEG_QUALITY, TJFLAG_FASTDCT);

        const double ms = milliseconds(Clock::now() - start);

        if (ret != 0)
        {
            encodeError = tjGetErrorStr2(encoder);
            tjFree(jpeg);

            return false;
        }

        (copied ? fromCopy : direct).add(ms);
        jpegBytes += length;

        timestamps.push_back(frame.sensorTimestamp);
        brightness += previewBrightness(session, source);
        last = frame;

        // One sample per setting, to look at.
        if (!sampleFolder.empty() && timestamps.size() == 1)
        {
            std::ofstream out(std::format("{}/preview_{}.jpg", sampleFolder, index), std::ios::binary);
            out.write(reinterpret_cast<const char*>(jpeg), static_cast<std::streamsize>(length));
        }

        tjFree(jpeg);

        return static_cast<int>(timestamps.size()) < PREVIEW_FRAMES;
    });

    if (!encodeError.empty())
        return std::format("JPEG encoding failed: {}", encodeError);

    if (!error.empty())
        return error;

    // The frame rate from the sensor's timestamps, so the probe's own work doesn't count.
    const int count = static_cast<int>(timestamps.size());
    const double seconds = (timestamps.back() - timestamps.front()) / 1e9;

    result.fps = seconds > 0 ? (count - 1) / seconds : 0.0;
    result.brightness = brightness / count;
    result.exposureUs = last.exposureUs;
    result.gain = last.gain;

    info(std::format("preview for {}: asked {}; taken with {} us at gain {:.2f}; {:.1f} fps; brightness (Y) {:.4f}; "
        "JPEG {:.1f} KB{}", describeSettings(set), describeSettings(preview), last.exposureUs, last.gain, result.fps,
        result.brightness, jpegBytes / 1024.0 / count,
        last.scalerCrop ? std::format("; crop {}", last.scalerCrop->toString()) : ""));

    info(std::format("encoding: from the camera's buffer {:.2f} ms (at most {:.2f}); copied first {:.2f} ms to copy "
        "(at most {:.2f}) + {:.2f} ms to encode (at most {:.2f})", direct.mean(), direct.most, copying.mean(),
        copying.most, fromCopy.mean(), fromCopy.most));

    pass(result.fps >= MIN_FPS, std::format("preview for {} runs at {:.1f} fps (at least {:.0f})", describeSettings(set),
        result.fps, MIN_FPS));

    const double best = std::min(direct.mean(), copying.mean() + fromCopy.mean());

    pass(best <= MAX_ENCODE_MS, std::format("JPEG encoding, the faster way, takes {:.2f} ms a frame on average (at most {:.1f})",
        best, MAX_ENCODE_MS));

    return "";
}


// Whether the preview shows the whole sensor, as captures do.
void checkFieldOfView(Session& session)
{
    const std::optional<libcamera::Rectangle> active = session.activeArea();

    std::optional<libcamera::Rectangle> crop;

    const std::string error = frames(session, Settings{10000, 1.0f}, [&](const Frame& frame)
    {
        crop = frame.scalerCrop;

        return false;
    });

    if (!error.empty() || !crop || !active)
    {
        pass(false, std::format("preview field of view: {}", !error.empty() ? error : "the crop or the active area isn't reported"));
        return;
    }

    // The 4:3 preview of the 4:3 sensor should use all of it, give or take a few pixels of alignment.
    const bool whole = crop->width >= active->width * 0.99 && crop->height >= active->height * 0.99;

    pass(whole, std::format("the preview shows the whole sensor: crop {}, active area {}", crop->toString(),
        active->toString()));
}

}


int main(int argc, char** argv)
{
    const std::string sampleFolder = argc > 1 ? argv[1] : "";

    const long cmaBaselineKb = cmaFreeKb();

    info(std::format("free camera memory (CMA) before opening: {:.1f} MB", cmaBaselineKb / 1024.0));

    // Pairs with the same exposure x gain: 20 ms x 2 and 10 ms x 4; 100 ms x 2 and 25 ms x 8.
    const std::vector<Settings> rawSettings = {{20000, 2.0f}, {10000, 4.0f}, {100000, 2.0f}, {25000, 8.0f}};

    // The preview at a short exposure, the pair above, and one longer than the frame period.
    const std::vector<Settings> previewSet = {{5000, 2.0f}, {20000, 2.0f}, {10000, 4.0f}, {100000, 2.0f}};

    std::vector<double> rawBefore;
    std::vector<PreviewResult> previews;

    Session session;

    // Capture mode.
    if (std::string error = openMode(session, Mode::Capture, cmaBaselineKb, rawSettings[0], "capture mode"); !error.empty())
    {
        pass(false, std::format("capture mode opens: {}", error));
        return 1;
    }

    if (std::string error = measureRaw(session, rawSettings, rawBefore); !error.empty())
        pass(false, std::format("capture mode frames: {}", error));

    // Capture -> preview.
    const Clock::time_point toPreview = Clock::now();

    session.close();

    info(std::format("capture mode closed in {:.0f} ms", milliseconds(Clock::now() - toPreview)));

    if (std::string error = openMode(session, Mode::Preview, cmaBaselineKb, Settings{10000, 1.0f}, "preview mode"); !error.empty())
    {
        pass(false, std::format("preview mode opens: {}", error));
        return 1;
    }

    info(std::format("capture -> preview took {:.0f} ms to the first good frame", milliseconds(Clock::now() - toPreview)));

    const libcamera::StreamConfiguration& cfg = session.stream();

    pass(cfg.size.width == PREVIEW_WIDTH && cfg.size.height == PREVIEW_HEIGHT && cfg.pixelFormat == libcamera::formats::YUV420,
        std::format("the preview stream is {}x{} YUV420: {}", PREVIEW_WIDTH, PREVIEW_HEIGHT, cfg.toString()));

    checkFieldOfView(session);

    const float maxGain = session.maxGain();

    info(std::format("the sensor's maximum analogue gain is {:.2f}", maxGain));

    tjhandle encoder = tjInitCompress();

    if (!encoder)
    {
        pass(false, "libjpeg-turbo starts");
        return 1;
    }

    for (size_t i = 0; i < previewSet.size(); i++)
    {
        PreviewResult result;

        if (std::string error = measurePreview(session, encoder, previewSet[i], maxGain, sampleFolder, static_cast<int>(i), result);
            !error.empty())
        {
            pass(false, std::format("preview for {}: {}", describeSettings(previewSet[i]), error));
        }

        previews.push_back(result);
    }

    tjDestroy(encoder);

    // Preview -> capture.
    const Clock::time_point toCapture = Clock::now();

    session.close();

    if (std::string error = openMode(session, Mode::Capture, cmaBaselineKb, rawSettings[0], "capture mode again"); !error.empty())
    {
        pass(false, std::format("capture mode opens again: {}", error));
        return 1;
    }

    info(std::format("preview -> capture took {:.0f} ms to the first good frame", milliseconds(Clock::now() - toCapture)));

    std::vector<double> rawAfter;

    if (std::string error = measureRaw(session, {rawSettings[0]}, rawAfter); !error.empty())
        pass(false, std::format("capture mode frames after the preview: {}", error));

    session.close();

    // Brightness follows exposure x gain.
    if (rawBefore.size() == rawSettings.size())
    {
        pass(near(rawBefore[0], rawBefore[1], BRIGHTNESS_TOLERANCE), std::format(
            "raw: 20 ms x 2 and 10 ms x 4 are as bright: {:.4f} and {:.4f}", rawBefore[0], rawBefore[1]));

        pass(near(rawBefore[2], rawBefore[3], BRIGHTNESS_TOLERANCE), std::format(
            "raw: 100 ms x 2 and 25 ms x 8 are as bright (the preview's cap and gain): {:.4f} and {:.4f}",
            rawBefore[2], rawBefore[3]));
    }

    if (previews.size() == previewSet.size())
    {
        pass(near(previews[1].brightness, previews[2].brightness, BRIGHTNESS_TOLERANCE), std::format(
            "preview: 20 ms x 2 and 10 ms x 4 are as bright: {:.4f} and {:.4f}", previews[1].brightness,
            previews[2].brightness));

        const Settings expected = previewSettings(previewSet[3], maxGain);

        pass(previews[3].exposureUs <= FRAME_PERIOD_US && near(previews[3].gain, expected.gain, 0.05), std::format(
            "preview for 100 ms x 2 is taken at {} us x {:.2f} (expected at most {} us x {:.2f})", previews[3].exposureUs,
            previews[3].gain, FRAME_PERIOD_US, expected.gain));
    }

    if (!rawBefore.empty() && !rawAfter.empty())
    {
        pass(near(rawBefore[0], rawAfter[0], BRIGHTNESS_TOLERANCE), std::format(
            "raw at 20 ms x 2 is the same after the preview: {:.4f} and {:.4f}", rawBefore[0], rawAfter[0]));
    }

    std::cout << std::format("\n{}\n", failures == 0 ? "all passed" : std::format("{} failed", failures));

    return failures == 0 ? 0 : 1;
}
