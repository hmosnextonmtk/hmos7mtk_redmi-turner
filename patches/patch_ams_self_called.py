#!/usr/bin/env python3
"""Make AMS's app-self checks work without OHOS access tokens (b366).

A donor app token is carried by the OHOS kernel token module and by the
one-way Binder identity extension.  This Android kernel has neither, and the
donor accesstoken_service exits at boot, so the AppSpawn child receives
accessTokenIdEx=0 and libop13compat publishes a synthetic per-pid HAP token.
AMS still compares IPCSkeleton::GetCallingTokenID() against the bundle's
recorded accessTokenId in its two self-call gates:

  AbilityManagerService::JudgeSelfCalled     0x2c6fd0
  AbilityManagerService::IsAppSelfCalled     0x31490c

A per-pid synthetic token can never equal the bundle token, so
AttachAbilityThread returns 2097177 (CHECK_PERMISSION_FAILED) and SceneBoard's
MainAbility service extension is never attached.  Android Binder does provide
the real peer UID, which is exactly the identity this check needs when there
is no token.  Replace the token comparison with a caller-UID vs app-UID
comparison in both functions:

  JudgeSelfCalled
    0x2c704c  bl GetCallingTokenID        -> bl GetCallingUid
    0x2c709c  ldr w23, [x0, #76]          -> ldr w23, [x0, #108]  (appInfo.uid)
    0x2c7288  ldr w23, [x0, #76]          -> ldr w23, [x0, #108]  (plugin caller)
  IsAppSelfCalled
    0x31492c  bl GetCallingTokenID        -> bl GetCallingUid
    0x314974  ldr w8, [x0, #76]           -> ldr w8, [x0, #108]

ApplicationInfo::accessTokenId is at +76 and uid at +108 in this donor
(uid is confirmed by AppMgrServiceInner::SetAppInfo reading BundleInfo+1004
for an ApplicationInfo base of +896).  Every word is verified before the
write; the patch is idempotent and aborts the build on any mismatch.
"""
import hashlib
import json
import struct
from pathlib import Path

TARGET = Path('stage_new/system/lib64/platformsdk/libabilityms.z.so')
REPORT = Path('out/ams-self-called-patch.json')
EXPECTED_BUILD_ID = '4c6d1fe3d938f26217583ff28ab110df'
EXPECTED_SIZE = 6886960

# address -> (original word, replacement word, description)
PATCHES = {
    0x2c704c: (0x940dc399, 0x940dc375,
               'JudgeSelfCalled: bl GetCallingTokenID -> GetCallingUid'),
    0x2c709c: (0xb9404c17, 0xb9406c17,
               'JudgeSelfCalled: appInfo.accessTokenId -> appInfo.uid'),
    0x2c7288: (0xb9404c17, 0xb9406c17,
               'JudgeSelfCalled(plugin): accessTokenId -> uid'),
    0x31492c: (0x940c8d61, 0x940c8d3d,
               'IsAppSelfCalled: bl GetCallingTokenID -> GetCallingUid'),
    0x314974: (0xb9404c08, 0xb9406c08,
               'IsAppSelfCalled: appInfo.accessTokenId -> appInfo.uid'),
}
ANCHORS = {
    0x2c70d8: 0x6b17027f,   # cmp w19, w23 (caller identity vs app identity)
    0x2c70dc: 0x54fff9e0,   # b.eq JudgeSelfCalled success path
    0x314978: 0x6b08027f,   # cmp w19, w8  (IsAppSelfCalled)
    0x637e20: 0x90000190,   # GetCallingUid@plt (stp target used above)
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
            raise SystemExit('ams patch: unexpected build-id note layout')
        return data[offset + 16:offset + 16 + descsz].hex()
    raise SystemExit('ams patch: no .note.gnu.build-id section')


def load_segments(data):
    e_phoff = struct.unpack_from('<Q', data, 0x20)[0]
    e_phentsize = struct.unpack_from('<H', data, 0x36)[0]
    e_phnum = struct.unpack_from('<H', data, 0x38)[0]
    segments = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type = u32(data, off)
        if p_type != 1:                     # PT_LOAD
            continue
        p_offset, p_vaddr, _paddr, p_filesz, _memsz = struct.unpack_from(
            '<QQQQQ', data, off + 8)
        segments.append((p_vaddr, p_offset, p_filesz))
    return segments


def offset_of(segments, address):
    for vaddr, file_offset, filesz in segments:
        if vaddr <= address < vaddr + filesz:
            return file_offset + address - vaddr
    raise SystemExit(f'ams patch: address {address:#x} is not in a PT_LOAD segment')


def main():
    if not TARGET.is_file():
        raise SystemExit(f'ams patch: missing {TARGET}')
    data = bytearray(TARGET.read_bytes())
    if len(data) != EXPECTED_SIZE:
        raise SystemExit(f'ams patch: {TARGET} is {len(data)} bytes, expected {EXPECTED_SIZE}')
    got_build_id = build_id(data)
    if got_build_id != EXPECTED_BUILD_ID:
        raise SystemExit(f'ams patch: build-id {got_build_id} != {EXPECTED_BUILD_ID}; '
                         'revalidate anchors before patching another AMS')
    segments = load_segments(data)
    for address, want in ANCHORS.items():
        got = u32(data, offset_of(segments, address))
        if got != want:
            raise SystemExit(f'ams patch: anchor {address:#x} is {got:#010x}, expected {want:#010x}')
    report = []
    for address, (before, after, note) in sorted(PATCHES.items()):
        off = offset_of(segments, address)
        got = u32(data, off)
        if got == before:
            struct.pack_into('<I', data, off, after)
            state = 'patched'
        elif got == after:
            state = 'already-patched'
        else:
            raise SystemExit(f'ams patch: {address:#x} is {got:#010x}, expected '
                             f'{before:#010x} or {after:#010x} ({note})')
        report.append(dict(address=f'{address:#x}', file_offset=f'{off:#x}',
                           before=f'{before:#010x}', after=f'{after:#010x}',
                           state=state, note=note))
    if any(item['state'] == 'patched' for item in report):
        TARGET.write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    REPORT.parent.mkdir(parents=True, exist_ok=True)
    REPORT.write_text(json.dumps(dict(file=str(TARGET), build_id=got_build_id,
                                      size=len(data), sha256=digest, patches=report),
                                 indent=2) + '\n')
    for item in report:
        print(f"ams patch: {item['address']} {item['note']} -> {item['state']}")


if __name__ == '__main__':
    main()
