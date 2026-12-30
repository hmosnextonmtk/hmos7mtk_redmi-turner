#!/usr/bin/env python3
"""b386: force the donor gralloc allocator to hand out LINEAR buffers.

b385 read `stride=7680, size=22908928` as "stride metadata over-reports the row
pitch" and clamped the composer to pitch=size/height (7616).  The donor code
shows a different story: the normal RGB path aligns the linear stride to 7680
(1920 pixels), and its HEBC/AFBC/HFBC branch then computes a *compressed*
buffer size.  Usage 0x708 (GPU sampled/storage/uniform + MEM_FB, no CPU
read/write bits) lets GrallocCompressionMgr::DetermineCompressType pick HEBC;
for 1880x3008 RGBA the resulting size is 22,908,928 (=7616*3008) while the
handle keeps the linear stride 7680.  It is not a linear buffer at all, so
both consumers fail:
  * Mesa kms_swrast's get_plane() checks stride*height (23,101,440) against
    the dma-buf length (22,908,928) and returns __DRI_IMAGE_ERROR_BAD_ALLOC
    (err 1) -> the renderer never gets an EGL back buffer;
  * the composer scans compressed bytes as linear ABGR8888 -> black frame plus
    a yellow metadata stripe.

The port has no GPU driver for this compressed format (Mesa is softpipe), and
the MTK KMS scans the buffer as linear, so compression must be off.  The donor
already has the switch: GrallocDebug::DisableCompress() (called by
DetermineCompressType) reads a system bool and returns its inverse.  We make
it return true and, defensively, make DetermineCompressType return 0.
This restores the donor's linear target-size / stride pair (7680 * 3008 =
23,101,440), which composer ADDFB2, Mesa kms_swrast and the display all accept.
No rotation/portrait change is involved.

Patch (idempotent, byte-verified, VA-file = 0x1000):
  VA 0x2e490  GrallocDebug::DisableCompress       -> mov w0,#1 ; ret
  VA 0x23cf8  GrallocCompressionMgr::DetermineCompressType -> mov w0,#0 ; ret
"""
import hashlib
import pathlib
import struct

ROOT = pathlib.Path(__file__).resolve().parent.parent
TARGETS = [
    ROOT / "stage_new/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so",
    ROOT / "stage_new/system/hm_roots/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so",
]
# After patch_display_buffer_heap.py (b384), before this script.
PRE_SHA = "5d5ed8f571c28458f5fc79f6efc111ba12e2f2f5d63c9f0bd0fb2b783298dd55"
DELTA = 0x1000
PATCHES = [
    # first two instructions replaced; the rest of both functions is preserved
    (0x2e490, [0xd10143ff, 0xa9027bfd], [0x52800020, 0xd65f03c0],
     "GrallocDebug::DisableCompress -> return true"),
    (0x23cf8, [0xd10543ff, 0xa9107bfd], [0x52800000, 0xd65f03c0],
     "GrallocCompressionMgr::DetermineCompressType -> return 0"),
]

def words(data):
    out = []
    for va, _o, n, _why in PATCHES:
        for i in range(len(n)):
            out.append(struct.unpack_from("<I", data, va - DELTA + 4 * i)[0])
    return out

def patch_one(path):
    data = path.read_bytes()
    orig = hashlib.sha256(data).hexdigest()
    want = [w for _v, _o, n, _why in PATCHES for w in n]
    if words(data) == want:
        print("already patched %s sha256=%s" % (path.relative_to(ROOT), orig))
        return orig
    if orig != PRE_SHA:
        raise SystemExit("%s: unexpected donor sha256 %s and patch words absent" % (path, orig))
    buf = bytearray(data)
    for va, old, new, _why in PATCHES:
        for i, (o, n) in enumerate(zip(old, new)):
            off = va - DELTA + 4 * i
            cur = struct.unpack_from("<I", buf, off)[0]
            if cur != o:
                raise SystemExit("%s: unexpected word at VA 0x%x: 0x%08x (want 0x%08x)" %
                                 (path, va + 4 * i, cur, o))
            struct.pack_into("<I", buf, off, n)
    path.write_bytes(buf)
    after = hashlib.sha256(path.read_bytes()).hexdigest()
    if words(path.read_bytes()) != want:
        raise SystemExit("%s: patch did not stick" % path)
    print("patched %s sha256=%s" % (path.relative_to(ROOT), after))
    return after

def main():
    hashes = []
    for p in TARGETS:
        if not p.is_file():
            raise SystemExit("missing display buffer VDI: %s" % p)
        hashes.append(patch_one(p))
    if len(set(hashes)) != 1:
        raise SystemExit("display buffer VDI copies differ after patching: %r" % hashes)
    print("display buffer VDI linear-only patch complete: %s" % hashes[0])

if __name__ == "__main__":
    main()
