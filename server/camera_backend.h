//
// The camera, as the rest of the server sees it (principle 7): a fixed set of buffers, numbered
// 0 .. bufferCount() - 1, each mapped into memory for as long as the camera is open. A buffer is
// queued for one frame and comes back through the completion callback.
//
// The camera is opened in one of two modes (docs/protocol.md §7.1): capture mode, full-resolution raw
// frames; or preview mode, small YUV420 frames from a binned sensor mode with the same field of view, at a
// fixed frame rate. Switching mode means closing the camera and opening it again.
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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>


enum class CameraMode
{
    Capture,
    Preview,
};


// Preview mode: 640x480 YUV420, at 40 fps, from the sensor's binned 2028x1520 12-bit mode.
constexpr uint32_t PREVIEW_WIDTH = 640;
constexpr uint32_t PREVIEW_HEIGHT = 480;
constexpr uint32_t PREVIEW_SENSOR_WIDTH = 2028;
constexpr uint32_t PREVIEW_SENSOR_HEIGHT = 1520;
constexpr uint32_t PREVIEW_SENSOR_BIT_DEPTH = 12;
constexpr int64_t PREVIEW_FRAME_PERIOD_US = 25000;

// DRM fourcc "YU12": 8-bit YUV 4:2:0, three planes (Y, then U, then V), U and V half the width and height.
constexpr uint32_t YUV420_FOURCC = 'Y' | ('U' << 8) | ('1' << 16) | (uint32_t{'2'} << 24);


struct FrameSettings
{
    int64_t exposureUs = 0;
    float gain = 0.0f;
    uint64_t image_id = 0;   // only used by SimBackend, to write into its test pattern
};


// The settings preview mode actually asks the camera for (docs/protocol.md §7.3): the exposure capped at the
// frame period, and the gain raised by however much the exposure was cut, up to the sensor's maximum, so the
// preview is as bright as a capture would be.
inline FrameSettings previewSettings(const FrameSettings& set, float maxGain)
{
    FrameSettings preview = set;
    preview.exposureUs = std::min(set.exposureUs, PREVIEW_FRAME_PERIOD_US);

    if (preview.exposureUs > 0)
    {
        const float raised = set.gain * static_cast<float>(set.exposureUs) / static_cast<float>(preview.exposureUs);
        preview.gain = std::min(raised, maxGain);
    }

    return preview;
}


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


// The layout of every frame, from the stream configuration. In preview mode it describes the Y plane; the U and
// V planes have half the width, height and stride.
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

    // Open and configure the camera in a mode, create and map its buffers, and start it.
    // Returns an empty string on success; otherwise the reason, with everything undone.
    virtual std::string open(CameraMode mode) = 0;

    // Stop the camera. Normally every queued buffer comes back, cancelled, before this returns. After a
    // disconnect libcamera returns nothing, so a buffer that hasn't come back by the time this returns
    // never will. Either way, nothing comes back after it returns.
    virtual void stop() = 0;

    // Unmap and free the buffers and release the camera. Only after stop().
    virtual void close() = 0;

    // Queue a buffer for one frame. Returns an empty string on success; otherwise the reason, and
    // the buffer stays idle. In preview mode the camera is asked for previewSettings(settings).
    virtual std::string queue(int buffer, const FrameSettings& settings) = 0;

    // While open: the mode, the number of buffers, and each buffer's planes as mapped memory. In preview mode
    // there are always three planes: Y, U and V.
    virtual CameraMode mode() const = 0;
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
