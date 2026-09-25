#!/usr/bin/env python3
"""Deterministic BC1/BC2/BC3 DDS fixture generator for the compressed-source
pathway experiments (PATHWAY.md E0/E1/E2).

No third-party dependencies. Two uses:

  # Convert an uncompressed RGBA32/RGB24 DDS into a BC1 DDS with the same mips.
  make_bc1_dds.py convert IN.dds OUT.dds [--codec BC1|BC2|BC3]

  # Materialise the named fixture corpus under an output directory.
  make_bc1_dds.py fixtures OUTDIR [--validation]

The BC1 encoder is a per-block min/max endpoint fit with nearest-palette
selectors: good enough to exercise the real block population, and fully
deterministic so experiments can be repeated. It deliberately emits only
four-colour blocks unless the fixture requests cutout alpha.
"""
import argparse
import os
import struct
import sys


def encode_bc1_block(pixels, three_color=False):
    """pixels: 16 (r,g,b,a). Returns 8 bytes.

    four-colour when not three_color (c0 > c1). With three_color, c0 <= c1 and
    the palette is the 3-colour + transparent form (selector 3 -> alpha 0).
    """
    rgb = [(p[0], p[1], p[2]) for p in pixels]
    if three_color:
        # Transparent source texels get selector 3; the rest map to 0/1/2.
        # Fit the endpoints over opaque texels only, so invisible RGB cannot
        # widen (and degrade) the palette.
        solid = [(p[0], p[1], p[2]) for p in pixels if p[3] >= 128]
        if not solid:
            solid = [(0, 0, 0)]
        lo = tuple(min(c[i] for c in solid) for i in range(3))
        hi = tuple(max(c[i] for c in solid) for i in range(3))
        # Force the 3-colour (c0 <= c1) form.
        c0 = to565(lo)
        c1 = to565(hi)
        if c0 > c1:
            c0, c1 = c1, c0
        palette = [
            from565(c0),
            from565(c1),
            tuple((from565(c0)[i] + from565(c1)[i]) // 2 for i in range(3)),
            (0, 0, 0),
        ]
        result = 0
        for i, p in enumerate(pixels):
            if p[3] < 128:
                result |= 3 << (2 * i)
                continue
            best, best_index = 1 << 30, 0
            for index in range(3):  # selector 3 is transparent
                d = sum((p[j] - palette[index][j]) ** 2 for j in range(3))
                if d < best:
                    best, best_index = d, index
            result |= best_index << (2 * i)
        return struct.pack("<HHI", c0, c1, result)
    lo = to565(tuple(min(c[i] for c in rgb) for i in range(3)))
    hi = to565(tuple(max(c[i] for c in rgb) for i in range(3)))
    if hi <= lo:
        hi = (lo + 1) & 0xFFFF
        if hi <= lo:
            lo = max(0, lo - 1)
    c0, c1 = hi, lo  # c0 > c1 -> four-colour
    p0, p1 = from565(c0), from565(c1)
    palette = [
        p0,
        p1,
        tuple((2 * p0[i] + p1[i]) // 3 for i in range(3)),
        tuple((p0[i] + 2 * p1[i]) // 3 for i in range(3)),
    ]
    result = 0
    for i, p in enumerate(pixels):
        best, best_index = 1 << 30, 0
        for index in range(4):
            d = sum((p[j] - palette[index][j]) ** 2 for j in range(3))
            if d < best:
                best, best_index = d, index
        result |= best_index << (2 * i)
    return struct.pack("<HHI", c0, c1, result)


def to565(c):
    return ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3)


def from565(v):
    r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


FOURCC = {"BC1": b"DXT1", "BC2": b"DXT3", "BC3": b"DXT5"}
BLOCK_BYTES = {"BC1": 8, "BC2": 16, "BC3": 16}


def dds_header(w, h, codec, mips):
    flags = 0x1007 | (0x20000 if mips > 1 else 0)
    head = bytearray(128)
    head[:4] = b"DDS "
    struct.pack_into("<I", head, 4, 124)
    struct.pack_into("<IIIII", head, 8, flags, h, w, 0, 0)
    struct.pack_into("<I", head, 28, mips)
    struct.pack_into("<I", head, 76, 32)
    struct.pack_into("<I", head, 80, 4)
    head[84:88] = FOURCC[codec]
    struct.pack_into("<I", head, 108, 0x1000 | (0x400000 if mips > 1 else 0))
    return bytes(head)


def encode_bc2_alpha(block):
    """4-bit explicit alpha, one nibble per texel. Returns 8 bytes."""
    result = 0
    for i, p in enumerate(block):
        q = max(0, min(15, (p[3] + 8) // 17))
        result |= q << (4 * i)
    return result.to_bytes(8, "little")


def encode_bc3_alpha(block):
    """Min/max endpoint fit over the 16 alpha values. Returns 8 bytes.

    a0 > a1 selects the eight-value interpolation palette; a0 == a1 is the
    constant-alpha form. Matches the decoder in native/retexcon/src/dds.cpp.
    """
    values = [p[3] for p in block]
    a0, a1 = max(values), min(values)
    if a0 > a1:
        palette = [a0, a1] + [((8 - i) * a0 + (i - 1) * a1) // 7 for i in range(2, 8)]
    else:
        palette = [a0, a1, 0, 0, 0, 0, 0, 255]
        for i in range(2, 6):
            palette[i] = ((6 - i) * a0 + (i - 1) * a1) // 5
    result = 0
    for i, p in enumerate(block):
        best, best_index = 1 << 30, 0
        for index in range(8):
            d = (p[3] - palette[index]) ** 2
            if d < best:
                best, best_index = d, index
        result |= best_index << (3 * i)
    return bytes([a0, a1]) + result.to_bytes(6, "little")


def encode_level(pixels, w, h, codec, three_color=False):
    nx, ny = (w + 3) // 4, (h + 3) // 4
    out = bytearray()
    for by in range(ny):
        for bx in range(nx):
            block = []
            for y in range(4):
                for x in range(4):
                    sx, sy = min(bx * 4 + x, w - 1), min(by * 4 + y, h - 1)
                    block.append(pixels[sy * w + sx])
            if codec == "BC1":
                out += encode_bc1_block(block, three_color)
            else:
                # The colour half is always interpreted as four-colour by the
                # BC2/BC3 decoder, so encode it as a four-colour BC1 block.
                colour = encode_bc1_block(block, False)
                if codec == "BC2":
                    out += encode_bc2_alpha(block) + colour
                else:
                    out += encode_bc3_alpha(block) + colour
    return bytes(out)


def read_dds(path):
    data = open(path, "rb").read()
    if data[:4] != b"DDS ":
        raise SystemExit(f"{path}: not a DDS")
    h = struct.unpack_from("<I", data, 12)[0]
    w = struct.unpack_from("<I", data, 16)[0]
    flags = struct.unpack_from("<I", data, 8)[0]
    mips = struct.unpack_from("<I", data, 28)[0] if (flags & 0x20000) else 1
    pf = struct.unpack_from("<I", data, 80)[0]
    fourcc = data[84:88]
    bits = struct.unpack_from("<I", data, 88)[0]
    levels = []
    pos = 128
    if pf & 4:
        raise SystemExit(f"{path}: source is already compressed ({fourcc!r})")
    if not (pf & 0x40) or bits not in (24, 32):
        raise SystemExit(f"{path}: only RGB24/RGBA32 sources supported")
    rmask, gmask, bmask, amask = struct.unpack_from("<IIII", data, 92)
    rbyte, gbyte, bbyte = mask_index(rmask), mask_index(gmask), mask_index(bmask)
    abyte = mask_index(amask) if amask else -1
    bpp = bits // 8
    lw, lh = w, h
    for _ in range(mips):
        pitch = lw * bpp
        pixels = []
        for y in range(lh):
            row = data[pos + y * pitch: pos + (y + 1) * pitch]
            for x in range(lw):
                p = row[x * bpp: x * bpp + bpp]
                pixels.append((p[rbyte], p[gbyte], p[bbyte], p[abyte] if abyte >= 0 else 255))
        levels.append((lw, lh, pixels))
        pos += pitch * lh
        lw, lh = max(1, lw // 2), max(1, lh // 2)
    return levels


def mask_index(mask):
    for i in range(4):
        if mask == 0xFF << (8 * i):
            return i
    raise SystemExit(f"DDS mask {mask:#x} is not a complete byte")


def downsample(pixels, w, h):
    nw, nh = max(1, w // 2), max(1, h // 2)
    out = []
    for y in range(nh):
        for x in range(nw):
            acc = [0, 0, 0, 0]
            for dy in range(2):
                for dx in range(2):
                    sx, sy = min(x * 2 + dx, w - 1), min(y * 2 + dy, h - 1)
                    p = pixels[sy * w + sx]
                    for c in range(4):
                        acc[c] += p[c]
            out.append(tuple(a // 4 for a in acc))
    return nw, nh, out


def write_dds(path, levels, codec, three_color=False):
    w, h = levels[0][0], levels[0][1]
    body = bytearray()
    for lw, lh, pixels in levels:
        body += encode_level(pixels, lw, lh, codec, three_color)
    open(path, "wb").write(dds_header(w, h, codec, len(levels)) + bytes(body))


# --- fixtures -----------------------------------------------------------------

def make_gradient(w, h, seed=0):
    px = []
    for y in range(h):
        for x in range(w):
            px.append(((x * 255) // max(1, w - 1), (y * 255) // max(1, h - 1),
                       ((x + y) * 127) // max(1, w + h - 2), 255))
    return px


def make_blocks(w, h):
    px = []
    for y in range(h):
        for x in range(w):
            bx, by = x // 4, y // 4
            px.append((((bx * 37 + by * 11) % 256), ((bx * 19 + by * 53) % 256),
                       ((bx * 7 + by * 29) % 256), 255))
    return px


def make_cutout(w, h):
    px = []
    for y in range(h):
        for x in range(w):
            inside = (x % 8 < 5) and (y % 8 < 5)
            px.append(((x * 23) % 256, (y * 31) % 256, ((x + y) * 17) % 256,
                       255 if inside else 0))
    return px


def make_noise(w, h):
    state = 0x12345678

    def rnd():
        nonlocal state
        state = (1103515245 * state + 12345) & 0x7FFFFFFF
        return state

    return [(rnd() % 256, rnd() % 256, rnd() % 256, 255) for _ in range(w * h)]


def make_with_alpha(w, h, alpha_fn):
    """Gradient RGB with an independently supplied alpha pattern."""
    px = []
    for y in range(h):
        for x in range(w):
            px.append(((x * 255) // max(1, w - 1), (y * 255) // max(1, h - 1),
                       ((x + y) * 127) // max(1, w + h - 2), alpha_fn(x, y, w, h)))
    return px


def alpha_opaque(x, y, w, h):
    return 255


def alpha_constant(x, y, w, h):
    return 128


def alpha_binary(x, y, w, h):
    return 255 if (x % 8 < 5 and y % 8 < 5) else 0


def alpha_smooth(x, y, w, h):
    return (x * 255) // max(1, w - 1)


def alpha_checker(x, y, w, h):
    return 255 if ((x // 4 + y // 4) % 2 == 0) else ((x * 3 + y * 5) % 256)


def with_mips(pixels, w, h):
    levels = [(w, h, pixels)]
    nw, nh = w, h
    while nw > 1 or nh > 1:
        nw, nh, p = downsample(levels[-1][2], levels[-1][0], levels[-1][1])
        levels.append((nw, nh, p))
    return levels


def emit_fixtures(outdir, validation=False):
    os.makedirs(outdir, exist_ok=True)
    specs = [
        ("bc1_opaque_gradient", make_gradient(256, 256), 256, 256, False, True),
        ("bc1_opaque_blocks", make_blocks(171, 129), 171, 129, False, True),
        ("bc1_cutout", make_cutout(128, 96), 128, 96, True, True),
        ("bc1_noise", make_noise(64, 64), 64, 64, False, False),
        ("bc1_edge_npot", make_gradient(37, 19), 37, 19, False, False),
        ("bc1_constant", [(90, 140, 200, 255)] * (32 * 32), 32, 32, False, False),
    ]
    index = []
    for name, pixels, w, h, three, mips in specs:
        if validation and not mips:
            continue
        levels = with_mips(pixels, w, h) if mips else [(w, h, pixels)]
        path = os.path.join(outdir, name + ".dds")
        write_dds(path, levels, "BC1", three)
        index.append((name, w, h, len(levels), three))
        print(f"wrote {path}  {w}x{h} mips={len(levels)} cutout={three}")
    return index


def emit_convert(src, dst, codec, gen_mips=False):
    levels = read_dds(src)
    if gen_mips and len(levels) == 1:
        w, h, pixels = levels[0]
        levels = with_mips(pixels, w, h)
    # BC1 has no explicit alpha: a source with any non-opaque texel must use the
    # three-colour/cutout form, or the mask is silently discarded. BC2/BC3 carry
    # alpha in their own half, so their colour half stays four-colour.
    three_color = codec == "BC1" and any(
        p[3] < 255 for _, _, pixels in levels for p in pixels)
    write_dds(dst, levels, codec, three_color)
    print(f"wrote {dst}  {levels[0][0]}x{levels[0][1]} mips={len(levels)} "
          f"codec={codec} cutout={three_color}")


def emit_bc23_fixtures(outdir, validation=False):
    """E5 corpus: BC2/BC3 with every alpha class from PATHWAY.md."""
    os.makedirs(outdir, exist_ok=True)
    specs = [
        ("bc2_opaque", alpha_opaque),
        ("bc2_constant", alpha_constant),
        ("bc2_binary", alpha_binary),
        ("bc2_gradient", alpha_smooth),
        ("bc2_independent", alpha_checker),
        ("bc3_opaque", alpha_opaque),
        ("bc3_constant", alpha_constant),
        ("bc3_binary", alpha_binary),
        ("bc3_smooth", alpha_smooth),
        ("bc3_independent", alpha_checker),
    ]
    for name, fn in specs:
        codec = "BC2" if name.startswith("bc2") else "BC3"
        w = h = 128
        pixels = make_with_alpha(w, h, fn)
        levels = with_mips(pixels, w, h)
        path = os.path.join(outdir, name + ".dds")
        write_dds(path, levels, codec, False)
        print(f"wrote {path}  {w}x{h} mips={len(levels)} codec={codec}")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("convert")
    c.add_argument("src")
    c.add_argument("dst")
    c.add_argument("--codec", default="BC1", choices=["BC1", "BC2", "BC3"])
    c.add_argument("--gen-mips", action="store_true",
                   help="synthesise a full mip chain when the source stores one level")
    f = sub.add_parser("fixtures")
    f.add_argument("outdir")
    f.add_argument("--validation", action="store_true")
    e = sub.add_parser("bc23")
    e.add_argument("outdir")
    e.add_argument("--validation", action="store_true")
    args = ap.parse_args()
    if args.cmd == "convert":
        emit_convert(args.src, args.dst, args.codec, args.gen_mips)
    elif args.cmd == "fixtures":
        emit_fixtures(args.outdir, args.validation)
    else:
        emit_bc23_fixtures(args.outdir, args.validation)


if __name__ == "__main__":
    main()
