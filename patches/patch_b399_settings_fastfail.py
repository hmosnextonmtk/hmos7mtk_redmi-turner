#!/usr/bin/env python3
"""b399: make @ohos.settings' helper creation fail fast (no DataShare block).

Why
---
b398 kept SA 1301 (distributeddata) alive with the 1 s keepalive.  SceneBoard's
ServiceExtension onCreate then reached `settings.getValueSync` and **blocked** in
`DataShareManagerImpl::GetDataShareServiceProxy()` ->
`DataShareKvServiceProxy::GetFeatureInterface("data_share")` because the
DataShare service's binder workers were saturated (`GetBMSAndMetaDataStatus:
CalledInfo failed! ret:1050` = E_BMS_NOT_READY, its BMS proxy is null, so every
silent-proxy check is slow / the service is busy).  The freeze stack of
LIFECYCLE_TIMEOUT_20261227111927_16580_stack is exactly:

  ioctl -> WriteBinder -> WaitForCompletion -> SendRequest ->
  IPCObjectProxy::SendRequest -> DataShareKvServiceProxy::GetFeatureInterface ->
  DataShareManagerImpl::GetDataShareServiceProxy -> GetProxy ->
  DataShareHelper::CreateServiceHelper -> OHOS::Settings::getDataShareHelper ->
  QueryValue -> GetValueExecuteExt -> napi_get_value_sync_ext

so SceneBoard was killed by LIFECYCLE_TIMEOUT every 60-90 s before it could
draw (b397 rendered 4 frames only because SA 1301 had died and the same call
failed fast with "dataShareHelper from proxy is null").

What this patch does
--------------------
`OHOS::Settings::getDataShareHelper` (libsettings.z.so, 0xefa4, returns
std::shared_ptr<DataShareHelper> via the x8 return slot) is replaced by

    str xzr, [x8]        ; shared_ptr::ptr = nullptr
    str xzr, [x8, #8]    ; shared_ptr::ctl = nullptr
    mov x0, x8
    ret

i.e. the settings API behaves as if DataShare were unavailable: `QueryValue`
sees a null helper, keeps the caller's default value and sets status = -1, and
`ThrowError(status)` (0xd704) only throws for status == -2, so
`settings.getValueSync(...)` returns the default **without blocking and without
throwing**.  This is the state b397's post-crash boot had (which rendered the
desktop).  It is deliberately limited to the @ohos.settings NAPI module; no
other DataShare consumer, no system library and no DataShare service code is
touched.  Reads return defaults and writes fail until the real fix (clients'
GetSystemAbility(180/401) "GetSaWrap ... not start") lands.

Only bytes [0xefa4, 0xefb4) are overwritten; the original prologue is
`pacibsp; sub sp, sp, #0x1c0; stp x29,x30,...`, replaced by a leaf stub that
never touches LR/stack, so the PAC prologue/epilogue of the callers is intact.
"""
import json
import pathlib
import re
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
ELFF = ROOT / 'stage_new/system/lib64/module/libsettings.z.so'
OUT = ROOT / 'out/b399-settings-fastfail.json'
VADDR = 0xEFA4                      # OHOS::Settings::getDataShareHelper
STUB = bytes.fromhex('1f0100f91f0500f9e00308aac0035fd6')
ORIG = bytes.fromhex('2f0100b0eff545f9ef011dcaef011eca')  # adrp/ldr/eor/eor (first 16 bytes)


def vaddr_to_off(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)', line)
        if not m:
            continue
        name, addr, off, size = m.group(1), int(m.group(2), 16), int(m.group(3), 16), int(m.group(4), 16)
        if addr <= vaddr < addr + size:
            return off + (vaddr - addr), name
    raise SystemExit('b399: vaddr %#x not in any section' % vaddr)


def main():
    data = bytearray(ELFF.read_bytes())
    off, sec = vaddr_to_off(ELFF, VADDR)
    cur = bytes(data[off:off + len(STUB)])
    if cur == STUB:
        state = 'already-patched'
    elif cur == ORIG:
        data[off:off + len(STUB)] = STUB
        ELFF.write_bytes(data)
        state = 'patched'
    else:
        raise SystemExit('b399: unexpected bytes at %#x: %s' % (off, cur.hex()))
    rep = {
        'b399': True,
        'file': str(ELFF.relative_to(ROOT)),
        'section': sec,
        'symbol': 'OHOS::Settings::getDataShareHelper(napi_env*, sptr<IRemoteObject>, std::string, AsyncCallbackInfo*)',
        'vaddr': hex(VADDR),
        'file_offset': hex(off),
        'state': state,
        'stub_hex': STUB.hex(),
        'reason': 'settings helper creation fails fast instead of blocking in DataShareKvServiceProxy::GetFeatureInterface (b398 LIFECYCLE_TIMEOUT stack)',
    }
    OUT.write_text(json.dumps(rep, indent=2) + '\n')
    print('b399 settings getDataShareHelper fast-fail:', state, 'at', hex(off), 'section', sec)
    print('wrote', OUT)


if __name__ == '__main__':
    main()
