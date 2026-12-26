//
// SimBackend: a camera thread that completes queued buffers in order, after their exposure time.
//

#include "sim_backend.h"

#include <chrono>
#include <cstring>
#include <format>


SimBackend::SimBackend(SimOptions options) : options_(options) {}


SimBackend::~SimBackend()
{
    stop();
    close();
}


std::string SimBackend::open()
{
    opens_++;

    if (opens_ <= options_.failOpens)
        return "simulated failure to open the camera";

    // Buffers, mapped (here, plain memory) for as long as the camera is open.
    memory_.assign(options_.buffers, std::vector<std::byte>(options_.frameBytes));

    for (const std::vector<std::byte>& buffer : memory_)
        planes_.push_back({std::span<const std::byte>(buffer.data(), buffer.size())});

    framesSinceOpen_ = 0;

    // A new open: the sensor takes the first request's settings at once.
    requested_.clear();
    sensor_ = Requested{};

    {
        std::lock_guard lock(mutex_);

        running_ = true;
        disconnected_ = false;
    }

    thread_ = std::thread([this] { run(); });

    return "";
}


void SimBackend::stop()
{
    std::deque<Queued> cancelled;

    {
        std::lock_guard lock(mutex_);

        if (!running_)
            return;

        running_ = false;
        cancelled.swap(queue_);

        // As in libcamera: after a disconnect the camera has already stopped running, and what was
        // still queued never comes back.
        if (disconnected_)
            cancelled.clear();
    }

    changed_.notify_all();

    // A frame being exposed completes first; then the rest come back cancelled, inside stop().
    if (thread_.joinable())
        thread_.join();

    for (const Queued& queued : cancelled)
    {
        Completion completion;
        completion.buffer = queued.buffer;
        completion.result = FrameResult::Cancelled;

        onComplete(completion);
    }
}


void SimBackend::close()
{
    planes_.clear();
    memory_.clear();
}


std::string SimBackend::queue(int buffer, const FrameSettings& settings)
{
    if (buffer < 0 || static_cast<size_t>(buffer) >= memory_.size())
        return std::format("no buffer {}", buffer);

    {
        std::lock_guard lock(mutex_);

        if (disconnected_)
            return "the camera has been disconnected";

        if (!running_)
            return "the camera is not running";

        queue_.push_back({buffer, settings});
    }

    changed_.notify_all();

    return "";
}


size_t SimBackend::bufferCount() const
{
    return memory_.size();
}


const std::vector<std::span<const std::byte>>& SimBackend::planes(int buffer) const
{
    return planes_[buffer];
}


StreamFormat SimBackend::format() const
{
    // DRM fourcc "RGGB": 8-bit Bayer, linear (modifier 0).
    constexpr uint32_t RGGB = 'R' | ('G' << 8) | ('G' << 16) | (uint32_t{'B'} << 24);

    const uint32_t rows = static_cast<uint32_t>((options_.frameBytes + SIM_STRIDE - 1) / SIM_STRIDE);

    return StreamFormat{SIM_STRIDE, rows, SIM_STRIDE, RGGB, 0};
}


std::string SimBackend::description() const
{
    return std::format("simulated camera, {} bytes per frame, {} buffers", options_.frameBytes, options_.buffers);
}


// The camera thread.
void SimBackend::run()
{
    while (true)
    {
        Queued next;

        {
            std::unique_lock lock(mutex_);

            changed_.wait(lock, [this] { return !running_ || (!queue_.empty() && !disconnected_); });

            if (!running_)
                return;

            next = queue_.front();
            queue_.pop_front();
        }

        // The settings the sensor actually runs at: those asked for settingsDelay frames ago. Requests
        // are numbered in the order they are taken, which is the order they were queued.
        const Requested asked{next.settings, static_cast<uint64_t>(framesSinceOpen_)};

        if (framesSinceOpen_ == 0)
            sensor_ = asked;

        requested_.push_back(asked);

        if (requested_.size() > static_cast<size_t>(std::max(options_.settingsDelay, 0)))
        {
            sensor_ = requested_.front();
            requested_.pop_front();
        }

        // The exposure.
        std::this_thread::sleep_for(std::chrono::microseconds(std::max<int64_t>(sensor_.settings.exposureUs, 0)));

        framesSinceOpen_++;

        // The frame's outcome.
        Completion completion;
        completion.buffer = next.buffer;
        completion.result = FrameResult::Ok;
        completion.request = asked.request;

        const int afterStartup = framesSinceOpen_ - options_.startupFrames;

        if (afterStartup <= 0)
            completion.result = FrameResult::Startup;
        else if (options_.failEvery > 0 && afterStartup % options_.failEvery == 0)
            completion.result = FrameResult::Error;

        fill(next.buffer, next.settings.image_id);

        completion.info.bytesused = static_cast<uint32_t>(options_.frameBytes);
        completion.info.exposure = sensor_.settings.exposureUs;
        completion.info.gain = sensor_.settings.gain;
        completion.info.frameDuration = sensor_.settings.exposureUs;

        if (options_.reportSettingsFrom)
            completion.info.settingsFrom = sensor_.request;
        completion.info.timestamp = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());

        onComplete(completion);

        // A disconnect: no more frames, and what is still queued never comes back.
        if (options_.disconnectAfterImage > 0 && next.settings.image_id == options_.disconnectAfterImage)
        {
            {
                std::lock_guard lock(mutex_);
                disconnected_ = true;
            }

            onDisconnect();
        }
    }
}


void SimBackend::fill(int buffer, uint64_t image_id)
{
    std::vector<std::byte>& memory = memory_[buffer];

    for (size_t i = 0; i < memory.size(); i++)
        memory[i] = static_cast<std::byte>(i & 0xff);

    std::memcpy(memory.data(), &image_id, std::min(sizeof(image_id), memory.size()));
}
