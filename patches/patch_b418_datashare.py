#!/usr/bin/env python3
"""b418: make DataShareHelper::Creator return a non-null helper even when the
DataShare proxy is null (the state created by b414's GetFeatureInterface
fast-fail).

b414 patched CreateServiceHelper's *first* null check (0x42c74, the
DataShareSAConnection singleton probe) to fall through to construction, but the
construction path itself still had a second gate:

    DataShareHelper::CreateServiceHelper (0x42c34)
      ...
      0x42c70  bl   GetDataShareProxy()        -> shared_ptr proxy in [sp]
      0x42c98  bl   0x644fc (fills [sp] = proxy)
      0x42c9c  ldp  x22, x21, [sp]             x22 = proxy raw ptr
      0x42cbc  cbz  x22, 0x42d60               <-- still null => return null
      0x42cc0  bl   0x43e70                    real DataShareHelperImpl ctor

With b414's GetFeatureInterface stub every proxy lookup is empty, so x22 is
always 0 and CreateServiceHelper still returned nullptr -> Creator returned
null -> @ohos.data.dataShare threw 15700010 "The DataShareHelper is not
initialized successfully."  B414's log still had 46 of those and SetRoot=0.

b418: turn the 0x42cbc `cbz x22, 0x42d60` into NOP so the real helper object is
constructed (0x43e70 -> DataShareHelperImpl::DataShareHelperImpl(std::string,
bool) at 0x52480, which only builds its own DataShareConnectionBase and never
touches the null proxy).  Every helper method still takes the null proxy and
fails fast, but the NAPI gets a valid object and stops throwing 15700010.
Creator's own gates are untouched: b405 GetSilentProxyStatus = E_OK
(0x42dec) and b414's skip of the singleton null check (0x42c74).

Report: out/b418-datashare.json.
"""
import json
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
CONSUMER = ROOT / 'stage_new/system/lib64/platformsdk/libdatashare_consumer.z.so'
OUT = ROOT / 'out/b418-datashare.json'

# vaddr -> (original little-endian bytes, patched bytes, description)
PATCHES = [
    (0x42CBC, bytes.fromhex('360500b4'), bytes.fromhex('1f2003d5'),
     'CreateServiceHelper: cbz x22,0x42d60 (proxy null -> return null) -> nop (construct helper anyway)'),
    (0x42C74, bytes.fromhex('06000014'), bytes.fromhex('06000014'),
     'b414 CreateServiceHelper singleton-null bypass (kept / verified)'),
]


def text_off(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            a, o, s = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if a <= vaddr < a + s:
                return o + vaddr - a
    raise SystemExit('b418: %#x not in .text of %s' % (vaddr, path))


def main():
    data = bytearray(CONSUMER.read_bytes())
    rep = {'b418': True, 'file': str(CONSUMER), 'patches': []}
    for vaddr, orig, new, what in PATCHES:
        off = text_off(CONSUMER, vaddr)
        cur = bytes(data[off:off + max(len(orig), len(new))])
        if cur[:len(new)] == new:
            state = 'already'
        elif cur[:len(orig)] == orig:
            data[off:off + len(new)] = new
            state = 'patched'
        else:
            raise SystemExit('b418: unexpected bytes at %#x: %s' % (vaddr, cur.hex()))
        rep['patches'].append({'vaddr': hex(vaddr), 'file_offset': hex(off),
                               'state': state, 'orig': orig.hex(), 'new': new.hex(),
                               'what': what})
        print('b418:', state, hex(vaddr), what)
    CONSUMER.write_bytes(data)
    OUT.write_text(json.dumps(rep, indent=2) + '\n')


if __name__ == '__main__':
    main()
