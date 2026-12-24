"""Raw unpacking, using geometry from the header."""

import numpy as np
import numpy.typing as npt
import pytest

from client_api.errors import UnsupportedFormatError
from client_api.frame import LINEAR, MIPI_CSI2_PACKED, Frame, fourcc, unpack_raw
from client_api.tests.fake_server import pack12


def pack10(pixels: npt.NDArray[np.uint16], stride: int) -> bytes:
    height, width = pixels.shape

    out = np.zeros((height, stride), dtype=np.uint8)
    groups = out[:, : width * 5 // 4].reshape(height, width // 4, 5)
    low = np.zeros((height, width // 4), dtype=np.uint16)

    for i in range(4):
        groups[..., i] = pixels[:, i::4] >> 2
        low |= (pixels[:, i::4] & 0x3) << (2 * i)
    groups[..., 4] = low

    return out.tobytes()


def random_pixels(height: int, width: int, bits: int, seed: int = 1) -> npt.NDArray[np.uint16]:
    return np.random.default_rng(seed).integers(0, 2**bits, size=(height, width), dtype=np.uint16)


RG12 = fourcc("RG12")


@pytest.mark.parametrize("width, height, stride", [
    (40, 5, 64),            # rows padded
    (64, 3, 96),            # row width a multiple of 32 bytes: the case client/read_raw.py gets wrong
    (4056, 3040, 6112),     # the real sensor
], ids=["padded", "multiple-of-32", "real-sensor"])
def test_12bit_packed(width: int, height: int, stride: int) -> None:
    pixels = random_pixels(height, width, 12)
    data = pack12(pixels, stride)

    out = unpack_raw(data, width, height, stride, RG12, MIPI_CSI2_PACKED)

    np.testing.assert_array_equal(out, pixels)


def test_last_row_without_padding() -> None:
    pixels = random_pixels(4, 40, 12)
    data = pack12(pixels, stride=64)[: 64 * 3 + 60]

    out = unpack_raw(data, 40, 4, 64, fourcc("BG12"), MIPI_CSI2_PACKED)

    np.testing.assert_array_equal(out, pixels)


def test_10bit_packed() -> None:
    pixels = random_pixels(4, 32, 10)
    data = pack10(pixels, stride=48)

    out = unpack_raw(data, 32, 4, 48, fourcc("GR10"), MIPI_CSI2_PACKED)

    np.testing.assert_array_equal(out, pixels)


def test_16bit_unpacked() -> None:
    pixels = random_pixels(4, 10, 12)
    rows = np.zeros((4, 32), dtype=np.uint8)
    rows[:, :20] = pixels.astype("<u2").view(np.uint8).reshape(4, 20)

    out = unpack_raw(rows.tobytes(), 10, 4, 32, RG12, LINEAR)

    np.testing.assert_array_equal(out, pixels)


@pytest.mark.parametrize("pixel_format, modifier", [(fourcc("YUYV"), LINEAR), (RG12, 0x1234)],
                         ids=["not-bayer", "unknown-modifier"])
def test_unsupported_formats(pixel_format: int, modifier: int) -> None:
    with pytest.raises(UnsupportedFormatError):
        unpack_raw(b"\0" * 100, 4, 4, 25, pixel_format, modifier)


def test_short_body() -> None:
    with pytest.raises(ValueError):
        unpack_raw(b"\0" * 10, 40, 4, 64, RG12, MIPI_CSI2_PACKED)


def test_frame_to_array() -> None:
    pixels = random_pixels(2, 8, 12)
    frame = Frame(image_id=0, frame_seq=1, attempt=0, timestamp=0, frame_duration=0, exposure=0, gain=1.0,
                  width=8, height=2, stride=32, pixel_format=RG12, format_modifier=MIPI_CSI2_PACKED,
                  data=pack12(pixels, 32))

    np.testing.assert_array_equal(frame.to_array(), pixels)
    assert frame.to_array() is frame.to_array()

    assert frame.bayer_order == "RGGB"
    assert frame.bit_depth == 12
    assert frame.pixel_format_name == "RG12"
