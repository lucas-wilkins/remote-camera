"""Frames received on the data socket, and unpacking raw sensor data into numpy arrays."""

from dataclasses import dataclass
from functools import cached_property
from typing import Literal

import numpy as np
import numpy.typing as npt

from .errors import UnsupportedFormatError
from .protocol import FrameStatus, ImageHeader

# DRM format modifier for MIPI CSI-2 packed data: fourcc_mod_code(MIPI, 1), with the MIPI vendor code 0x0b.
MIPI_CSI2_PACKED = 0x0B00000000000001
LINEAR = 0

BayerOrder = Literal["RGGB", "BGGR", "GRBG", "GBRG"]
SensorArray = npt.NDArray[np.uint16]

_BAYER_ORDERS: dict[str, BayerOrder] = {"RG": "RGGB", "BG": "BGGR", "GR": "GRBG", "GB": "GBRG"}


def fourcc(code: str) -> int:
    """``fourcc("RG12") == 0x32314752``."""

    if len(code) != 4:
        raise ValueError(f"a fourcc has 4 characters, got {code!r}")

    return int.from_bytes(code.encode("ascii"), "little")


def fourcc_name(value: int) -> str:
    return value.to_bytes(4, "little").decode("ascii", errors="replace")


def _bayer_format(pixel_format: int) -> tuple[BayerOrder, int] | None:
    """Return ``(bayer_order, bit_depth)`` for a DRM Bayer fourcc, or ``None``."""

    name = fourcc_name(pixel_format)

    if name[:2] in _BAYER_ORDERS and name[2:].isdigit():
        return _BAYER_ORDERS[name[:2]], int(name[2:])

    # 8-bit Bayer formats are spelled out in full, e.g. "RGGB".
    for order in _BAYER_ORDERS.values():
        if name == order:
            return order, 8

    return None


def _rows(data: bytes, height: int, stride: int, row_bytes: int) -> npt.NDArray[np.uint8]:
    """View the body as ``height`` rows of the first ``row_bytes`` bytes of each stride."""

    if row_bytes > stride:
        raise ValueError(f"rows need {row_bytes} bytes but the stride is only {stride}")

    buf = np.frombuffer(data, dtype=np.uint8)

    needed = stride * (height - 1) + row_bytes
    if buf.size < needed:
        raise ValueError(f"frame body has {buf.size} bytes, {needed} are needed")

    if buf.size < stride * height:
        # The last row may stop at its meaningful bytes, without its padding.
        buf = np.concatenate([buf, np.zeros(stride * height - buf.size, dtype=np.uint8)])

    return buf[: stride * height].reshape(height, stride)[:, :row_bytes]


def unpack_raw(data: bytes, width: int, height: int, stride: int, pixel_format: int,
               format_modifier: int) -> SensorArray:
    """Unpack raw Bayer data to a ``(height, width)`` uint16 array of sensor values.

    Supported: 10- and 12-bit MIPI CSI-2 packed, and unpacked 8/10/12/14/16-bit.
    Anything else raises ``UnsupportedFormatError`` rather than guessing.
    """

    bayer = _bayer_format(pixel_format)
    if bayer is None:
        raise UnsupportedFormatError(f"unsupported pixel format {fourcc_name(pixel_format)!r}")

    _, depth = bayer

    if format_modifier == MIPI_CSI2_PACKED:

        if depth == 12:
            # Two pixels in three bytes: the high 8 bits of each, then both low nibbles.
            if width % 2:
                raise UnsupportedFormatError("12-bit packed data needs an even width")

            r = _rows(data, height, stride, width * 3 // 2).reshape(height, width // 2, 3).astype(np.uint16)

            out: SensorArray = np.empty((height, width), dtype=np.uint16)
            out[:, 0::2] = (r[..., 0] << 4) | (r[..., 2] & 0x0F)
            out[:, 1::2] = (r[..., 1] << 4) | (r[..., 2] >> 4)
            return out

        if depth == 10:
            # Four pixels in five bytes: the high 8 bits of each, then all four low bit pairs.
            if width % 4:
                raise UnsupportedFormatError("10-bit packed data needs a width that is a multiple of 4")

            r = _rows(data, height, stride, width * 5 // 4).reshape(height, width // 4, 5).astype(np.uint16)

            out = np.empty((height, width), dtype=np.uint16)
            low = r[..., 4]
            for i in range(4):
                out[:, i::4] = (r[..., i] << 2) | ((low >> (2 * i)) & 0x03)
            return out

        raise UnsupportedFormatError(f"unsupported packed bit depth {depth}")

    if format_modifier == LINEAR:

        if depth == 8:
            return _rows(data, height, stride, width).astype(np.uint16)

        if depth in (10, 12, 14, 16):
            rows = np.ascontiguousarray(_rows(data, height, stride, width * 2))
            return rows.view("<u2").reshape(height, width).astype(np.uint16)

        raise UnsupportedFormatError(f"unsupported bit depth {depth}")

    raise UnsupportedFormatError(f"unsupported format modifier 0x{format_modifier:016X}")


@dataclass(frozen=True, eq=False)
class Frame:
    """One frame received from the server: the header fields and the raw body bytes."""

    image_id: int
    frame_seq: int
    attempt: int
    timestamp: int         # ns since the Unix epoch, 0 if unknown
    frame_duration: int    # µs
    exposure: int          # µs actually used
    gain: float            # analogue gain actually used
    width: int
    height: int
    stride: int
    pixel_format: int      # DRM fourcc
    format_modifier: int   # DRM modifier
    data: bytes

    @classmethod
    def from_header(cls, header: ImageHeader, body: bytes) -> "Frame":
        return cls(
            image_id=header.image_id, frame_seq=header.frame_seq, attempt=header.attempt,
            timestamp=header.timestamp, frame_duration=header.frame_duration, exposure=header.exposure,
            gain=header.analogue_gain, width=header.width, height=header.height, stride=header.stride,
            pixel_format=header.pixel_format, format_modifier=header.format_modifier, data=body,
        )

    @property
    def pixel_format_name(self) -> str:
        return fourcc_name(self.pixel_format)

    @property
    def bayer_order(self) -> BayerOrder | None:
        """The Bayer pattern, or ``None`` if the pixel format isn't a Bayer format."""

        bayer = _bayer_format(self.pixel_format)

        return bayer[0] if bayer else None

    @property
    def bit_depth(self) -> int | None:
        bayer = _bayer_format(self.pixel_format)

        return bayer[1] if bayer else None

    @cached_property
    def _array(self) -> SensorArray:
        array = unpack_raw(self.data, self.width, self.height, self.stride, self.pixel_format,
                           self.format_modifier)
        array.flags.writeable = False

        return array

    def to_array(self) -> SensorArray:
        """The sensor values as a read-only ``(height, width)`` uint16 array, unpacked on first use."""

        return self._array

    def __repr__(self) -> str:
        return (f"Frame(image_id={self.image_id}, frame_seq={self.frame_seq}, attempt={self.attempt}, "
                f"{self.width}x{self.height} {self.pixel_format_name}, {len(self.data)} bytes)")


@dataclass(frozen=True)
class FrameFailed:
    """The camera cancelled or failed a frame. The server sent its header with no body."""

    image_id: int
    frame_seq: int
    attempt: int
    status: FrameStatus
    timestamp: int

    @classmethod
    def from_header(cls, header: ImageHeader) -> "FrameFailed":
        return cls(header.image_id, header.frame_seq, header.attempt, header.status, header.timestamp)

    @property
    def status_name(self) -> str:
        return self.status.name
