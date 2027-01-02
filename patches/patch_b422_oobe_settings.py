#!/usr/bin/env python3
"""b422: the four OOBE keys always read "1", whatever the DataShare helper does.

b421 evidence (user + logs): SceneBoard's OobeService still believes OOBE is
unfinished.  `SCBOobeManager 15700010=0` (b418's helper now constructs) so the
JS error storm is gone, but the query itself goes into DataShare and comes back
empty, so `device_provisioned` / `user_setup_complete` /
`basic_statement_agreed` / `is_ota_finished` stay false and SceneBoard
relaunches `com.huawei.hmos.hwstartupguide` (app-crash.log: comm=
.hwstartupguide 61x; paramd `guide: killed` 20+).  The b400 cave only covered
the *helper is null* branch (0xf818) and the b407 `datashareErrorCode == -2`
branch (0xf7c0); with a real helper (b418) neither branch is taken.

b422 adds an unconditional early check at the entry of the same libsettings
query function (0xf514, called from the NAPI getValueSync method table):

    prologue 0xf514..0xf534
    0xf538 mov x22, x2     <- replaced by `b 0xefb4`
    0xf53c mov x19, x1
    0xf540 ldr x8, [x1,#8]  <- the early no-match returns here

The cave keeps the two old entry points working:
    0xefc0  mid   : b400/b407 branch sites (no-match: status -1, then 0xfbe0)
    0xefb4  early : the new detour (no-match: continue at 0xf540)
and for a matching key it writes "1" into AsyncCallbackInfo+0x50 and 0 into
status +0xa0, exactly like the b400 cave.  The early match clears the
uninitialised ref local at [x29,#-152] before jumping to the shared epilogue
at 0xfbe0, so the epilogue's decref is skipped (nothing was acquired yet).

The cave lives in the dead body of a never-called helper (0xefb4..0xf0af; no
branch anywhere targets it, and the 20 bytes past the old return at 0xf09c
are the tail of another unreachable block).  Idempotent; report in
out/b422-oobe-settings.json.
"""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SETTINGS = ROOT / 'stage_new/system/lib64/module/libsettings.z.so'
OUT = ROOT / 'out/b422-oobe-settings.json'

CAVE_VADDR = 0xEFB4
CAVE = bytes.fromhex(
    '3b000014'
    '1f2003d5'
    '1f2003d5'
    'f0031faa'
    '02000014'
    '1f2003d5'
    '69224239'
    'a9050037'
    '2a7d0153'
    '5f490071'
    '00010054'
    '5f4d0071'
    '80010054'
    '5f590071'
    '00020054'
    '5f3d0071'
    '80020054'
    '23000014'
    '6b9248b8'
    '8cac8c52'
    'cc2ead72'
    '7f010c6b'
    '80020054'
    '1d000014'
    '6b9248b8'
    'ac6e8e52'
    'ac4cae72'
    '7f010c6b'
    'c0010054'
    '17000014'
    '6b9248b8'
    '4c2c8c52'
    '6c2ead72'
    '7f010c6b'
    '00010054'
    '11000014'
    '6b9248b8'
    '2c6d8e52'
    'ecebad72'
    '7f010c6b'
    '40000054'
    '0b000014'
    '48008052'
    '68420139'
    '28068052'
    '68460139'
    '7f4a0139'
    '7fa200b9'
    '500000b4'
    'bf8316f8'
    'd9020014'
    '1f2003d5'
    '700000b4'
    '2e010014'
    '1f2003d5'
    '08008012'
    '68a200b9'
    'd2020014'
    '1f2003d5'
    'f60302aa'
    'f30301aa'
    '300080d2'
    'c8ffff17'
)
# b422 (buggy) body: identical except the three exits, which were
#   movz x17,#0xfbe0 ; br x17  /  movz x17,#0xf540 ; br x17  /  movz x17,#0xfbe0 ; br x17
# (absolute targets -> SIGSEGV at 0xf540 in the PIE).  Kept only so an image
# built by b422 can be repaired in place; b423 writes the relative branches.
CAVE_BAD = bytearray(CAVE)
for _o, _w in ((0x50, '117c9fd2'), (0x51, '20021fd6'), (0x53, '11a89ed2'),
               (0x54, '20021fd6'), (0x57, '117c9fd2'), (0x58, '20021fd6')):
    CAVE_BAD[_o * 4:_o * 4 + 4] = bytes.fromhex(_w)
CAVE_BAD = bytes(CAVE_BAD)

