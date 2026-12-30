#!/usr/bin/env python3
"""Classify the K Pad built-in panel as an internal RSScreen (reference parity).

The OnePlus 13 port private-mounted a rebuilt librender_service.z.so whose only
relevant change was ordering HdiScreen::GetScreenCapability before the
"capability type == 10 (INVALID)" classification in RSScreen::PhysicalScreenInit.
The donor capability constructor defaults to {type=1, phyWidth=1921,
phyHeight=1081}; the original code therefore classifies the built-in panel as
EXTERNAL before the HDI query replaces type with 10.

Our donor (HUAWEI MatePad Pro, XYAO) has the same order:

  0x5e3120  ldr  w8, [x20, #80]      ; RSScreenCapability::type (default 1)
  0x5e3124  cmp  w8, #10
  0x5e3128  b.ne 0x5e314c            ; -> SetScreenType(EXTERNAL = 1)
  ...
  0x5e317c  mov  x0, x20
  0x5e3180  bl   RSScreen::ScreenCapabilityInit   ; type=10, 1880x3008 from HDI
  0x5e3184  mov  x0, x20
  0x5e3188  bl   RSScreen::InitDisplayPropertyForHardCursor

ScreenCapabilityInit is called unconditionally right after the classification,
so the fix is only to stop the stale default from choosing EXTERNAL.  Our
composer VDI hard-codes capability type 10 (tools/composer/composer_vdi.c), so
forcing the type==10 branch is equivalent to the reference reorder on this
device and leaves the real HDI width/height query untouched.

Only the one conditional branch is replaced with NOP.  The build-id and every
anchor word are verified first; a mismatch aborts the build instead of guessing.
The patch is idempotent: a second run sees the NOP and changes nothing.
"""
import hashlib
import json
import struct
from pathlib import Path

TARGET = Path('stage_new/system/lib64/librender_service.z.so')
REPORT = Path('out/render-screen-patch.json')
EXPECTED_BUILD_ID = 'd2cb395050a24e9a5bd4734045a2502f'
EXPECTED_SIZE = 8208392
PATCH_ADDRESS = 0x5e3128
ORIGINAL_WORD = 0x54000121          # b.ne 0x5e314c
NOP = 0xd503201f
ANCHORS = {
    0x5e3120: 0xb9405288,           # ldr w8, [x20, #80]
    0x5e3124: 0x7100291f,           # cmp w8, #10
    0x5e312c: 0x9102c3e8,           # first instruction of the internal branch
    0x5e3148: 0x1400000d,           # internal branch join
    0x5e314c: 0x910283e8,           # first instruction of the external branch
    0x5e317c: 0xaa1403e0,           # mov x0, x20
    0x5e3180: 0x9400022e,           # bl RSScreen::ScreenCapabilityInit
    0x5e3184: 0xaa1403e0,           # mov x0, x20
    0x5e3188: 0x940002c5,           # bl RSScreen::InitDisplayPropertyForHardCursor
    0x5e3a38: 0xd503237f,           # ScreenCapabilityInit entry: pacibsp
    0x5e3a64: 0xf9400c00,           # ScreenCapabilityInit: ldr x0, [x0, #24]
    0x5e3a74: 0x940618db,           # ScreenCapabilityInit: bl HdiScreen::GetScreenCapability
}


def u32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def build_id(data):
    e_shoff = struct.unpack_from('<Q', data, 0x28)[0]
    e_shentsize = struct.unpack_from('<H', data, 0x3a)[0]
    e_shnum = struct.unpack_from('<H', data, 0x3c)[0]
    e_shstrndx = struct.unpack_from('<H', data, 0x3e)[0]
    headers = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name, typ = struct.unpack_from('<II', data, off)
        flags, addr, offset, size = struct.unpack_from('<QQQQ', data, off + 8)
        headers.append((name, typ, addr, offset, size))
    strtab = headers[e_shstrndx][3]
    for name, typ, addr, offset, size in headers:
        end = data.find(b'\0', strtab + name)
        if data[strtab + name:end] != b'.note.gnu.build-id':
            continue
        namesz, descsz, ntype = struct.unpack_from('<III', data, offset)
        if ntype != 3 or namesz != 4 or data[offset + 12:offset + 16] != b'GNU\0':
            raise SystemExit('renderer patch: unexpected build-id note layout')
        desc = data[offset + 16:offset + 16 + descsz]
        return desc.hex()
    raise SystemExit('renderer patch: no .note.gnu.build-id section')


