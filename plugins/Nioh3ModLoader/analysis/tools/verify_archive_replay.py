"""Independently compare ArchiveCheck output to G1T tool v3's decoded BC bytes."""
import argparse
import collections
from pathlib import Path
import re
import struct
import sys


def locations(package):
    rdx = (package / 'root.rdx').read_bytes()
    containers = {i: package / f'0x{key:08x}.fdata'
                  for i, key in struct.iter_unpack('<HxxI', rdx)}
    db = (package / 'root.rdb').read_bytes()
    pos = 32
    for _ in range(struct.unpack_from('<I', db, 16)[0]):
        length, meta, size, _, key, kind = struct.unpack_from('<3Q3I', db, pos + 8)
        end = pos + length
        pos = (end + 3) & ~3
        if kind != 0xad57ebba or meta not in (13, 17) or size < 256:
            continue
        low, packed, index = struct.unpack_from('<IIH', db, end - 11)
        high = db[end - 15] if meta == 17 else 0
        yield containers[index], (high << 32) + low + packed - size, size, key


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('g1t_tool_directory', 'package', 'replay'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--log', help='F12 log file, or - for ArchiveCheck stdout')
    args = parser.parse_args()
    sys.path.insert(0, str(args.g1t_tool_directory))
    import g1t_tool_v3 as g1t

    targets = collections.defaultdict(list)
    by_asset = collections.defaultdict(list)
    if args.log:
        if args.log == '-':
            for line in sys.stdin:
                match = re.match(r'([\da-f]+) missing=\d+ firstMipZeros=\d+ (.+)', line.rstrip())
                if match and int(match[1], 16):
                    by_asset[int(match[1], 16)].append(args.replay / match[2])
        else:
            for name, key in re.findall(r'DDS archive (\S+) asset=(0x\w+) mips=\d+ status=matched',
                                        Path(args.log).read_text(errors='replace')):
                path = args.replay / name
                if path.is_file() and path not in by_asset[int(key, 16)]:
                    by_asset[int(key, 16)].append(path)
    for path in args.replay.rglob('*.dds'):
        if args.log or path.stat().st_size < 148 + 256:
            continue
        with path.open('rb') as f:
            f.seek(-256, 2)
            targets[f.read()].append(path)
    verified = set()
    assets = set()
    for path, offset, size, key in sorted(locations(args.package)):
        if args.log and key not in by_asset:
            continue
        with path.open('rb') as f:
            f.seek(offset + size - 256)
            candidates = by_asset.get(key) if args.log else targets.get(f.read(256))
            if not candidates:
                continue
            f.seek(offset)
            data = f.read(size)
        if data[:8] != b'GT1G6600' or g1t.u32(data, 16) != 1:
            continue
        if args.log and (args.replay / 'originals' / f'0x{key:08X}.g1ts').read_bytes() != data:
            raise ValueError(f'G1TS mismatch: {key:08X}')
        table = g1t.u32(data, 12)
        tex = g1t.parse_texture_entry(data, 0, table + g1t.u32(data, table), size, '6600', g1t.u32(data, 20))
        for dds in candidates:
            dump = dds.read_bytes()
            h = struct.unpack_from('<37I', dump)
            if h[35] != tex.slice_count_for_dds() or h[7] != tex.mip_count:
                continue
            sizes = g1t.mip_sizes_2d(tex.dxgi_format(), tex.width, tex.height, h[7])
            data_size = sum(sizes) * h[35]
            reference = g1t.reorder_mip_major_to_slice_major(tex.image_data, sizes, h[35])
            if ((h[4], h[3], h[32]) == (tex.width, tex.height, tex.dxgi_format())
                    and dump[148:] == reference and len(reference) == data_size):
                verified.add(dds)
                assets.add(key)
    groups = by_asset if args.log else targets
    for group in groups.values():
        for path in set(group) - verified:
            print(f'not identical: {path}')
    total = sum(map(len, groups.values()))
    print(f'identical={len(verified)}/{total}, distinct assets={len(assets)}')
    return 0 if total and len(verified) == total else 1


if __name__ == '__main__':
    sys.exit(main())
