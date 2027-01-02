#!/usr/bin/env python3
"""b423: the OOBE cave exits must be PC-relative branches (/ PI E absolute jump crash).

b422 shipped the libsettings OOBE key-check cave with

    movz x17, #0xfbe0 ; br x17     (0xf07c/0xf080, 0xf098/0xf09c)
    movz x17, #0xf540 ; br x17     (0xf088/0xf08c)

`br x17` is an *absolute* jump: in the PIE the library is mapped high, so the
CPU fetched from 0x000000000000f540.  b422's entry detour at 0xf538 runs for
<em>every</em> getValueSync call, and every non-OOBE key takes the no-match path
into that `br 0xf540`, so SceneBoard and location crashed immediately:

    appspawn.log  KpadCrash: signal=11 ... si_addr=0xf540 ... pc=0xf540
                  lr_site=/system/lib64/module/libsettings.z.so+0xf018
                  comm=ohos.sceneboard and i.hmos.location
    paramd.log    set persist.sceneboard.restart=0  x720
                  SetRootSceneSessionCreated=0, PRESENT=0 -> black screen

b400's old cave never showed this because its exits were already PC-relative
`b` instructions (0xf068: 140002de -> b 0xfbe0) and its entry was only reached
from the helper-null / errorCode==-2 branches (never taken in b421).

b423 rewrites the three exits as relative branches (AArch64 `b` = 0x14000000 |
((target - pc) >> 2), all targets well inside +-128 MB):

    0xf07c -> 0xfbe0 : (0xfbe0-0xf07c)>>2 = 0x2d9 -> 0x140002d9  (le d9020014)
    0xf088 -> 0xf540 : (0xf540-0xf088)>>2 = 0x12e -> 0x1400012e  (le 2e010014)
    0xf098 -> 0xfbe0 : (0xfbe0-0xf098)>>2 = 0x2d2 -> 0x140002d2  (le d2020014)

each followed by a nop (the old `br` slot).  The cave keeps its exact layout
and length (0xefb4..0xf0af), so the entry bytes, the mid entry 0xefc0, the
b400/b407 branch sites 0xf818/0xf7c0 and the detour 0xf538 are untouched.
Idempotent; report in out/b423-oobe-cave-branch.json.
"""
import json
import pathlib
import re
import struct
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
SETTINGS = ROOT / 'stage_new/system/lib64/module/libsettings.z.so'
OUT = ROOT / 'out/b423-oobe-cave-branch.json'

CAVE_START = 0xEFB4
CAVE_END = 0xF0B0            # exclusive
# (site, bad pair, good encoding, target)
EXITS = [
    (0xF07C, 0xF080, 0xD29F7C11, 0xD61F0220, 0x140002D9, 0xFBE0),  # match -> epilogue
    (0xF088, 0xF08C, 0xD29EA811, 0xD61F0220, 0x1400012E, 0xF540),  # early no-match -> continue
    (0xF098, 0xF09C, 0xD29F7C11, 0xD61F0220, 0x140002D2, 0xFBE0),  # mid no-match -> epilogue
]
NOP = 0xD503201F


def text_offset(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            a, o, sz = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if a <= vaddr < a + sz:
                return o + vaddr - a
    raise SystemExit('b423: %#x not in .text of %s' % (vaddr, path))


def expected_encoding(site, target):
    return 0x14000000 | (((target - site) >> 2) & 0x03FFFFFF)


def main():
    rep = {'b423': True, 'exits': [], 'checks': []}
    d = bytearray(SETTINGS.read_bytes())
    for site, brslot, bad_movz, bad_br, want, target in EXITS:
        if expected_encoding(site, target) != want:
            raise SystemExit('b423: internal encoding check failed at %#x' % site)
        o1, o2 = text_offset(SETTINGS, site), text_offset(SETTINGS, brslot)
        w1, w2 = struct.unpack_from('<I', d, o1)[0], struct.unpack_from('<I', d, o2)[0]
        if w1 == bad_movz and w2 == bad_br:
            struct.pack_into('<I', d, o1, want)
            struct.pack_into('<I', d, o2, NOP)
            state = 'patched'
        elif w1 == want and w2 == NOP:
            state = 'already'
        else:
            raise SystemExit('b423: unexpected bytes at %#x/%#x: %08x %08x'
                             % (site, brslot, w1, w2))
        rep['exits'].append({'site': hex(site), 'br_slot': hex(brslot),
                             'want': '0x%08x' % want, 'target': hex(target),
                             'state': state})
    SETTINGS.write_bytes(d)

    # verify: no BR (br xN) anywhere in the cave, and every exit decodes to its target
    d2 = SETTINGS.read_bytes()
    bad = []
    off = text_offset(SETTINGS, CAVE_START)
    n = CAVE_END - CAVE_START
    for k in range(0, n, 4):
        w = struct.unpack_from('<I', d2, off + k)[0]
        if (w & 0xFFFFFC1F) == 0xD61F0000:      # BR xN
            bad.append(hex(CAVE_START + k))
    if bad:
        raise SystemExit('b423: absolute br instructions remain in the cave: ' + ', '.join(bad))
    for site, brslot, _, _, want, target in EXITS:
        w = struct.unpack_from('<I', d2, text_offset(SETTINGS, site))[0]
        if w != want:
            raise SystemExit('b423: exit at %#x is %08x, expected %08x' % (site, w, want))
        if struct.unpack_from('<I', d2, text_offset(SETTINGS, brslot))[0] != NOP:
            raise SystemExit('b423: exit slot at %#x is not a nop' % brslot)
        if (w & 0xFC000000) == 0x14000000:
            imm = w & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 0x04000000
            if site + (imm << 2) != target:
                raise SystemExit('b423: exit at %#x does not land on %#x' % (site, target))
    # the entry detour and both cave entries must be exactly as b422 left them
    for v, want, what in ((0xF538, 0x17FFFE9F, 'detour b 0xefb4'),
                          (0xEFB4, 0x1400003B, 'early entry b early_entry'),
                          (0xEFC0, 0xAA1F03F0, 'mid entry mov x16,xzr'),
                          (0xEFCC, 0x39422269, 'key check ldrb')):
        got = struct.unpack_from('<I', d2, text_offset(SETTINGS, v))[0]
        if got != want:
            raise SystemExit('b423: %s at %#x changed: %08x != %08x' % (what, v, got, want))
        rep['checks'].append({'vaddr': hex(v), 'word': '0x%08x' % got, 'what': what})
    rep.update({'file': str(SETTINGS.relative_to(ROOT)),
                'cave': [hex(CAVE_START), hex(CAVE_END)]})
    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    print('b423: OOBE cave exits are PC-relative (0xf07c->0xfbe0 0x140002d9, '
          '0xf088->0xf540 0x1400012e, 0xf098->0xfbe0 0x140002d2); no br in cave')


if __name__ == '__main__':
    main()
