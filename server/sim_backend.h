//
// A simulated camera, for running the whole server on the PC (server_sim).
//
// Capture mode: each queued buffer is filled after its exposure time with a known pattern: the frame's image_id
// as 8 little-endian bytes, then byte i of the frame holds (i & 0xff). Preview mode: 640x480 YUV420 frames,
// one every preview frame period, a diagonal gradient in Y that moves with each frame, and grey U and V. As on the Pi, a new exposure or gain
// reaches the sensor a couple of frames after it was asked for: frame N is taken with the settings of
// the request queued settingsDelay frames before it. It can be told to fail in the ways
// a real camera does, so the server's handling of them can be tested.
//

#ifndef SIM_BACKEND_H
#define SIM_BACKEND_H

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "camera_backend.h"


// The simulated stream: 8-bit Bayer (DRM "RGGB", linear), SIM_STRIDE bytes per row, no padding.
constexpr uint32_t SIM_STRIDE = 1024;


struct SimOptions
{
    size_t buffers = 2;
    size_t frameBytes = 1024 * 1024;   // rows of SIM_STRIDE bytes; the last may be short
    size_t previewBuffers = 4;         // as libcamera gives on the Pi
    float maxGain = 16.0f;             // the highest gain the preview may raise to

    int failOpens = 0;            // the first N opens fail
    int startupFrames = 3;        // after each open, the first N frames are startup frames
    int failEvery = 0;            // every Nth frame (counted from 1, after startup) has an error; 0 for none
    uint64_t disconnectAfterImage = 0;   // the camera disconnects after the frame for this image ID;
                                         // 0 for never. As with libcamera, buffers still queued then
                                         // never come back
    int settingsDelay = 2;        // frames before a request's exposure and gain take effect
    bool reportSettingsFrom = true;   // say which request each frame's settings came from, as the Pi does
};


class SimBackend : public CameraBackend
{
public:

    explicit SimBackend(SimOptions options);
    ~SimBackend() override;

    std::string open(CameraMode mode) override;
    void stop() override;
    void close() override;

    std::string queue(int buffer, const FrameSettings& settings) override;

    CameraMode mode() const override;
    size_t bufferCount() const override;
    const std::vector<std::span<const std::byte>>& planes(int buffer) const override;

    StreamFormat format() const override;
    std::string description() const override;

private:

    struct Queued
    {
        int buffer;
        FrameSettings settings;
    };

    void run();
    void fill(int buffer, uint64_t image_id);
    void fillPreview(int buffer);

    SimOptions options_;
    CameraMode mode_ = CameraMode::Capture;

    int opens_ = 0;
    int framesSinceOpen_ = 0;

    // The camera thread: the settings of the last settingsDelay requests, oldest first, and what the
    // sensor runs at now, each with the number of the request it came from.
    struct Requested
    {
        FrameSettings settings;
        uint64_t request = 0;
    };

    std::deque<Requested> requested_;
    Requested sensor_;

    std::vector<std::vector<std::byte>> memory_;
    std::vector<std::vector<std::span<const std::byte>>> planes_;

    // Shared with the camera thread.
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Queued> queue_;
    bool running_ = false;
    bool disconnected_ = false;

    std::thread thread_;
};


#endif //SIM_BACKEND_H
