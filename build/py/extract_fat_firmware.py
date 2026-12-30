#!/usr/bin/env python3
"""Extract selected firmware directories from a FAT16 image without mounting."""
import argparse
import json
from pathlib import Path
import struct


class Fat16:
    def __init__(self, image):
        self.file = image.open('rb')
        self.size = image.stat().st_size
        boot = self.read(0, 512)
        self.sector = struct.unpack_from('<H', boot, 11)[0]
        self.cluster_sectors = boot[13]
        reserved = struct.unpack_from('<H', boot, 14)[0]
        fats = boot[16]
        entries = struct.unpack_from('<H', boot, 17)[0]
        fat_sectors = struct.unpack_from('<H', boot, 22)[0]
        if boot[510:512] != b'\x55\xaa' or not entries or not fat_sectors:
            raise ValueError('Expected FAT16 boot sector')
        if self.sector not in (512, 1024, 2048, 4096) or not self.cluster_sectors:
            raise ValueError('Invalid FAT geometry')
        self.cluster_bytes = self.sector * self.cluster_sectors
        self.fat = self.read(reserved * self.sector, fat_sectors * self.sector)
        root_sector = reserved + fats * fat_sectors
        self.root = self.read(root_sector * self.sector, entries * 32)
        root_sectors = (entries * 32 + self.sector - 1) // self.sector
        self.data = (root_sector + root_sectors) * self.sector

    def read(self, offset, length):
        if offset < 0 or offset + length > self.size:
            raise ValueError(f'Image is truncated at offset {offset}, length {length}')
        self.file.seek(offset)
        data = self.file.read(length)
        if len(data) != length:
            raise ValueError('Short image read')
        return data

    def chain(self, cluster):
        seen = set()
        while cluster < 0xfff8:
            if cluster < 2 or cluster >= 0xfff0 or cluster in seen:
                raise ValueError(f'Invalid FAT cluster chain: {cluster}')
            if cluster * 2 + 2 > len(self.fat):
                raise ValueError('FAT cluster exceeds table')
            seen.add(cluster)
            yield self.read(self.data + (cluster - 2) * self.cluster_bytes,
                            self.cluster_bytes)
            cluster = struct.unpack_from('<H', self.fat, cluster * 2)[0]

    def directory(self, cluster=0):
        data = self.root if cluster == 0 else b''.join(self.chain(cluster))
        long_parts = {}
        for pos in range(0, len(data), 32):
            entry = data[pos:pos + 32]
            if entry[0] == 0:
                break
            if entry[0] == 0xe5:
                long_parts = {}
                continue
            if entry[11] == 0x0f:
                if entry[0] & 0x40:
                    long_parts = {}
                long_parts[entry[0] & 0x1f] = entry[1:11] + entry[14:26] + entry[28:32]
                continue
            if entry[11] & 8:
                long_parts = {}
                continue
            if long_parts:
                name = b''.join(long_parts[k] for k in sorted(long_parts)).decode('utf-16le')
                name = name.split('\x00')[0].rstrip('\uffff')
            else:
                stem = entry[:8].decode('ascii').rstrip()
                suffix = entry[8:11].decode('ascii').rstrip()
                name = stem + ('.' + suffix if suffix else '')
                name = name.lower()
            long_parts = {}
            if name in ('.', '..'):
                continue
            if not name or '/' in name or '\\' in name:
                raise ValueError('Invalid FAT filename')
            yield dict(name=name, directory=bool(entry[11] & 16),
                       cluster=struct.unpack_from('<H', entry, 26)[0],
                       size=struct.unpack_from('<I', entry, 28)[0])

    def extract(self, entry, dest, records, logical):
        if entry['directory']:
            dest.mkdir(parents=True, exist_ok=True)
            for child in self.directory(entry['cluster']):
                self.extract(child, dest / child['name'], records,
                             logical + '/' + child['name'])
            return
        dest.parent.mkdir(parents=True, exist_ok=True)
        remaining = entry['size']
        with dest.open('wb') as output:
            if remaining:
                for data in self.chain(entry['cluster']):
                    count = min(remaining, len(data))
                    output.write(data[:count])
                    remaining -= count
                    if not remaining:
                        break
        if remaining:
            raise ValueError('File chain shorter than directory size')
        records.append(dict(path=logical, bytes=entry['size']))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('paths', nargs='+')
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    fat = Fat16(args.image)
    records = []
    for logical in args.paths:
        parts = Path(logical.lstrip('/')).parts
        if not parts or '..' in parts:
            parser.error('Expected relative firmware directory/file path')
        cluster = 0
        for part in parts:
            matches = [e for e in fat.directory(cluster) if e['name'].casefold() == part.casefold()]
            if len(matches) != 1:
                raise ValueError(f'Firmware path not found: {logical}')
            entry = matches[0]
            cluster = entry['cluster']
        fat.extract(entry, args.out.joinpath(*parts), records, '/' + '/'.join(parts))
    report = dict(source=str(args.image), source_bytes=fat.size,
                  source_open_read_only=True, mounted=False, files=records)
    (args.out / 'extraction.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Extracted {len(records)} files, {sum(r["bytes"] for r in records)} bytes')


if __name__ == '__main__':
    main()
