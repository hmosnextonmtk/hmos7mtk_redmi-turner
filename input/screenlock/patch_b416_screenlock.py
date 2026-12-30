#!/usr/bin/env python3
"""b416: make the official SceneBoard lock-screen UI use the no-password
(disabled-lock) path without touching any credential state.

Evidence (b415): /data/service/el1/public/screenlock/screenlock_state.xml is
written false for user 0/100 again (b415), but the donor ScreenLock UI goes
through module/libscreenlock.z.so's hidden NAPI getters:

  NAPI_IsScreenLockDisabled(user)   - calls the real ScreenLockManager proxy,
                                      checks status 0x04a40000, then converts
                                      its bool result with napi_get_boolean.
                                      A credentalless user still gets false /
                                      or the strong-auth bouncer path.
  NAPI_IsSecureMode()               - async executor stores the GetSecure bool
                                      at async-context offset 200; the
                                      completion lambda converts it with
                                      napi_get_boolean.

The OnePlus 13 reference (lockscreen-v16/NOTES.md) changed exactly those two
boolean conversions (only at the success/completion site) to: disabled=true,
secure=false.  This port has no SceneBoard-side preload for libscreenlock's
NAPI, so the same two sites are patched directly in the library (the change is
equivalent to forcing the napi_get_boolean argument at that site):

  * 0x11c00  `ldurb w1, [x29, #-48]`   -> `mov w1, #1`
      (NAPI_IsScreenLockDisabled after the real proxy returned 0x04a40000;
       the log line at 0x11bb8 still prints the real [isDisabled] value)
  * 0x150d8  `strb w8, [x19, #200]`    -> `strb wzr, [x19, #200]`
      (NAPI_IsSecureMode async completion; the "exec allowed = %d" log still
       prints the real GetSecure result because it logs before the store)

Everything else is untouched: IsScreenLocked, IsDeviceLocked, Unlock,
GetStrongAuth, Set/GetScreenLockDisabled, credential storage and account
verification.  b415's screenlock_state.xml=false and the
/data/service/el1/public/kpad/screenlock_disabled fallback stay.

Offsets verified against this image's libscreenlock.z.so:
  .text vaddr 0xd000, file offset 0xc000; sites at file 0x10c00 / 0x140d8.
"""
import json
import pathlib
import sys

LIB = pathlib.Path('stage_new/system/lib64/module/libscreenlock.z.so')
TEXT_VADDR = 0xD000
TEXT_OFF = 0xC000

# (vaddr, original word, patched word, meaning)
PATCHES = [
    (0x11C00, 0x385D03A1, 0x52800021,
     'NAPI_IsScreenLockDisabled success: ldurb w1,[x29,#-48] -> mov w1,#1'),
    (0x150D8, 0x39032268, 0x3903227F,
     'NAPI_IsSecureMode completion: strb w8,[x19,#200] -> strb wzr,[x19,#200]'),
]


def main():
    if not LIB.is_file():
        sys.exit('b416: %s missing' % LIB)
    data = bytearray(LIB.read_bytes())
    out = []
    for vaddr, old, new, what in PATCHES:
        off = TEXT_OFF + (vaddr - TEXT_VADDR)
        if off + 4 > len(data):
            sys.exit('b416: site beyond file: %#x' % vaddr)
        cur = int.from_bytes(data[off:off + 4], 'little')
        if cur == old:
            data[off:off + 4] = new.to_bytes(4, 'little')
            state = 'patched'
        elif cur == new:
            state = 'already-patched'
        else:
            sys.exit('b416: unexpected word at %#x: %08x (want %08x or %08x)'
                     % (vaddr, cur, old, new))
        out.append({'vaddr': hex(vaddr), 'file_offset': hex(off),
                    'orig': '%08x' % old, 'patched': '%08x' % new,
                    'state': state, 'what': what})
        print('b416 screenlock %#x %s: %s' % (vaddr, state, what))
    LIB.write_bytes(bytes(data))
    pathlib.Path('out').mkdir(exist_ok=True)
    with open('out/b416-screenlock.json', 'w') as f:
        json.dump({'lib': str(LIB), 'patches': out}, f, indent=2)
        f.write('\n')


if __name__ == '__main__':
    main()
