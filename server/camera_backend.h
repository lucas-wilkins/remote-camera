//
// The camera, as the rest of the server sees it (principle 7): a fixed set of buffers, numbered
// 0 .. bufferCount() - 1, each mapped into memory for as long as the camera is open. A buffer is
// queued for one frame and comes back through the completion callback.
//
// LibcameraBackend (libcamera_backend.h) is the real camera; SimBackend (sim_backend.h) makes
// synthetic frames for testing on the PC.
//
// Threads: open(), stop() and close() are called by one thread at a time. queue() may be called from
// any thread, including from inside the completion callback, while the camera is open. Callbacks
// run on the backend's own thread, and inside stop() for frames it cancels.
//

#ifndef CAMERA_BACKEND_H
#define CAMERA_BACKEND_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>


struct FrameSettings
{
    int64_t exposureUs = 0;
    float gain = 0.0f;
    uint64_t image_id = 0;   // only used by SimBackend, to write into its test pattern
};


struct FrameInfo
{
    uint64_t timestamp = 0;      // wall clock, ns, 0 if unknown
    int64_t frameDuration = 0;   // us, 0 if unknown
    int64_t exposure = 0;        // us, 0 if unknown
    float gain = 0.0f;           // analogue gain actually used, 0 if unknown
    uint32_t bytesused = 0;

    // The request whose exposure and gain this frame was taken with (its Completion::request), if the
    // camera reports it. libcamera's Raspberry Pi pipeline does (controls::rpi::ControlListSequence).
    std::optional<uint64_t> settingsFrom;
};


// The layout of every frame, from the stream configuration.
struct StreamFormat
{
    uint32_t width = 0;          // pixels
    uint32_t height = 0;         // rows
    uint32_t stride = 0;         // bytes per row, including padding
    uint32_t pixelFormat = 0;    // DRM fourcc
    uint64_t modifier = 0;       // DRM format modifier
};


enum class FrameResult
{
    Ok,
    Startup,     // captured, but the camera's algorithms are still settling
    Error,       // the data is corrupted or missing
    Cancelled,   // the camera stopped before the frame completed
};


struct Completion
{
    int buffer = -1;
    FrameResult result = FrameResult::Cancelled;
    FrameInfo info;

    // The camera's number for this request: they go up by one per request queued, from 0 at each open.
    uint64_t request = 0;
};


class CameraBackend
{
public:

    virtual ~CameraBackend() = default;

    // Open and configure the camera, create and map its buffers, and start it.
    // Returns an empty string on success; otherwise the reason, with everything undone.
    virtual std::string open() = 0;

    // Stop the camera. Normally every queued buffer comes back, cancelled, before this returns. After a
    // disconnect libcamera returns nothing, so a buffer that hasn't come back by the time this returns
    // never will. Either way, nothing comes back after it returns.
    virtual void stop() = 0;

    // Unmap and free the buffers and release the camera. Only after stop().
    virtual void close() = 0;

    // Queue a buffer for one frame. Returns an empty string on success; otherwise the reason, and
    // the buffer stays idle.
    virtual std::string queue(int buffer, const FrameSettings& settings) = 0;

    // While open: the number of buffers, and each buffer's planes as mapped memory.
    virtual size_t bufferCount() const = 0;
    virtual const std::vector<std::span<const std::byte>>& planes(int buffer) const = 0;

    // While open: the frames' layout.
    virtual StreamFormat format() const = 0;

    // While open: size, format and so on, for the log.
    virtual std::string description() const = 0;

    // Set before open().
    std::function<void(const Completion&)> onComplete = [](const Completion&) {};
    std::function<void()> onDisconnect = [] {};
};


#endif //CAMERA_BACKEND_H
