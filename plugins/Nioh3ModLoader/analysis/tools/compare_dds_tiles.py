#!/usr/bin/env python3
"""Compare a GPU-exported DDS against a reference DDS, per mip and per 64KB tile.

This is the mechanical form of the acceptance test in
plugins/Nioh3ModLoader/analysis/gpu_texture_export_handoff.md section 7.4.

The interesting output is the tile grid: for a D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE
resource a tile is exactly 64KB, which for BC7/BC5 (16 byte blocks) is 256x256 texels and for
BC1/BC4 (8 byte blocks) is 512x512 texels. A tile that the engine never mapped reads back as
zeros, so it shows up as '-' (reference has data, export is empty). A 'X' means the two reads
disagree on a tile that has data in both - that would be a real readback/layout bug.

Usage:
  python compare_dds_tiles.py REFERENCE.dds EXPORT.dds
  python compare_dds_tiles.py REFERENCE.dds EXPORT.dds --grid 8 8 --json
"""

import argparse
import json
import struct
import sys
from pathlib import Path

DX10_PIXEL_FORMAT_FOURCC = 0x30315844  # 'DX10'

# DXGI_FORMAT -> (block_bytes, block_side). Uncompressed formats are handled as 1x1 "blocks".
DXGI_BLOCK = {
    70: (8, 4), 71: (8, 4), 72: (8, 4),        # BC1
    73: (16, 4), 74: (16, 4), 75: (16, 4),     # BC2
    76: (16, 4), 77: (16, 4), 78: (16, 4),     # BC3
    79: (8, 4), 80: (8, 4), 81: (8, 4),        # BC4
    82: (16, 4), 83: (16, 4), 84: (16, 4),     # BC5
    94: (16, 4), 95: (16, 4), 96: (16, 4),     # BC6H
    97: (16, 4), 98: (16, 4), 99: (16, 4),     # BC7
    28: (16, 1), 29: (16, 1), 10: (8, 1), 11: (8, 1),  # RGBA8 / BGRA8 / RGBA16F
}


def parse_dds(path):
    data = Path(path).read_bytes()
    if len(data) < 148 or data[:4] != b"DDS ":
        raise SystemExit(f"{path}: not a DDS file")
    height, width = struct.unpack_from("<II", data, 12)
    mip_count = struct.unpack_from("<I", data, 28)[0] or 1
    fourcc = struct.unpack_from("<I", data, 84)[0]
    dx10 = None
    offset = 128
    format_id = None
    if fourcc == DX10_PIXEL_FORMAT_FOURCC:
        dxgi, _dim, _misc, array_size = struct.unpack_from("<IIII", data, 128)
        format_id = dxgi
        dx10 = data[128:148].hex()
        offset = 148
        if array_size > 1:
            print(f"note: array size {array_size} - only the first layer is compared", file=sys.stderr)
    return {
        "bytes": data,
        "width": width,
        "height": height,
        "mips": mip_count,
        "format": format_id,
        "dx10": dx10,
        "offset": offset,
    }


