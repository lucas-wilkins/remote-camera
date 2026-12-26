//
// Preview mode's own pieces: the settings it asks the camera for, and JPEG encoding.
//

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <turbojpeg.h>

#include "camera_backend.h"
#include "check.h"
#include "jpeg_encoder.h"


TEST(preview_settings_short_exposure_unchanged)
{
    const FrameSettings preview = previewSettings(FrameSettings{5000, 2.0f, 7}, 22.0f);

    CHECK(preview.exposureUs == 5000);
    CHECK(preview.gain == 2.0f);
    CHECK(preview.image_id == 7);
}


TEST(preview_settings_long_exposure_capped_and_gain_raised)
{
    // 100 ms at gain 2 becomes 25 ms at gain 8: as bright.
    const FrameSettings preview = previewSettings(FrameSettings{100000, 2.0f, 0}, 22.0f);

    CHECK(preview.exposureUs == PREVIEW_FRAME_PERIOD_US);
    CHECK(preview.gain == 8.0f);
}


TEST(preview_settings_gain_stops_at_the_maximum)
{
    // 1 s at gain 2 would need gain 80.
    const FrameSettings preview = previewSettings(FrameSettings{1000000, 2.0f, 0}, 22.0f);

    CHECK(preview.exposureUs == PREVIEW_FRAME_PERIOD_US);
    CHECK(preview.gain == 22.0f);
}


TEST(preview_settings_exactly_the_frame_period_unchanged)
{
    const FrameSettings preview = previewSettings(FrameSettings{PREVIEW_FRAME_PERIOD_US, 3.0f, 0}, 22.0f);

    CHECK(preview.exposureUs == PREVIEW_FRAME_PERIOD_US);
    CHECK(preview.gain == 3.0f);
}


// A 640x480 YUV420 frame in one block, with a padded Y stride, and its three planes.
struct TestFrame
{
    static constexpr uint32_t STRIDE = PREVIEW_WIDTH + 64;

    std::vector<std::byte> memory;
    std::array<std::span<const std::byte>, 3> planes;

    TestFrame()
    {
        const size_t ySize = size_t{STRIDE} * PREVIEW_HEIGHT;
        const size_t cSize = size_t{STRIDE / 2} * (PREVIEW_HEIGHT / 2);

        memory.resize(ySize + 2 * cSize);

        for (uint32_t row = 0; row < PREVIEW_HEIGHT; row++)
        {
            for (uint32_t column = 0; column < STRIDE; column++)
                memory[size_t{row} * STRIDE + column] = static_cast<std::byte>((row + column) & 0xff);
        }

        std::fill(memory.begin() + static_cast<std::ptrdiff_t>(ySize), memory.end(), std::byte{128});

        const std::span<const std::byte> all(memory);
        planes = {all.subspan(0, ySize), all.subspan(ySize, cSize), all.subspan(ySize + cSize, cSize)};
    }
};


TEST(jpeg_encoder_makes_a_jpeg_of_the_frame)
{
    const TestFrame frame;

    JpegEncoder encoder;
    std::vector<uint8_t> jpeg;

    CHECK(encoder.encode(frame.planes, PREVIEW_WIDTH, PREVIEW_HEIGHT, TestFrame::STRIDE, jpeg).empty());

    // Starts and ends as a JPEG does.
    CHECK(jpeg.size() > 4);
    CHECK(jpeg[0] == 0xFF && jpeg[1] == 0xD8);
    CHECK(jpeg[jpeg.size() - 2] == 0xFF && jpeg[jpeg.size() - 1] == 0xD9);

    // And decodes as a 640x480 4:2:0 image.
    tjhandle decoder = tjInitDecompress();

    int width = 0;
    int height = 0;
    int subsampling = -1;
    int colourspace = -1;

    CHECK(tjDecompressHeader3(decoder, jpeg.data(), static_cast<unsigned long>(jpeg.size()), &width, &height,
        &subsampling, &colourspace) == 0);

    tjDestroy(decoder);

    CHECK(width == static_cast<int>(PREVIEW_WIDTH));
    CHECK(height == static_cast<int>(PREVIEW_HEIGHT));
    CHECK(subsampling == TJSAMP_420);
}


TEST(jpeg_encoder_used_again_for_the_next_frame)
{
    const TestFrame frame;

    JpegEncoder encoder;
    std::vector<uint8_t> first;
    std::vector<uint8_t> second;

    CHECK(encoder.encode(frame.planes, PREVIEW_WIDTH, PREVIEW_HEIGHT, TestFrame::STRIDE, first).empty());
    CHECK(encoder.encode(frame.planes, PREVIEW_WIDTH, PREVIEW_HEIGHT, TestFrame::STRIDE, second).empty());

    CHECK(first == second);
}


TEST(jpeg_encoder_refuses_planes_too_small)
{
    const TestFrame frame;

    std::array<std::span<const std::byte>, 3> planes = frame.planes;
    planes[1] = planes[1].first(10);

    JpegEncoder encoder;
    std::vector<uint8_t> jpeg{1, 2, 3};

    CHECK(!encoder.encode(planes, PREVIEW_WIDTH, PREVIEW_HEIGHT, TestFrame::STRIDE, jpeg).empty());
    CHECK(jpeg.empty());
}
