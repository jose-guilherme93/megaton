#!/usr/bin/env python3
"""Minimal PNG decode (8-bit RGB/RGBA, non-interlaced) + diff of two images: how many pixels changed, where, and
whether the change looks like a small shift of the same content or a colour change."""
import sys
import zlib


def decode(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', 'not a png'
    pos = 8
    w = h = 0
    bitdepth = colortype = 0
    idat = []
    while pos < len(data):
        ln = int.from_bytes(data[pos:pos + 4], 'big')
        typ = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if typ == b'IHDR':
            w = int.from_bytes(body[0:4], 'big')
            h = int.from_bytes(body[4:8], 'big')
            bitdepth, colortype = body[8], body[9]
            assert body[12] == 0, 'interlaced png not supported'
        elif typ == b'IDAT':
            idat.append(body)
        elif typ == b'IEND':
            break
    assert bitdepth == 8 and colortype in (2, 6), 'need 8-bit rgb/rgba'
    bpp = 4 if colortype == 6 else 3
    raw = zlib.decompress(b''.join(idat))
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        ft = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xff
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xff
        elif ft == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 0xff
        elif ft == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if pa <= pb and pa <= pc else b if pb <= pc else c
                line[i] = (line[i] + pr) & 0xff
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return w, h, bpp, out


def main(a, b):
    w, h, bpp, A = decode(a)
    w2, h2, bpp2, B = decode(b)
    assert (w, h, bpp) == (w2, h2, bpp2)
    changed = 0
    x0, y0, x1, y1 = w, h, -1, -1
    sdiff = 0
    for y in range(h):
        for x in range(w):
            i = (y * w + x) * bpp
            d = abs(A[i] - B[i]) + abs(A[i + 1] - B[i + 1]) + abs(A[i + 2] - B[i + 2])
            if d > 12:
                changed += 1
                sdiff += d
                if x < x0: x0 = x
                if y < y0: y0 = y
                if x > x1: x1 = x
                if y > y1: y1 = y
    print('%s vs %s: %dx%d, %d pixels changed (%.2f%%), bbox x %d..%d y %d..%d, mean |delta| %.0f' % (
        a.split('/')[-1], b.split('/')[-1], w, h, changed, 100.0 * changed / (w * h), x0, x1, y0, y1,
        sdiff / changed if changed else 0))
    # is the change a shift? compare B against A moved by (dx, dy) over the changed box
    if changed:
        best = None
        for dy in (-2, -1, 0, 1, 2):
            for dx in (-2, -1, 0, 1, 2):
                if dx == 0 and dy == 0:
                    continue
                same = 0
                tot = 0
                for y in range(y0, y1 + 1, 2):
                    for x in range(x0, x1 + 1, 2):
                        xs, ys = x + dx, y + dy
                        if not (0 <= xs < w and 0 <= ys < h):
                            continue
                        i = (y * w + x) * bpp
                        j = (ys * w + xs) * bpp
                        tot += 1
                        if abs(A[i] - B[j]) + abs(A[i + 1] - B[j + 1]) + abs(A[i + 2] - B[j + 2]) <= 12:
                            same += 1
                frac = same / tot if tot else 0
                if best is None or frac > best[0]:
                    best = (frac, dx, dy)
        print('  best shift match: %.0f%% at dx=%d dy=%d (100%% = identical after that shift)' % (
            100 * best[0], best[1], best[2]))


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
