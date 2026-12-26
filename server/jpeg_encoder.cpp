//
// JpegEncoder: libjpeg-turbo's TurboJPEG API, writing into a buffer the caller keeps between frames.
//

#include "jpeg_encoder.h"

#include <format>

#include <turbojpeg.h>


JpegEncoder::JpegEncoder() : handle_(tjInitCompress()) {}


JpegEncoder::~JpegEncoder()
{
    if (handle_)
        tjDestroy(handle_);
}


std::string JpegEncoder::encode(const std::array<std::span<const std::byte>, 3>& planes, uint32_t width,
                                uint32_t height, uint32_t stride, std::vector<uint8_t>& out)
{
    out.clear();

    if (!handle_)
        return "libjpeg-turbo failed to start";

    // The planes must hold the whole frame.
    const size_t ySize = size_t{stride} * height;
    const size_t cSize = size_t{stride / 2} * (height / 2);

    if (planes[0].size() < ySize || planes[1].size() < cSize || planes[2].size() < cSize)
        return std::format("a {} x {} frame needs planes of {}, {} and {} bytes", width, height, ySize, cSize, cSize);

    const unsigned char* sources[3];
    int strides[3] = {static_cast<int>(stride), static_cast<int>(stride / 2), static_cast<int>(stride / 2)};

    for (size_t i = 0; i < 3; i++)
        sources[i] = reinterpret_cast<const unsigned char*>(planes[i].data());

    // Encode into room for the worst case, so libjpeg-turbo never allocates.
    out.resize(tjBufSize(static_cast<int>(width), static_cast<int>(height), TJSAMP_420));

    unsigned char* destination = out.data();
    unsigned long length = out.size();

    const int ret = tjCompressFromYUVPlanes(handle_, sources, static_cast<int>(width), strides, static_cast<int>(height),
        TJSAMP_420, &destination, &length, JPEG_QUALITY, TJFLAG_FASTDCT | TJFLAG_NOREALLOC);

    if (ret != 0)
    {
        out.clear();
        return std::format("JPEG encoding failed: {}", tjGetErrorStr2(handle_));
    }

    out.resize(length);

    return "";
}
