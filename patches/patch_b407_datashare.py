#!/usr/bin/env python3
"""b407: stop the remaining DataShare binder block and the QueryValue throw.

b406 freeze: registerNavigationInfoSettingData -> libsettings createDataShareHelper
-> libdatashare_consumer CreateServiceHelper -> libdatashare_common
DataShareKvServiceProxy::GetFeatureInterface (pc 0x55588) -> binder
WaitForCompletion.  b405 had restored CreateServiceHelper and only stubbed
GetSilentProxyStatus, so every helper creation enters the DataShare service again.

1. libdatashare_common.z.so: DataShareKvServiceProxy::GetFeatureInterface
   (0x553f4, returns sptr<IRemoteObject> via x8) -> empty sptr (no binder).
2. libsettings.z.so: QueryValue's datashareErrorCode == -2 path (0xf7c0
   "mov w8,#-2; b 0xf9cc" -> ThrowError 201) now branches to the b400 cave at
   0xefc0, which returns "1" for the four OOBE keys and status -1 (JS default,
   no throw) for everything else.
Runnable report: out/b407-datashare.json.
"""
import json, pathlib, re, subprocess
ROOT = pathlib.Path(__file__).resolve().parents[1]
COMMON = ROOT / 'stage_new/system/lib64/platformsdk/libdatashare_common.z.so'
SETTINGS = ROOT / 'stage_new/system/lib64/module/libsettings.z.so'
OUT = ROOT / 'out/b407-datashare.json'

def text_off(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            a, o, s = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if a <= vaddr < a + s:
                return o + vaddr - a
    raise SystemExit('b407: %#x not in .text' % vaddr)

def patch(data, path, name, vaddr, orig, new):
    off = text_off(path, vaddr)
    cur = bytes(data[off:off + max(len(orig), len(new))])
    if cur[:len(new)] == new:
        st = 'already'
    elif cur[:len(orig)] == orig:
        data[off:off + len(new)] = new
        st = 'patched'
    else:
        raise SystemExit('b407: unexpected bytes for %s at %#x: %s' % (name, vaddr, cur.hex()))
    return {'name': name, 'vaddr': hex(vaddr), 'offset': hex(off), 'state': st, 'bytes': new.hex()}

rep = {'b407': True, 'patches': []}
d = bytearray(COMMON.read_bytes())
rep['patches'].append(patch(d, COMMON, 'DataShareKvServiceProxy::GetFeatureInterface -> empty sptr',
                            0x553f4,
                            bytes.fromhex('6f0000d0ef0540f9ef011dca'),
                            bytes.fromhex('e00308aa1f0100f9c0035fd6')))  # b414 re-applies; b410 reverts
# b410: A/B revert - GetFeatureInterface back to the original prologue so the
# b406 DataShare behaviour returns (b409: JS_ERROR storm / SetRoot=0 appeared
# only after b407 stubbed this function).  See B410 report.
COMMON.write_bytes(d)

s = bytearray(SETTINGS.read_bytes())
rep['patches'].append(patch(s, SETTINGS, 'QueryValue errorCode==-2 -> OOBE cave (no ThrowError)',
                            0xf7c0,
                            bytes.fromhex('2800801282000014'),
                            bytes.fromhex('00feff171f2003d5')))
SETTINGS.write_bytes(s)
OUT.write_text(json.dumps(rep, indent=2) + '\n')
for e in rep['patches']:
    print('b407:', e['state'], e['name'], e['vaddr'])
