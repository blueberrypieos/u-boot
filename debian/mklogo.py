#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
"""usage: mklogo.py PNG BMP

Writes BMP, the logo U-Boot shows, from PNG, an 8-bit RGBA picture without
interlacing. The picture is blended over black and cut to 256 colours with a
median cut. Index 0 is black. BMP is 8 bits per pixel with no compression.
"""
import struct
import sys
import zlib


def read_png(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        sys.exit("mklogo: %s is not a PNG" % path)
    pos, idat, size = 8, b"", None
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        chunk = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            width, height, depth, colour, method, filtering, interlace = struct.unpack(">IIBBBBB", chunk)
            if (depth, colour, method, filtering, interlace) != (8, 6, 0, 0, 0):
                sys.exit("mklogo: %s is not 8-bit RGBA without interlacing" % path)
            size = width, height
        elif kind == b"IDAT":
            idat += chunk
        elif kind == b"IEND":
            break
        pos += 12 + length
    if size is None:
        sys.exit("mklogo: %s has no IHDR" % path)
    width, height = size
    raw = zlib.decompress(idat)
    stride = width * 4
    if len(raw) != height * (stride + 1):
        sys.exit("mklogo: %s has %d bytes of pixel data, not %d" % (path, len(raw), height * (stride + 1)))
    rows, prev = [], bytearray(stride)
    for y in range(height):
        kind = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            left = line[i - 4] if i >= 4 else 0
            up = prev[i]
            corner = prev[i - 4] if i >= 4 else 0
            if kind == 0:
                pass
            elif kind == 1:
                line[i] = (line[i] + left) & 0xff
            elif kind == 2:
                line[i] = (line[i] + up) & 0xff
            elif kind == 3:
                line[i] = (line[i] + (left + up) // 2) & 0xff
            elif kind == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                line[i] = (line[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 0xff
            else:
                sys.exit("mklogo: %s uses filter %d" % (path, kind))
        rows.append([tuple(line[x * 4:x * 4 + 4]) for x in range(width)])
        prev = line
    return width, height, rows


def over_black(pixel):
    r, g, b, a = pixel
    return tuple((c * a + 127) // 255 for c in (r, g, b))


def spread(box):
    best = (-1, 0)
    for ch in range(3):
        values = [c[ch] for c, _ in box]
        best = max(best, (max(values) - min(values), -ch))
    return best[0], -best[1]


def median_cut(hist, count):
    boxes = [sorted(hist.items())]
    while len(boxes) < count:
        pick, key = None, None
        for i, box in enumerate(boxes):
            if len(box) < 2:
                continue
            width, _ = spread(box)
            k = (width, sum(n for _, n in box))
            if key is None or k > key:
                pick, key = i, k
        if pick is None:
            break
        box = boxes.pop(pick)
        _, ch = spread(box)
        box.sort(key=lambda item: (item[0][ch], item[0]))
        total = sum(n for _, n in box)
        run, cut = 0, len(box) - 1
        for i, (_, n) in enumerate(box):
            run += n
            if 2 * run >= total:
                cut = i + 1
                break
        cut = min(max(cut, 1), len(box) - 1)
        boxes[pick:pick] = [box[:cut], box[cut:]]
    palette = []
    for box in boxes:
        total = sum(n for _, n in box)
        palette.append(tuple((sum(c[ch] * n for c, n in box) + total // 2) // total for ch in range(3)))
    return palette


def nearest(colour, palette):
    return min(range(len(palette)),
               key=lambda i: (sum((a - b) ** 2 for a, b in zip(colour, palette[i])), i))


def write_bmp(path, width, height, palette, rows):
    stride = (width + 3) & ~3
    pixels = b"".join(bytes(row) + bytes(stride - width) for row in reversed(rows))
    table = b"".join(struct.pack("<BBBB", b, g, r, 0) for r, g, b in palette)
    table += bytes(4 * (256 - len(palette)))
    offset = 14 + 40 + len(table)
    head = struct.pack("<2sIHHI", b"BM", offset + len(pixels), 0, 0, offset)
    info = struct.pack("<IiiHHIIiiII", 40, width, height, 1, 8, 0, len(pixels), 2835, 2835, 256, 0)
    open(path, "wb").write(head + info + table + pixels)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip())
    width, height, rows = read_png(sys.argv[1])
    rgb = [[over_black(p) for p in row] for row in rows]
    hist = {}
    for row in rgb:
        for c in row:
            if c != (0, 0, 0):
                hist[c] = hist.get(c, 0) + 1
    palette = [(0, 0, 0)] + (median_cut(hist, 255) if hist else [])
    index = {(0, 0, 0): 0}
    for c in sorted(hist):
        index[c] = nearest(c, palette)
    write_bmp(sys.argv[2], width, height, palette, [[index[c] for c in row] for row in rgb])


if __name__ == "__main__":
    main()