def load_offsets(data):
    e_phoff = struct.unpack_from('<Q', data, 0x20)[0]
    e_phentsize = struct.unpack_from('<H', data, 0x36)[0]
    e_phnum = struct.unpack_from('<H', data, 0x38)[0]
    segments = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags = struct.unpack_from('<II', data, off)
        if p_type != 1:                      # PT_LOAD
            continue
        p_offset, p_vaddr, _paddr, p_filesz, _memsz = struct.unpack_from('<QQQQQ', data, off + 8)
        segments.append((p_vaddr, p_offset, p_filesz))
    return segments


def offset_of(segments, address):
    for vaddr, file_offset, filesz in segments:
        if vaddr <= address < vaddr + filesz:
            return file_offset + address - vaddr
    raise SystemExit(f'renderer patch: address {address:#x} is not in a PT_LOAD segment')


def main():
    if not TARGET.is_file():
        raise SystemExit(f'renderer patch: missing {TARGET}')
    data = bytearray(TARGET.read_bytes())
    if len(data) != EXPECTED_SIZE:
        raise SystemExit(f'renderer patch: {TARGET} is {len(data)} bytes, expected {EXPECTED_SIZE}')
    got_build_id = build_id(data)
    if got_build_id != EXPECTED_BUILD_ID:
        raise SystemExit(f'renderer patch: build-id {got_build_id} != {EXPECTED_BUILD_ID}; '
                         'revalidate the anchors before patching another renderer')
    segments = load_offsets(data)
    for address, expected in ANCHORS.items():
        offset = offset_of(segments, address)
        actual = u32(data, offset)
        if actual != expected:
            raise SystemExit(f'renderer patch: anchor {address:#x} is {actual:#010x}, '
                             f'expected {expected:#010x}; refusing to guess')
    branch_offset = offset_of(segments, PATCH_ADDRESS)
    original = u32(data, branch_offset)
    # imm19 of the conditional branch must point at the external-branch start.
    if original == ORIGINAL_WORD:
        if PATCH_ADDRESS + (((original >> 5) & 0x7ffff) << 2) != 0x5e314c:
            raise SystemExit('renderer patch: b.ne target is not 0x5e314c; refusing to guess')
        struct.pack_into('<I', data, branch_offset, NOP)
        changed = True
    elif original == NOP:
        changed = False
    else:
        raise SystemExit(f'renderer patch: {PATCH_ADDRESS:#x} is {original:#010x}, '
                         'neither the expected b.ne nor a NOP')
    if changed:
        TARGET.write_bytes(data)
    report = {
        'file': str(TARGET),
        'build_id': got_build_id,
        'sha256_after': hashlib.sha256(bytes(data)).hexdigest(),
        'anchor_address': hex(PATCH_ADDRESS),
        'before': f'{ORIGINAL_WORD:#010x}',
        'after': f'{NOP:#010x}',
        'changed': changed,
        'reason': 'RSScreen::PhysicalScreenInit reads the default capability.type=1 '
                  'before ScreenCapabilityInit() replaces it with the HDI type=10; '
                  'force the internal branch (reference HMOS7_RENDER_SCREEN_LIBRARY parity)',
        'hdi_query_preserved': 'ScreenCapabilityInit at 0x5e3180 still queries HdiScreen',
    }
    REPORT.parent.mkdir(parents=True, exist_ok=True)
    REPORT.write_text(json.dumps(report, indent=2) + '\n')
    print('render-screen-type: %s -> %s at %#x (changed=%s, build-id %s)' %
          (report['before'], report['after'], PATCH_ADDRESS, changed, got_build_id))


if __name__ == '__main__':
    main()
