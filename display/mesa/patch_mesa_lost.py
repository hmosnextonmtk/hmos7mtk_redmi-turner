#!/usr/bin/env python3
"""b384: keep the OHOS EGL window surface retryable after a failed dequeue.

platform_ohos.c's update_buffers() marks the EGL surface Lost when the first
ANativeWindow_dequeueBuffer fails:

    if (!dri2_surf->buffer && !ohos_window_dequeue_buffer(dri2_surf)) {
        _eglLog(_EGL_WARNING, "ohos: could not dequeue buffer from window");
        dri2_surf->base.Lost = EGL_TRUE;
        return -1;
    }

b382/b383 show that a single failure during renderer startup (before the
allocator is usable, or while the HScreen surface is still being set up)
makes every later eglMakeCurrent/eglSwapBuffers return EGL_BAD_SURFACE
(0x300b) forever, even four minutes later when SceneBoard's first real frame
arrives.  NOP the Lost store so the dequeue is retried on the next frame.  A
genuine, permanent allocator failure then produces a clear dequeue warning per
frame instead of a bricked surface, and a transient one recovers by itself.

The store is `str w20, [x19, #0x34]` at VA 0x39298 in libEGL_impl.so
(file offset 0x38298; .text has VA == file offset + 0x1000).
"""
import hashlib
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TARGETS = [
    ROOT / "stage_new/system/lib64/libEGL_impl.so",
    ROOT / "stage_new/system/lib64/libEGL_mesa.so",
]
ORIG_SHA = "7e0c5c946f4720e65f31605afa008eb7a6dba92a63327ae7b35d7f743419b714"
DELTA = 0x1000
VA = 0x39298
OLD = 0xb9003674   # str w20, [x19, #0x34]
NEW = 0xd503201f   # nop


def patch_one(path: pathlib.Path) -> str:
    data = path.read_bytes()
    orig = hashlib.sha256(data).hexdigest()
    off = VA - DELTA
    cur = struct.unpack_from("<I", data, off)[0]
    if cur == NEW:
        print("already patched %s sha256=%s" % (path.relative_to(ROOT), orig))
        return orig
    if cur != OLD or orig != ORIG_SHA:
        raise SystemExit("%s: unexpected Mesa EGL (sha %s, word 0x%08x at 0x%x)" %
                         (path, orig, cur, VA))
    buf = bytearray(data)
    struct.pack_into("<I", buf, off, NEW)
    path.write_bytes(buf)
    after = hashlib.sha256(path.read_bytes()).hexdigest()
    if struct.unpack_from("<I", path.read_bytes(), off)[0] != NEW:
        raise SystemExit("%s: patch did not stick" % path)
    print("patched %s sha256=%s" % (path.relative_to(ROOT), after))
    return after


def main() -> int:
    hashes = []
    for p in TARGETS:
        if not p.is_file():
            raise SystemExit("missing Mesa EGL lib: %s" % p)
        hashes.append(patch_one(p))
    if len(set(hashes)) != 1:
        raise SystemExit("libEGL_impl/libEGL_mesa differ after patching: %r" % hashes)
    print("Mesa EGL surface-retry patch complete: %s" % hashes[0])
    return 0


if __name__ == "__main__":
    sys.exit(main())
