#!/usr/bin/env python3
"""Content hash of a texture, identical to the one MeshTokenProbe records.

The plugin hooks CopyTextureRegion, reads the bytes the engine uploads into a texture and
records an FNV-1a 64 over them. Computing the same value offline is what maps a .dds (or a
raw block payload) to the ID3D12Resource the engine created for it, without guessing.

Layout, exactly as texture_content.cpp does it:

    hash = FNV-1a 64
    mix  uint32 shape[4] = { width, height, format, rowBytes }   (little endian)
    for each block row of mip 0: mix rowBytes bytes, skipping the row padding

`format` is the DXGI value the *engine* used, which for this game is the TYPELESS variant
(BC1_TYPELESS = 70, BC7_TYPELESS = 97, BC6H_TYPELESS = 94, BC5_TYPELESS = 82,
BC3_TYPELESS = 76). The concrete value in a .dds (BC1_UNORM = 71, BC7_UNORM = 98, ...) is
one higher, so the tool prints both unless --format is given.

Usage:
    py texture_hash.py <file.dds> [more.dds ...]
    py texture_hash.py <file.dds> --format 70
"""
import struct
import sys

FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3
MASK64 = 0xFFFFFFFFFFFFFFFF

# DXGI format -> bytes per 4x4 block
BC_BLOCK_BYTES = {
    70: 8, 71: 8, 72: 8,        # BC1 TYPELESS / UNORM / SRGB
    79: 8, 80: 8, 81: 8,        # BC4
    73: 16, 74: 16, 75: 16,     # BC2
    76: 16, 77: 16, 78: 16,     # BC3
    82: 16, 83: 16, 84: 16,     # BC5
    94: 16, 95: 16, 96: 16,     # BC6H
    97: 16, 98: 16, 99: 16,     # BC7
}

# DDS fourCC -> (concrete DXGI, TYPELESS DXGI)
FOURCC_FORMATS = {
    b"DXT1": (71, 70),
    b"DXT3": (74, 73),
    b"DXT5": (77, 76),
    b"BC4U": (80, 79),
    b"BC4S": (81, 79),
    b"BC5U": (83, 82),
    b"BC5S": (84, 82),
    b"ATI1": (80, 79),
    b"ATI2": (83, 82),
}


def typeless_of(fmt):
    """The engine creates every texture as the TYPELESS variant."""
    return fmt - 1 if fmt in (71, 72, 74, 75, 77, 78, 80, 81, 83, 84, 95, 96, 98, 99) else fmt


def hash_content(data, width, height, fmt, row_pitch):
    block_bytes = BC_BLOCK_BYTES.get(fmt)
    if block_bytes is None:
        raise SystemExit(f"format {fmt} is not a BC format this tool knows")
    row_bytes = ((width + 3) // 4) * block_bytes
    block_rows = (height + 3) // 4
    if len(data) < row_pitch * block_rows:
        raise SystemExit(
            f"not enough data: need {row_pitch * block_rows} bytes, have {len(data)}")

    h = FNV_OFFSET
    for value in struct.pack("<IIII", width, height, fmt, row_bytes):
        h = ((h ^ value) * FNV_PRIME) & MASK64
    for row in range(block_rows):
        base = row * row_pitch
        for i in range(row_bytes):
            h = ((h ^ data[base + i]) * FNV_PRIME) & MASK64
    return h


def read_dds(path):
    with open(path, "rb") as handle:
        blob = handle.read()
    if blob[:4] != b"DDS ":
        raise SystemExit(f"{path}: not a DDS file")
    height, width = struct.unpack_from("<II", blob, 0x0C)
    mip_count = struct.unpack_from("<I", blob, 0x1C)[0] or 1
    four_cc = blob[0x54:0x58]
    offset = 128
    if four_cc == b"DX10":
        dxgi = struct.unpack_from("<I", blob, 0x80)[0]
        offset = 148
        concrete, typeless = dxgi, typeless_of(dxgi)
    elif four_cc in FOURCC_FORMATS:
        concrete, typeless = FOURCC_FORMATS[four_cc]
    else:
        raise SystemExit(f"{path}: unsupported DDS fourCC {four_cc!r}")

    block_bytes = BC_BLOCK_BYTES[typeless]
    row_bytes = ((width + 3) // 4) * block_bytes
    rows = (height + 3) // 4
    mip0 = blob[offset:offset + row_bytes * rows]
    return dict(path=path, width=width, height=height, mips=mip_count,
                concrete=concrete, typeless=typeless, mip0=mip0, row_pitch=row_bytes)


def main(argv):
    files = [a for a in argv[1:] if not a.startswith("--")]
    forced = None
    if "--format" in argv:
        forced = int(argv[argv.index("--format") + 1], 0)
    if not files:
        raise SystemExit(__doc__)

    for path in files:
        info = read_dds(path)
        fmt = forced if forced is not None else info["typeless"]
        value = hash_content(info["mip0"], info["width"], info["height"], fmt,
                             info["row_pitch"])
        print(f"{path}")
        print(f"  {info['width']}x{info['height']} mips {info['mips']} "
              f"concrete {info['concrete']} typeless {info['typeless']}")
        print(f"  content 0x{value:016X}   (format used: {fmt})")
        if forced is None and info["concrete"] != info["typeless"]:
            other = hash_content(info["mip0"], info["width"], info["height"],
                                 info["concrete"], info["row_pitch"])
            print(f"  content 0x{other:016X}   (format used: {info['concrete']})")


if __name__ == "__main__":
    main(sys.argv)
