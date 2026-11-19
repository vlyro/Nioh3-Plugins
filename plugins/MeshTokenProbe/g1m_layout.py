#!/usr/bin/env python3
"""Dump the vertex layout of a Nioh 3 G1M so MeshTokenProbe_vb.bin can be authored.

Walks the G1MG section chain (id, size, count; size INCLUDES the 12-byte header and
the sections are contiguous) and prints section 0x10005, the vertex layout, whose
entries describe where each attribute lives inside one vertex.

Usage:
    python g1m_layout.py <file.g1m> [--stats]
"""

import struct
import sys

SECTION_NAMES = {
    0x10001: "model/bbox",
    0x10002: "materials",
    0x10003: "shaderParams",
    0x10004: "vertexStreams",
    0x10005: "vertexLayouts",
    0x10006: "vertexLayout2",
    0x10007: "indexBuffers",
    0x10008: "submeshes",
    0x10009: "meshGroups",
    0x1000A: "?",
}

ELEMENT_SIZES = {0: 4, 1: 8, 2: 16, 3: 2, 4: 4, 5: 12, 6: 16, 7: 8, 8: 4, 9: 8, 10: 8}


def find_gm1g(data):
    """The G1MG chunk is tagged 'GM1G' (reversed 4CC), version '5400' or similar."""
    pos = 0
    while True:
        pos = data.find(b"GM1G", pos)
        if pos < 0:
            raise SystemExit("GM1G chunk not found - is this a G1M?")
        version = data[pos + 4 : pos + 8]
        if version.isdigit():
            return pos
        pos += 4


def walk_sections(data):
    start = find_gm1g(data)
    print(f"GM1G @ 0x{start:X}  version {data[start+4:start+8].decode('ascii', 'replace')}")
    p = start + 12 + 4  # tag, version, size, "DX11"
    # The section list starts at GM1G+0x30 (verified on 2.0.2.0 files): the chunk
    # header holds a 28-byte bounding-box block between "DX11" and the first entry.
    p = start + 0x30

    sections = []
    while len(sections) < 16:
        ident, size, count = struct.unpack_from("<III", data, p)
        if not (0x10000 <= ident <= 0x10010) or size < 12 or p + size > len(data):
            break
        sections.append((ident, size, count, p))
        print(f"  0x{ident:05X} {SECTION_NAMES.get(ident,'?'):<14} size={size:>9,} count={count:<6} @0x{p:X}")
        p += size
    return sections


def dump_layout(data, sections):
    for ident, size, count, pos in sections:
        if ident != 0x10005:
            continue
        body = pos + 12
        payload = size - 12
        print(f"\n0x10005 vertex layout: {count} elements, {payload} bytes")
        # 8-byte elements: {stream, offset, type, semantic, layer, 0, 0, 0}
        stride = 0
        for i in range(min(count, payload // 8)):
            raw = data[body + i * 8 : body + i * 8 + 8]
            stream, offset, vtype, semantic, layer = raw[0], raw[1], raw[2], raw[3], raw[4]
            size_guess = ELEMENT_SIZES.get(vtype, 4)
            end = offset + size_guess
            stride = max(stride, end)
            print(
                f"  [{i}] stream={stream} offset={offset:>3} type={vtype:>2} "
                f"semantic={semantic:#04x} layer={layer}  -> bytes {offset}..{end-1} "
                f"(~{size_guess} B, raw {raw.hex()})"
            )
        print(f"\n  derived stride = {stride}")
        print("  Put each attribute at the 'offset' above inside a stride-byte record.")
        print("  The shader's input layout must stay identical, so keep this order.")


def dump_stats(data, sections):
    print("\nper-submesh index/vertex counts (0x10008: 14 x u32 per submesh):")
    for ident, size, count, pos in sections:
        if ident != 0x10008:
            continue
        body = pos + 12
        for i in range(count):
            rec = struct.unpack_from("<14I", data, body + i * 56)
            print(f"  sub[{i}] vertexCount={rec[11]:>7} indexCount={rec[13]:>8} flags={rec[4]:#x}")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    with open(sys.argv[1], "rb") as handle:
        data = handle.read()
    print(f"{sys.argv[1]}  ({len(data):,} bytes)\n")
    sections = walk_sections(data)
    dump_layout(data, sections)
    if "--stats" in sys.argv:
        dump_stats(data, sections)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
