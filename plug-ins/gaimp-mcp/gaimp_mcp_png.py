#   GAIMP - AI-native image editor
#   Copyright (C) 2026 The GAIMP authors
#
#   This program is free software: you can redistribute it and/or modify
#   it under the terms of the GNU General Public License as published by
#   the Free Software Foundation; either version 3 of the License, or
#   (at your option) any later version.
#
#   This program is distributed in the hope that it will be useful,
#   but WITHOUT ANY WARRANTY; without even the implied warranty of
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#   GNU General Public License for more details.
#
#   You should have received a copy of the GNU General Public License
#   along with this program.  If not, see <https://www.gnu.org/licenses/>.

"""Minimal 8-bit PNG encoder/decoder using only the Python standard library.

Used by the gaimp-mcp bridge to turn thumbnail pixel data into PNG for
render_view, and by its tests to check rendered pixels.
"""

import struct
import zlib

_PNG_SIG = b'\x89PNG\r\n\x1a\n'

# bytes per pixel -> PNG colour type
_COLOR_TYPE = {1: 0, 2: 4, 3: 2, 4: 6}
_CHANNELS = {0: 1, 4: 2, 2: 3, 6: 4}


def _chunk(kind, data):
    body = kind + data
    return struct.pack('>I', len(data)) + body + struct.pack('>I', zlib.crc32(body) & 0xffffffff)


def encode(width, height, bpp, pixels):
    """Encode tightly packed 8-bit pixels (bpp 1=gray 2=gray+alpha 3=RGB 4=RGBA)."""
    if bpp not in _COLOR_TYPE:
        raise ValueError('unsupported bytes per pixel: %r' % (bpp,))
    pixels = bytes(pixels)
    stride = width * bpp
    if len(pixels) < stride * height:
        raise ValueError('pixel buffer too small: %d < %d' % (len(pixels), stride * height))
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter type None
        raw += pixels[y * stride:(y + 1) * stride]
    ihdr = struct.pack('>IIBBBBB', width, height, 8, _COLOR_TYPE[bpp], 0, 0, 0)
    return (_PNG_SIG + _chunk(b'IHDR', ihdr) +
            _chunk(b'IDAT', zlib.compress(bytes(raw), 6)) + _chunk(b'IEND', b''))


def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode(data):
    """Decode a non-interlaced 8-bit gray/RGB(A) PNG.

    Returns (width, height, channels, pixels) with pixels as bytes.
    """
    if data[:8] != _PNG_SIG:
        raise ValueError('not a PNG file')
    pos = 8
    idat = bytearray()
    width = height = ctype = None
    while pos < len(data):
        length, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b'IHDR':
            width, height, depth, ctype, _comp, _filt, interlace = struct.unpack('>IIBBBBB', body)
            if depth != 8 or interlace != 0 or ctype not in _CHANNELS:
                raise ValueError('unsupported PNG variant')
        elif kind == b'IDAT':
            idat += body
        elif kind == b'IEND':
            break
    if width is None:
        raise ValueError('PNG without IHDR')
    ch = _CHANNELS[ctype]
    stride = width * ch
    raw = zlib.decompress(bytes(idat))
    out = bytearray(stride * height)
    prev = bytearray(stride)
    p = 0
    for y in range(height):
        ftype = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        for i in range(stride):
            a = line[i - ch] if i >= ch else 0
            b = prev[i]
            c = prev[i - ch] if i >= ch else 0
            if ftype == 1:
                line[i] = (line[i] + a) & 0xff
            elif ftype == 2:
                line[i] = (line[i] + b) & 0xff
            elif ftype == 3:
                line[i] = (line[i] + ((a + b) >> 1)) & 0xff
            elif ftype == 4:
                line[i] = (line[i] + _paeth(a, b, c)) & 0xff
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return width, height, ch, bytes(out)


def pixel(decoded, x, y):
    """Return the channel tuple at (x, y) of a decode() result."""
    width, _height, ch, pixels = decoded
    off = (y * width + x) * ch
    return tuple(pixels[off:off + ch])