def mip_sizes(width, height, mips, block_bytes, block_side):
    out = []
    for mip in range(mips):
        w = max(1, width >> mip)
        h = max(1, height >> mip)
        cols = max(1, (w + block_side - 1) // block_side)
        rows = max(1, (h + block_side - 1) // block_side)
        out.append((mip, w, h, cols, rows, cols * block_bytes * rows))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("reference")
    parser.add_argument("export")
    parser.add_argument("--grid", nargs=2, type=int, default=None,
                        help="tile grid columns/rows to report (default: derived from the 64KB tile size)")
    parser.add_argument("--json", action="store_true", help="print machine readable summary only")
    args = parser.parse_args()

    ref = parse_dds(args.reference)
    exp = parse_dds(args.export)
    summary = {"reference": str(args.reference), "export": str(args.export), "mips": []}

    if ref["format"] != exp["format"]:
        summary["format_mismatch"] = [ref["format"], exp["format"]]
    block_bytes, block_side = DXGI_BLOCK.get(ref["format"] or -1, (16, 4))

    ref_sizes = mip_sizes(ref["width"], ref["height"], ref["mips"], block_bytes, block_side)
    total = sum(size[-1] for size in ref_sizes)
    if len(ref["bytes"]) - ref["offset"] != total:
        summary["size_warning"] = {
            "reference_payload": len(ref["bytes"]) - ref["offset"],
            "computed": total,
        }

    if not args.json:
        print(f"reference : {args.reference}")
        print(f"export    : {args.export}")
        print(f"size      : ref={len(ref['bytes'])} exp={len(exp['bytes'])}")
        print(f"dxgi      : ref={ref['format']} exp={exp['format']}")
        print(f"dx10 hdr  : ref={ref['dx10']} exp={exp['dx10']}")
        print(f"dims      : {ref['width']}x{ref['height']} mips={ref['mips']} blocks={block_bytes}B/{block_side}px")

    ref_off = ref["offset"]
    exp_off = exp["offset"]
    for (mip, w, h, cols, rows, size) in ref_sizes:
        a = ref["bytes"][ref_off:ref_off + size]
        b = exp["bytes"][exp_off:exp_off + size]
        ref_off += size
        exp_off += size
        tile_cols = 1024 // block_bytes
        tile_rows = 64
        grid_x = max(1, (cols + tile_cols - 1) // tile_cols)
        grid_y = max(1, (rows + tile_rows - 1) // tile_rows)
        row_bytes = cols * block_bytes
        both_empty = same = differ = ref_only = exp_only = 0
        cells = []
        for ty in range(grid_y):
            line = []
            for tx in range(grid_x):
                x = tx * tile_cols
                y = ty * tile_rows
                tw = min(tile_cols, cols - x)
                tr = min(tile_rows, rows - y)
                n = tw * block_bytes
                ra = rb = False
                eq = True
                for row in range(tr):
                    o = (y + row) * row_bytes + x * block_bytes
                    sa = a[o:o + n]
                    sb = b[o:o + n]
                    if any(sa):
                        ra = True
                    if any(sb):
                        rb = True
                    if sa != sb:
                        eq = False
                if not ra and not rb:
                    both_empty += 1
                    line.append(" . ")
                elif ra and rb:
                    if eq:
                        same += 1
                        line.append(" = ")
                    else:
                        differ += 1
                        line.append(" X ")
                elif ra and not rb:
                    ref_only += 1
                    line.append(" - ")
                else:
                    exp_only += 1
                    line.append(" + ")
            cells.append("".join(line))
        entry = {
            "mip": mip,
            "size": [w, h],
            "payload": size,
            "equal": a == b,
            "diff_bytes": sum(1 for x, y in zip(a, b) if x != y),
            "tiles": {
                "grid": [grid_x, grid_y],
                "both_empty": both_empty,
                "same": same,
                "differ": differ,
                "reference_only": ref_only,
                "export_only": exp_only,
                "total": grid_x * grid_y,
            },
        }
        summary["mips"].append(entry)
        if not args.json:
            print(f"mip {mip:2d} {w:5d}x{h:<5d} bytes={size:<9d} equal={a == b} "
                  f"diff={entry['diff_bytes']:<8d} "
                  f"tiles: ={same} X={differ} -={ref_only} +={exp_only} .={both_empty}")
            if mip == 0 or differ or ref_only or exp_only:
                print("      legend: '=' identical  'X' both have data but differ  "
                      "'-' reference has data, export empty (unmapped tile)  '+' export has extra data  '.' both empty")
                for line in cells:
                    print("      " + line)

    complete = all(m["equal"] for m in summary["mips"])
    summary["complete"] = complete
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print()
        if complete:
            print("RESULT: every mip is byte identical to the reference.")
        else:
            print("RESULT: NOT complete. See the '-' counts above; with this engine they are unmapped")
            print("        D3D12 tiles, which the spec defines to read back as zeros.")
    return 0 if complete else 1


if __name__ == "__main__":
    sys.exit(main())