BR_SITE = 0xF538
BR_OLD = bytes.fromhex('f60302aa')          # mov x22, x2
BR_NEW = bytes.fromhex('9ffeff17')          # b 0xefb4
# The 20 bytes past the old return (0xf09c) are the tail of an unreachable
# block; assert they are the expected original bytes before overwriting.
TAIL_SITE = 0xF09C
TAIL_ORIG = bytes.fromhex('a0c300d1e10316aa')  # sub x0,x29,#0x30 ; mov x1,x22


def text_offset(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            addr, off, size = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if addr <= vaddr < addr + size:
                return off + vaddr - addr
    raise SystemExit('b422: %#x not in .text of %s' % (vaddr, path))


def main():
    rep = {'b422': True}
    d = bytearray(SETTINGS.read_bytes())
    off_cave = text_offset(SETTINGS, CAVE_VADDR)
    off_br = text_offset(SETTINGS, BR_SITE)
    off_tail = text_offset(SETTINGS, TAIL_SITE)
    cur_br = bytes(d[off_br:off_br + 4])
    cur_cave = bytes(d[off_cave:off_cave + 4])
    if cur_br == BR_NEW and bytes(d[off_cave:off_cave + len(CAVE)]) == CAVE:
        state = 'already-patched'
    elif cur_br == BR_NEW:
        # b423 repair: the b422 cave exited with `movz x17,#imm ; br x17`, an
        # absolute jump that faults in a PIE (si_addr 0xf540 / 0xfbe0).
        # Overwrite the whole cave with the relative-branch version.
        if bytes(d[off_cave:off_cave + len(CAVE_BAD)]) != CAVE_BAD:
            raise SystemExit('b422: cave at %#x is neither the b422 nor the b423 body: %s'
                             % (CAVE_VADDR, d[off_cave:off_cave + 8].hex()))
        d[off_cave:off_cave + len(CAVE)] = CAVE
        SETTINGS.write_bytes(d)
        state = 'repaired-abs-branch'
    elif cur_br == BR_OLD:
        # b400/b405/b407 state: the cave starts at 0xefc0 with ldrb w9,[x19,#136]
        if bytes(d[off_cave + 12:off_cave + 16]) != bytes.fromhex('69224239'):
            raise SystemExit('b422: 0xefc0 is not the b400 cave: %s'
                             % d[off_cave + 12:off_cave + 16].hex())
        if cur_cave != bytes.fromhex('7f2303d5'):
            raise SystemExit('b422: 0xefb4 is not the old dead prologue: %s' % cur_cave.hex())
        if bytes(d[off_tail:off_tail + 4]) != TAIL_ORIG[:4]:
            raise SystemExit('b422: 0xf09c unreachable block changed: %s'
                             % d[off_tail:off_tail + 4].hex())
        d[off_cave:off_cave + len(CAVE)] = CAVE
        d[off_br:off_br + 4] = BR_NEW
        SETTINGS.write_bytes(d)
        state = 'patched'
    else:
        raise SystemExit('b422: unexpected bytes at %#x: %s' % (BR_SITE, cur_br.hex()))
    d2 = SETTINGS.read_bytes()
    if bytes(d2[off_br:off_br + 4]) != BR_NEW or \
       bytes(d2[off_cave:off_cave + len(CAVE)]) != CAVE:
        raise SystemExit('b422: post-write verification failed')
    rep.update({
        'file': str(SETTINGS.relative_to(ROOT)),
        'state': state,
        'cave_vaddr': hex(CAVE_VADDR), 'cave_len': len(CAVE),
        'cave_end': hex(CAVE_VADDR + len(CAVE)),
        'detour_site': hex(BR_SITE), 'detour_file_offset': hex(off_br),
        'detour_bytes': BR_NEW.hex(),
        'entries': {'mid': hex(0xEFC0), 'early': hex(0xEFB4)},
        'keys': {'device_provisioned': 18, 'user_setup_complete': 19,
                 'basic_statement_agreed': 22, 'is_ota_finished': 15},
        'value_field': '+0x50', 'status_field': '+0xa0', 'key_field': '+0x88',
        'continuation': hex(0xF540), 'epilogue': hex(0xFBE0),
    })
    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    print('b422: OOBE early key check', state, 'cave', hex(CAVE_VADDR), len(CAVE),
          'bytes; detour at', hex(BR_SITE), '-> b', hex(CAVE_VADDR))


if __name__ == '__main__':
    main()
