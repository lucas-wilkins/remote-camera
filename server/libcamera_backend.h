//
// The real camera: the first libcamera camera, configured for raw capture or for the preview.
//

#ifndef LIBCAMERA_BACKEND_H
#define LIBCAMERA_BACKEND_H

#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <libcamera/libcamera.h>
#include <libcamera/framebuffer_allocator.h>

#include "camera_backend.h"


class LibcameraBackend : public CameraBackend
{
public:

    LibcameraBackend();
    ~LibcameraBackend() override;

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

    struct Mapping
    {
        void* address;
        size_t length;
    };

    // Libcamera's threads.
    void requestCompleted(libcamera::Request* request);
    void disconnected();

    std::string configure();
    std::string mapBuffers();
    void addControls(libcamera::ControlList& controls) const;

    // Exists only while the camera is open: created by open(), destroyed by close(). The Raspberry Pi
    // pipeline sets up the sensor when the manager starts, so a manager started while another program
    // was streaming must not be kept for the next attempt.
    std::unique_ptr<libcamera::CameraManager> cameraManager_;

    std::shared_ptr<libcamera::Camera> camera_;
    CameraMode mode_ = CameraMode::Capture;
    float maxGain_ = 1.0f;
    bool acquired_ = false;
    bool started_ = false;

    // Completions are passed on only while this is set: from just before start() until stop() returns.
    std::atomic<bool> delivering_{false};

    std::unique_ptr<libcamera::CameraConfiguration> config_;
    libcamera::Stream* stream_ = nullptr;
    std::unique_ptr<libcamera::FrameBufferAllocator> allocator_;

    // One request per buffer, created once per open; its cookie is the buffer's index.
    std::vector<std::unique_ptr<libcamera::Request>> requests_;

    std::vector<Mapping> mappings_;
    std::vector<std::vector<std::span<const std::byte>>> planes_;

    StreamFormat format_;
    std::string description_;
};


#endif //LIBCAMERA_BACKEND_H
