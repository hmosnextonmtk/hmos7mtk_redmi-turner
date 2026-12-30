#!/usr/bin/env python3
"""b400: (1) @ohos.settings returns "1" for the four OOBE keys.

b399 made `getDataShareHelper` return a null helper so `getValueSync` cannot
block in DataShare's GetFeatureInterface any more.  The side effect observed
on the b399 device: `QueryValue` keeps the caller's default (status -1), so
`SCBOobeManager` reads device_provisioned / user_setup_complete /
basic_statement_agreed / is_ota_finished as falsy, keeps OOBE enabled and
relaunches com.huawei.hmos.hwstartupguide every few seconds; the desktop
(`SCBDesktop9`) is only drawn once (uptime 283, one 4352/4352 frame) and the
b399 frames then go back to snb=30 (status bar only) / snb=0.

This patch adds a code cave (inside the now-dead body of the stubbed
getDataShareHelper, 0xefc0) and redirects the "helper is null" path of
`QueryValue` (0xf818) there.  The cave looks at the key string
(`AsyncCallbackInfo+0x88`, libc++ short string -> data at +0x89) and if it is
one of

    device_provisioned (18) / user_setup_complete (19) /
    basic_statement_agreed (22) / is_ota_finished (15)

it writes the value "1" into `AsyncCallbackInfo+0x50` (the std::string
`napi_get_value_sync_ext` checks at 0x11624) and sets status (+0xa0) to 0, so
`getValueSync` returns "1" instead of the JS default.  Every other key keeps
the b399 behaviour (status -1, JS default returned, no throw).

(2) the same b399 boot logged 25 `GetSaWrap SA:180 selinux denied` from
display_engine_service / ui_service / multimodalinput while
/sys/fs/selinux/enforce is 0 (kpad-paramd t=2 writes 0 and reads 0 back).
SAMGR's userspace check is `CheckGetSAPermission` ->
`ServiceChecker::GetServiceCheck(sid, "180") == 0`
(libservice_checker.z.so).  Patch the five ServiceChecker check entry points
to `mov w0, #0; ret` (allow), matching the permissive policy the rest of the
image relies on; this removes the "selinux denied" error code the client
wrapper reports for GetSystemAbility/CheckSystemAbility.

Idempotent; report in out/b400-oobe-selinux.json.
"""
import json
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
SETTINGS = ROOT / 'stage_new/system/lib64/module/libsettings.z.so'
CHECKER = ROOT / 'stage_new/system/lib64/chipset-sdk/libservice_checker.z.so'
OUT = ROOT / 'out/b400-oobe-selinux.json'

CAVE_VADDR = 0xEFC0
CAVE = bytes.fromhex('69224239490500372a7d01535f490071000100545f4d0071800100545f590071000200545f3d007180020054200000146b9248b88cac8c52cc2ead727f010c6b800200541a0000146b9248b8ac6e8e52ac4cae727f010c6bc0010054140000146b9248b84c2c8c526c2ead727f010c6b000100540e0000146b9248b82c6d8e52ecebad727f010c6b4000005408000014480080526842013928068052684601397f4a01397fa200b9de0200140800801268a200b9db020014')
BR_SITE = 0xF818
BR = bytes.fromhex('eafdff17')
BR_ORIG = bytes.fromhex('08008012')

# ServiceChecker::{GetServiceCheck,AddServiceCheck,ListServiceCheck,
# GetRemoteServiceCheck,AddRemoteServiceCheck}
CHECKER_VADDRS = {
    0x5538: 'ListServiceCheck',
    0x57EC: 'GetServiceCheck',
    0x5A98: 'AddServiceCheck',
    0x6998: 'GetRemoteServiceCheck',
    0x6AB4: 'AddRemoteServiceCheck',
}
ALLOW = bytes.fromhex('e0031f2ac0035fd6')  # mov w0, wzr ; ret


def text_offset(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            addr, off, size = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if addr <= vaddr < addr + size:
                return off + vaddr - addr
    raise SystemExit('b400: %#x not in .text of %s' % (vaddr, path))


def main():
    rep = {'b400': True, 'settings': {}, 'service_checker': []}

    # ---- libsettings: OOBE keys -> "1" ----------------------------------
    data = bytearray(SETTINGS.read_bytes())
    off_cave = text_offset(SETTINGS, CAVE_VADDR)
    off_br = text_offset(SETTINGS, BR_SITE)
    if bytes(data[off_br:off_br + 4]) == BR:
        state = 'already-patched'
    elif bytes(data[off_br:off_br + 4]) == BR_ORIG:
        data[off_cave:off_cave + len(CAVE)] = CAVE
        data[off_br:off_br + 4] = BR
        SETTINGS.write_bytes(data)
        state = 'patched'
    else:
        raise SystemExit('b400: unexpected bytes at %#x: %s' % (off_br, data[off_br:off_br + 4].hex()))
    rep['settings'] = {
        'file': str(SETTINGS.relative_to(ROOT)),
        'branch_site': hex(BR_SITE), 'file_offset': hex(off_br),
        'cave': hex(CAVE_VADDR), 'cave_len': len(CAVE),
        'state': state,
        'keys': {'device_provisioned': 18, 'user_setup_complete': 19,
                 'basic_statement_agreed': 22, 'is_ota_finished': 15},
        'value_field': '+0x50', 'status_field': '+0xa0', 'key_field': '+0x88',
    }

    # ---- libservice_checker: SA permission check -> allow ----------------
    data = bytearray(CHECKER.read_bytes())
    for vaddr, name in sorted(CHECKER_VADDRS.items()):
        off = text_offset(CHECKER, vaddr)
        cur = bytes(data[off:off + 8])
        if cur == ALLOW:
            st = 'already-patched'
        elif cur[:4] in (b'\x1f\x23\x03\xd5', b'\x7f\x23\x03\xd5') or cur[0] == 0x2f:
            data[off:off + 8] = ALLOW
            st = 'patched'
        else:
            raise SystemExit('b400: unexpected prologue for %s at %#x: %s' % (name, vaddr, cur.hex()))
        rep['service_checker'].append({'name': name, 'vaddr': hex(vaddr),
                                      'file_offset': hex(off), 'state': st})
    CHECKER.write_bytes(data)
    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    print('b400: settings OOBE cave', state, 'at', hex(off_br), '; cave', hex(CAVE_VADDR), len(CAVE), 'bytes')
    for e in rep['service_checker']:
        print('b400: service_checker', e['name'], e['state'], e['vaddr'])
    print('wrote', OUT)


if __name__ == '__main__':
    main()
