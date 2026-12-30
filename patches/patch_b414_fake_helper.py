#!/usr/bin/env python3
"""b414: make @ohos.data.dataShare.createDataShareHelper return a helper that
never blocks and never throws 15700010.

b412/b413: SceneBoard's SCBOobeManager / IntelligentSceneManager call
createDataShareHelper -> libdatashare_consumer DataShareHelper::Creator ->
CreateServiceHelper -> GetServiceProxy() -> ... -> GetFeatureInterface ->
binder (blocks, b406/b410) or returns null (b407/b409) -> Creator null ->
napi throws 15700010 (loop every ~80 s, no root scene).

b414 bet (two edits, one behaviour):
1. libdatashare_common 0x553f4 GetFeatureInterface -> empty sptr (fast fail,
   no binder): re-apply the b407 stub so every proxy lookup returns instantly.
2. libdatashare_consumer 0x42c74 CreateServiceHelper: the "proxy is null ->
   return nullptr" branch (cbz x0, 0x42ce0) becomes "fall through to the
   helper construction" (b 0x42c8c), so CreateServiceHelper returns a real
   DataShareHelperImpl with a null proxy.  Creator's GetSilentProxyStatus stub
   (0x42dec E_OK) then accepts it, napi wraps it in a JS object with all the
   helper methods (registerObserver/unregisterObserver/query/...), and every
   data operation fails fast (proxy null) instead of blocking or throwing.
Runnable report: out/b414-fake-helper.json.
"""
import json, pathlib, re, subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
COMMON = ROOT / 'stage_new/system/lib64/platformsdk/libdatashare_common.z.so'
CONSUMER = ROOT / 'stage_new/system/lib64/platformsdk/libdatashare_consumer.z.so'
OUT = ROOT / 'out/b414-fake-helper.json'


def text_off(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            a, o, s = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if a <= vaddr < a + s:
                return o + vaddr - a
    raise SystemExit('b414: %#x not in .text' % vaddr)


def patch(data, path, name, vaddr, orig, new):
    off = text_off(path, vaddr)
    cur = bytes(data[off:off + max(len(orig), len(new))])
    if cur[:len(new)] == new:
        st = 'already'
    elif cur[:len(orig)] == orig:
        data[off:off + len(new)] = new
        st = 'patched'
    else:
        raise SystemExit('b414: unexpected bytes for %s at %#x: %s' % (name, vaddr, cur.hex()))
    return {'name': name, 'vaddr': hex(vaddr), 'state': st, 'bytes': new.hex()}


rep = {'b414': True, 'patches': []}
d = bytearray(COMMON.read_bytes())
rep['patches'].append(patch(d, COMMON, 'GetFeatureInterface -> empty sptr (no binder)',
                            0x553F4,
                            bytes.fromhex('6f0000d0ef0540f9ef011dca'),
                            bytes.fromhex('e00308aa1f0100f9c0035fd6')))
COMMON.write_bytes(d)

c = bytearray(CONSUMER.read_bytes())
rep['patches'].append(patch(c, CONSUMER, 'CreateServiceHelper: proxy null check -> helper construction',
                            0x42C74,
                            bytes.fromhex('600300b4'),          # cbz x0, 0x42ce0
                            bytes.fromhex('06000014')))         # b   0x42c8c
CONSUMER.write_bytes(c)
OUT.write_text(json.dumps(rep, indent=2) + '\n')
for e in rep['patches']:
    print('b414:', e['state'], e['name'], e['vaddr'])
