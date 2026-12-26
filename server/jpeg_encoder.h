//
// JPEG encoding of preview frames, with libjpeg-turbo. One encoder per thread: it is not thread-safe.
//

#ifndef JPEG_ENCODER_H
#define JPEG_ENCODER_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>


constexpr int JPEG_QUALITY = 80;


class JpegEncoder
{
public:

    JpegEncoder();
    ~JpegEncoder();

    JpegEncoder(const JpegEncoder&) = delete;
    JpegEncoder& operator=(const JpegEncoder&) = delete;

    // Encode a YUV420 frame: Y, U and V planes, the Y plane `stride` bytes per row, U and V half that.
    // Returns an empty string, with the JPEG in `out`; otherwise the reason, and `out` is left empty.
    // Read the planes from ordinary memory: reading a camera buffer directly is much slower.
    std::string encode(const std::array<std::span<const std::byte>, 3>& planes, uint32_t width, uint32_t height,
                       uint32_t stride, std::vector<uint8_t>& out);

private:

    void* handle_ = nullptr;   // a tjhandle
};


#endif //JPEG_ENCODER_H
