#!/usr/bin/env python3
"""Expose every library from the namespace subdirectories under /system/lib64.

The dynamic loader walks a namespace path list, but some consumers stop after
the first few entries, so a library that only lives in platformsdk/ or
module/ is never found. Creating plain symlinks in /system/lib64 makes the
first search directory complete.
"""
import os
import pathlib
import sys

ROOT = pathlib.Path('stage_new/system/lib64')
SUBDIRS = [
    'platformsdk',
    'llndk',
    'chipset-pub-sdk',
    'chipset-sdk',
    'chipset-sdk-sp',
    'module',
    'module/data',
    'module/multimedia',
    'module/security',
]

def main() -> int:
    linked = 0
    skipped = 0
    for sub in SUBDIRS:
        d = ROOT / sub
        if not d.is_dir():
            continue
        for f in sorted(d.iterdir()):
            if not f.is_file() or not f.name.endswith('.so'):
                continue
            dst = ROOT / f.name
            if dst.exists() or dst.is_symlink():
                skipped += 1
                continue
            os.symlink(os.path.relpath(f, ROOT), dst)
            linked += 1
    print(f'linked subdir libraries: {linked} (already present: {skipped})')
    return 0

if __name__ == '__main__':
    sys.exit(main())
