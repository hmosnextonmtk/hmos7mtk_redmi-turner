#!/usr/bin/env python3
"""b402: make every DataShare *service* helper creation fail fast.

b401 fixed the boot order (SA 1301 now starts only after BMS is ready, gate
opened at uptime 209) but DataShare still cannot serve: after BMS resolves
(uptime >= 229) the service logs "GetBMSAndMetaDataStatus: Get metaData fail,
bundleName:com.ohos.settingsdata, tableName:SETTINGSDATA" because
DataShareDbConfig::QueryMetaData() needs DeviceManagerAdapter::GetLocalDevice().uuid
(device_manager dmkit GetLocalDeviceInfo fails on this port) and the fallback
ExtensionConnectAdaptor::TryAndWait() -> DataShareConnection::
ConnectDataShareExtAbility() returns -1 ("ret = -1" from multimodalinput).
So every settings observer creation blocks in the binder call
DataShareKvServiceProxy::GetFeatureInterface and SceneBoard dies again with
LIFECYCLE_TIMEOUT (b401: PRESENT=1 frame only, 2 freeze stacks with
createDataShareHelper / registerNavigationInfoSettingData, 117 LIFECYCLE_TIMEOUT).

Two entry points are stubbed, both on the b400/b401 freeze stacks and both
returning their value through x8 (sret) - verified from the prologues
("mov x19, x8") and from the callers' null checks:

1. OHOS::DataShare::DataShareHelper::CreateServiceHelper(extUri, bundleName, isSystem)
   real function 0x42c34 (exported thunk at 0x84db0 -> b 0x42c34; stack pc
   0x42c98 = +0x64) -> 16 bytes: mov x0,x8; str xzr,[x8]; str xzr,[x8,#8]; ret
   returns an empty std::shared_ptr<DataShareHelper>.
   Covers DataShareHelper::Creator (both overloads, *before* GetSilentProxyStatus)
   and libsettings' createDataShareHelper / getDataShareHelper.

2. OHOS::DataShare::DataShareManagerImpl::GetDataShareServiceProxy()
   0x64c54 (stack pc 0x64cf4 = +0xa0, caller DataShareManagerImpl::GetProxy at
   0x645d8 checks the returned sptr for null at 0x646b0) -> 8 bytes:
   mov x0,x8; str xzr,[x8]; ret, returns an empty sptr.
   Covers the remaining direct GetSilentProxyStatus / GetProxy callers that do
   not go through CreateServiceHelper.

Net effect: libsettings get/create helper -> null -> getValueSync keeps the
caller's default with status -1 (b399 stub) except the 4 OOBE keys which the
b400 cave still answers with "1" (that path is QueryValue's helper-null branch,
untouched); registerNavigationInfoSettingData / settings observers return
immediately instead of blocking the main thread.

Idempotent; report out/b402-datashare-fastfail.json.
"""
import json
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
# the real file; lib64/libdatashare_consumer.z.so is a symlink to this one
LIB = ROOT / 'stage_new/system/lib64/platformsdk/libdatashare_consumer.z.so'
OUT = ROOT / 'out/b402-datashare-fastfail.json'

CSH_ADDR = 0x42C34          # DataShareHelper::CreateServiceHelper (real)
CSH_ORIG = bytes.fromhex('8f0200f0ef1545f9ef011dcaef011eca')
CSH_STUB = bytes.fromhex('e00308aa1f0100f91f0500f9c0035fd6')  # mov x0,x8; str xzr,[x8]; str xzr,[x8,#8]; ret

GDSP_ADDR = 0x64C54         # DataShareManagerImpl::GetDataShareServiceProxy
GDSP_ORIG = bytes.fromhex('8f0100b0ef1545f9ef011dcaef011eca')
GDSP_STUB = bytes.fromhex('e00308aa1f0100f9c0035fd6')         # mov x0,x8; str xzr,[x8]; ret


def text_offset(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            addr, off, size = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if addr <= vaddr < addr + size:
                return off + vaddr - addr
    raise SystemExit('b402: %#x not in .text of %s' % (vaddr, path))


def patch_one(data, path, name, vaddr, orig, stub):
    off = text_offset(path, vaddr)
    cur = bytes(data[off:off + max(len(stub), len(orig))])
    if cur[:len(stub)] == stub:
        state = 'already-patched'
    elif cur[:len(orig)] == orig:
        data[off:off + len(stub)] = stub
        state = 'patched'
    else:
        raise SystemExit('b402: unexpected bytes for %s at %#x: %s' % (name, vaddr, cur.hex()))
    return {'name': name, 'vaddr': hex(vaddr), 'file_offset': hex(off),
            'stub_hex': stub.hex(), 'state': state}


def main():
    data = bytearray(LIB.read_bytes())
    rep = {'b402': True, 'file': str(LIB.relative_to(ROOT)), 'patches': []}
    rep['patches'].append(patch_one(data, LIB, 'DataShareHelper::CreateServiceHelper',
                                    CSH_ADDR, CSH_ORIG, CSH_STUB))
    rep['patches'].append(patch_one(data, LIB, 'DataShareManagerImpl::GetDataShareServiceProxy',
                                    GDSP_ADDR, GDSP_ORIG, GDSP_STUB))
    LIB.write_bytes(data)
    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    for p in rep['patches']:
        print('b402:', p['name'], p['state'], p['vaddr'], 'offset', p['file_offset'])
    print('wrote', OUT)


if __name__ == '__main__':
    main()
