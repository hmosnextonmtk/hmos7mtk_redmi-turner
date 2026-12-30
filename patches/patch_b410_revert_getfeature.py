#!/usr/bin/env python3
"""b410: keep the b407 GetFeatureInterface fast-fail reverted.

b409 (with b407's stub) showed a JS_ERROR storm (JSE849=20, SetRoot=0) while
b406 (without it) had SetRoot=1/15700010=0.  patch_b407_datashare.py re-applies
the stub on every build, so this step runs after it and restores the original
prologue; GetSilentProxyStatus(E_OK), register_observer(true), the QueryValue
-2 -> OOBE-cave branch, the b399 stub and the b400 cave all stay.
"""
import pathlib, re, subprocess
p = pathlib.Path(__file__).resolve().parents[1] / 'stage_new/system/lib64/platformsdk/libdatashare_common.z.so'
out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
for line in out.splitlines():
    m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
    if m:
        base, off = int(m.group(1), 16), int(m.group(2), 16)
        break
o = off + (0x553F4 - base)
d = bytearray(p.read_bytes())
cur = bytes(d[o:o + 12])
ORIG = bytes.fromhex('6f0000d0ef0540f9ef011dca')
STUB = bytes.fromhex('e00308aa1f0100f9c0035fd6')
if cur == ORIG:
    print('b410: GetFeatureInterface already original')
elif cur == STUB:
    d[o:o + 12] = ORIG
    p.write_bytes(d)
    print('b410: GetFeatureInterface reverted to original prologue')
else:
    raise SystemExit('b410: unexpected bytes at 0x553f4: ' + cur.hex())
