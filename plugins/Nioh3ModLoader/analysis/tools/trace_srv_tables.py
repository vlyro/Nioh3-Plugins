"""Trace Nsight EventList table copies and reuse for adjacent indexed draws.

Offsets in these CSVs are descriptor indices despite the displayed 'B' suffix.
This reports observed copy provenance, not shader register mappings.
"""
import argparse
import csv
from pathlib import Path
import re


HANDLE = re.compile(r"'DescriptorHeap_(\d+)(?: @ (\d+) B)?'")


def trace(path, root, counts):
    tables = {}
    copies = {}
    writers = {}
    calls = slots = 0
    print(path.name)
    with path.open(encoding='utf-8-sig', newline='') as stream:
        for row in csv.DictReader(stream):
            text = row['Description']
            event = row['Event']
            cmd = row['Object']
            if text.startswith('CopyDescriptorsSimple(') and 'TYPE_CBV_SRV_UAV' in text:
                size = int(re.search(r'NumDescriptors = (\d+)', text)[1])
                dst, src = [(h, int(i or 0)) for h, i in HANDLE.findall(text)]
                calls += 1
                slots += size
                # The staging area is mutable. Snapshot its writers at copy time.
                sources = [writers.get((src[0], src[1] + i), '?') for i in range(size)]
                for i in range(size):
                    key = (dst[0], dst[1] + i)
                    writers[key] = f'{src[0]}:{src[1] + i}'
                    copies.pop(key, None)
                copies[dst] = (event, src, sources)
            elif text.startswith(('Reset(', 'ClearState(', 'SetDescriptorHeaps(',
                                  'SetGraphicsRootSignature(')):
                tables.pop(cmd, None)
            elif text.startswith(f'SetGraphicsRootDescriptorTable(UINT RootParameterIndex = {root},'):
                heap, offset = HANDLE.search(text).groups()
                tables[cmd] = (event, (heap, int(offset or 0)))
            elif text.startswith('DrawIndexedInstanced('):
                count = int(re.search(r'IndexCountPerInstance = (\d+)', text)[1])
                if count not in counts:
                    continue
                bind, dst = tables.get(cmd, ('?', None))
                print(f'  draw={event} count={count} root={root} bind={bind} dst={dst}', end=' ')
                if dst not in copies:
                    print('no exact copy')
                    continue
                copy, src, sources = copies[dst]
                print(f'copy={copy} src={src} n={len(sources)}',
                      ' '.join(f'+{i}={sources[i]}' for i in (0, 1, 2, 3, 4, 16, 17, 18)
                               if i < len(sources)))
    print(f'  CBV/SRV/UAV CopyDescriptorsSimple calls={calls} descriptors={slots}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('files', type=Path, nargs='+')
    parser.add_argument('--root', type=int, default=11)
    parser.add_argument('--counts', type=int, nargs='+', default=[9834, 468, 48648])
    args = parser.parse_args()
    for file in args.files:
        trace(file, args.root, args.counts)
