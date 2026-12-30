#!/usr/bin/env python3
"""b405: let SceneBoard/MMI get a DataShare helper again, and make the
@ohos.settings observer registration succeed when no helper exists.

b404 (first boot with b402's fast-fail) logged, every second:
  SCBOobeManager: registerSettings init helper error:
    {"code":15700010,"message":"The DataShareHelper is not initialized successfully."}
The JS @ohos.data.dataShare createDataShareHelper() (libdatashare.z.so) calls
OHOS::DataShare::DataShareHelper::Creator(token, "…?Proxy=true", "", -1, …);
b402 made CreateServiceHelper return null, so Creator returns null and the JS
throws 15700010 -> SCBOobeManager.init never resolves -> no root scene/desktop.

Three changes here:
1. libdatashare_consumer: REVERT the b402 stubs (CreateServiceHelper 0x42c34 and
   GetDataShareServiceProxy 0x64c54 get their original prologues back) so a real
   helper can be created when the DataShare service answers.
2. libdatashare_consumer: stub DataShareHelper::GetSilentProxyStatus (0x42dec)
   to return E_OK.  b401's boot order made BMS ready, but the silent-proxy
   metadata lookup still fails on this port ("GetBMSAndMetaDataStatus: Get
   metaData fail, bundleName:com.ohos.settingsdata" because
   DeviceManagerAdapter::GetLocalDevice().uuid is empty).  Creator() gates its
   result on GetSilentProxyStatus == E_OK, so without this the helper is still
   null.  With E_OK the helper (service proxy) is returned; observer
   registration goes through DataObsMgr and needs no metadata.
3. libsettings: npai_settings_register_observer's null-helper branch returned
   JS false (0x257d4 -> bl 0xdc40(env, 0)); make it return true
   (mov w1,#1 at 0x257f4) so @ohos.settings.registerObserver resolves instead
   of making callers throw (FloatingNavigationInfoMgr / MMI).

Report out/b405-settings-datashare.json.
"""
import json
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
CONSUMER = ROOT / 'stage_new/system/lib64/platformsdk/libdatashare_consumer.z.so'
SETTINGS = ROOT / 'stage_new/system/lib64/module/libsettings.z.so'
OUT = ROOT / 'out/b405-settings-datashare.json'

# b402 stubs to undo
CSH_ADDR, CSH_STUB = 0x42C34, bytes.fromhex('e00308aa1f0100f91f0500f9c0035fd6')
CSH_ORIG = bytes.fromhex('8f0200f0ef1545f9ef011dcaef011eca')
GDSP_ADDR, GDSP_STUB = 0x64C54, bytes.fromhex('e00308aa1f0100f9c0035fd6')
GDSP_ORIG = bytes.fromhex('8f0100b0ef1545f9ef011dcaef011eca')

# GetSilentProxyStatus -> E_OK
GSPS_ADDR = 0x42DEC
GSPS_ORIG = bytes.fromhex('8f0200f0ef1545f9ef011dcaef011eca')
GSPS_STUB = bytes.fromhex('e0031f2ac0035fd6')   # mov w0, wzr ; ret

# npai_settings_register_observer null branch: return true instead of false
OBS_ADDR = 0x257F4
OBS_ORIG = bytes.fromhex('e1031f2a')            # mov w1, wzr
OBS_TRUE = bytes.fromhex('21008052')            # mov w1, #1


def text_offset(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            addr, off, size = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if addr <= vaddr < addr + size:
                return off + vaddr - addr
    raise SystemExit('b405: %#x not in .text of %s' % (vaddr, path))


def main():
    rep = {'b405': True, 'consumer': [], 'settings': []}
    d = bytearray(CONSUMER.read_bytes())

    def patch(data, path, name, vaddr, want_orig, new):
        off = text_offset(path, vaddr)
        cur = bytes(data[off:off + max(len(want_orig), len(new))])
        if cur[:len(new)] == new:
            st = 'already'
        elif cur[:len(want_orig)] == want_orig:
            data[off:off + len(new)] = new
            st = 'patched'
        else:
            raise SystemExit('b405: unexpected bytes for %s at %#x: %s' % (name, vaddr, cur.hex()))
        return {'name': name, 'vaddr': hex(vaddr), 'offset': hex(off), 'state': st, 'bytes': new.hex()}

    rep['consumer'].append(patch(d, CONSUMER, 'revert b402 CreateServiceHelper stub',
                                 CSH_ADDR, CSH_STUB, CSH_ORIG))
    rep['consumer'].append(patch(d, CONSUMER, 'revert b402 GetDataShareServiceProxy stub',
                                 GDSP_ADDR, GDSP_STUB, GDSP_ORIG))
    rep['consumer'].append(patch(d, CONSUMER, 'GetSilentProxyStatus -> E_OK',
                                 GSPS_ADDR, GSPS_ORIG, GSPS_STUB))
    CONSUMER.write_bytes(d)

    s = bytearray(SETTINGS.read_bytes())
    rep['settings'].append(patch(s, SETTINGS, 'register_observer null-helper -> true',
                                 OBS_ADDR, OBS_ORIG, OBS_TRUE))
    SETTINGS.write_bytes(s)

    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    for e in rep['consumer'] + rep['settings']:
        print('b405:', e['state'], e['name'], e['vaddr'])
    print('wrote', OUT)


if __name__ == '__main__':
    main()
