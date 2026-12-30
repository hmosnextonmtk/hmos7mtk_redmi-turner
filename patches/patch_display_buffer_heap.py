#!/usr/bin/env python3
"""b384: drop the donor gralloc backend's non-zero dma-heap flags.

The donor (HarmonyOS) libdisplay_buffer_vdi_impl.z.so computes heap_flags from
MemInfo usage and passes them to DMA_HEAP_IOCTL_ALLOC.  For the screen buffer
usage (CPU_READ | MEM_DMA | MEM_FB = 0x49) SelectHeapFlags/AllocMem yield
0x41.  Mainline and Android-common 6.6 dma-heap accept no heap flags at all
(include/uapi/linux/dma-heap.h: DMA_HEAP_VALID_HEAP_FLAGS 0) and return
-EINVAL from dma_heap_ioctl_allocate, so a correctly-opened heap node still
cannot allocate.  The b383 boot proved the node was created but not that the
ioctl was accepted.

Patch (idempotent, byte-verified):
  VA 0x26fe8  AllocMem: stp x10, x24, [sp, #160]
              ->  stp x10, xzr, [sp, #160]   (heap_flags 0; the log keeps x24)
  VA 0x276dc  SelectHeapFlags: -> mov x0, #0 ; ret
"""
import hashlib
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TARGETS = [
    ROOT / "stage_new/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so",
    ROOT / "stage_new/system/hm_roots/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so",
]
ORIG_SHA = "32c3e59e0f0e91edc314f25854091d59e9e3eea48dc91730fb54b14cedee7a0b"

# .text has VA == file offset + 0x1000 in this donor ELF.
DELTA = 0x1000
PATCHES = [
    (0x26fe8, 0xa90a63ea, 0xa90a7fea, "AllocMem heap_flags store -> xzr"),
    (0x276dc, 0xf9401c28, 0xd2800000, "SelectHeapFlags -> mov x0,#0"),
    (0x276e0, 0x52800409, 0xd65f03c0, "SelectHeapFlags -> ret"),
]


def words(data: bytes):
    return [struct.unpack_from("<I", data, va - DELTA)[0] for va, _o, _n, _w in PATCHES]


def patch_one(path: pathlib.Path) -> str:
    data = path.read_bytes()
    orig = hashlib.sha256(data).hexdigest()
    want = [n for _v, _o, n, _w in PATCHES]
    if words(data) == want:
        print("already patched %s sha256=%s" % (path.relative_to(ROOT), orig))
        return orig
    if orig != ORIG_SHA:
        raise SystemExit("%s: unexpected donor sha256 %s and patch words absent" % (path, orig))
    buf = bytearray(data)
    for va, old, new, _why in PATCHES:
        off = va - DELTA
        cur = struct.unpack_from("<I", buf, off)[0]
        if cur != old:
            raise SystemExit("%s: unexpected word at VA 0x%x: 0x%08x (want 0x%08x)" %
                             (path, va, cur, old))
        struct.pack_into("<I", buf, off, new)
    path.write_bytes(buf)
    after = hashlib.sha256(path.read_bytes()).hexdigest()
    if words(path.read_bytes()) != want:
        raise SystemExit("%s: patch did not stick" % path)
    print("patched %s sha256=%s" % (path.relative_to(ROOT), after))
    return after


def main() -> int:
    hashes = []
    for p in TARGETS:
        if not p.is_file():
            raise SystemExit("missing display buffer VDI: %s" % p)
        hashes.append(patch_one(p))
    if len(set(hashes)) != 1:
        raise SystemExit("display buffer VDI copies differ after patching: %r" % hashes)
    print("display buffer VDI heap_flags=0 patch complete: %s" % hashes[0])
    return 0


if __name__ == "__main__":
    sys.exit(main())
