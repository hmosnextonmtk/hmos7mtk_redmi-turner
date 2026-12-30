#!/usr/bin/env python3
"""b373: keep SA 1301 (distributeddata) registered instead of dying 41 s after
its OnStart finished.

b372 evidence (device_info/hilog-dist-all.log, the per-pid stream of the first
distributeddata process, pid 12828):

  1797946575.864  SA:1301 OpenSo 223ms
  1797946708.556  SAFWK: Publish SA:1301 result:0,spend:0ms
                  KvStoreDataService: Start distributedata Success, Publish ret: 1
                  SAFWK: Start OnStart-SA:1301 finished, spend:132690 ms
  1797946709.68   (RdbServiceImpl::AfterOpen XCollie armed, 30 s, RECOVERY)
  1797946739.681  XCollie: AfterOpen blocked, after timeout 30000 ,process will exit
  1797946749.682  XCollie: Process is going to exit, reason:timeout
  1797946749.815  init restarts distributeddata (pid 25017); its Publish gets
                  result:29201 and never registers

So b371's 41 s exit was NOT SAMGR RefCountCollect: the SA did publish, and the
process itself exited because the distributeddata RdbServiceImpl::AfterOpen
runs under an XCollie with flag 3 (XCOLLIE_LOG | XCOLLIE_RECOVERY) and a 30 s
default timeout.  AfterOpen blocks in DmAdapter::GetLocalDevice()/DHDM while the
on-demand device_manager SA 4802 is still loading (SAMGR's 1 MiB SAMGR-tag
stream shows the DHDM client polling SA 4607/4802 from t=90 s until the 4802
load succeeds at t=196 s).  With the SA lost, the installer's 420 s wait never
sees 1301; the restarted instance publishes with 29201.

This patch does two things:

1) libdistributeddatasvc.z.so at the AfterOpen XCollie construction
   (RdbServiceImpl::AfterOpen, vaddr 0x219d90):
       mov w2, #0x3   ; XCollie::XCOLLIE_LOG | XCOLLIE_RECOVERY
   ->  mov w2, #0x1   ; XCOLLIE_LOG only
   The timeout (w3 = 30 s) stays, so the 30 s diagnostic still fires, but the
   recovery path ("process will exit") is no longer armed.  The RDB open
   request still waits for DmAdapter, but a transient DeviceManager startup can
   no longer kill SA 1301.  (Source semantics: dfx/xcollie.h and
   adapter/dfx/src/xcollie_impl.cpp in distributeddatamgr_datamgr_service.)

2) etc/init/device_manager.cfg: start device_manager (SA 4802) at boot instead
   of only on the BOOT_COMPLETED on-demand event.  The same fix was applied to
   locationhub/wifi_manager_service in b369.  Remove "start-on-demand" and set
   "ondemand": false so init starts the process with the other boot services;
   this gives it the ~100 s it needs before distributeddata's AfterOpen.
"""
import json
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SYS = ROOT / 'stage_new' / 'system'
OUT = ROOT / 'out' / 'b373-sa1301-afteropen-patches.json'


def main():
    report = {}

    # --- 1) RdbServiceImpl::AfterOpen XCollie: drop XCOLLIE_RECOVERY ---------
    lib = SYS / 'lib64' / 'libdistributeddatasvc.z.so'
    data = bytearray(lib.read_bytes())
    text_vaddr, text_off = 0x0e8000, 0x0e7000
    vaddr = 0x219d90
    off = vaddr - text_vaddr + text_off
    before = struct.unpack_from('<I', data, off)[0]
    want = 0x52800022  # mov w2, #0x1
    orig = 0x52800062  # mov w2, #0x3
    if before == want:
        state = 'already patched'
    elif before == orig:
        struct.pack_into('<I', data, off, want)
        lib.write_bytes(bytes(data))
        state = 'patched'
    else:
        raise SystemExit('libdistributeddatasvc AfterOpen flags mismatch at '
                         '0x%x: 0x%x (expected 0x%x)' % (vaddr, before, orig))
    # Verify the following instruction is still the 30 s timeout immediate.
    timeout_off = (0x219d94 - text_vaddr) + text_off
    timeout = struct.unpack_from('<I', data, timeout_off)[0]
    if timeout != 0x528003c3:
        raise SystemExit('AfterOpen timeout instruction changed: 0x%x' % timeout)
    report['afteropen_xcollie'] = {
        'file': str(lib.relative_to(ROOT)),
        'function': 'OHOS::DistributedRdb::RdbServiceImpl::AfterOpen',
        'vaddr': '0x%x' % vaddr,
        'state': state,
        'before': '0x%x' % orig,
        'after': '0x%x' % want,
        'timeout_vaddr': '0x219d94',
        'timeout_imm': 30,
        'effect': 'AfterOpen XCollie logs only; RECOVERY no longer exits the distributeddata process',
    }

    # --- 2) start device_manager (SA 4802) at boot ---------------------------
    path = SYS / 'etc' / 'init' / 'device_manager.cfg'
    d = json.loads(path.read_text())
    svc = None
    for s in d.get('services', []):
        if s.get('name') == 'device_manager':
            svc = s
            break
    if svc is None:
        raise SystemExit('%s has no device_manager service' % path)
    was_ondemand = svc.get('ondemand')
    had_trigger = 'start-on-demand' in svc
    removed = None
    if was_ondemand is False and not had_trigger:
        state = 'already boot-start'
    else:
        svc['ondemand'] = False
        removed = svc.pop('start-on-demand', None)
        state = 'boot-start'
    # b369 showed that "ondemand": false alone does not make init start a
    # service at boot (locationhub/wifi were still started by keepalive's
    # LoadSystemAbility).  Add the explicit early-boot "start" command used by
    # accesstoken_service and the other boot services.
    jobs = d.setdefault('jobs', [])
    early = next((j for j in jobs if j.get('name') == 'early-boot'), None)
    added_start = False
    if early is None:
        jobs.append({'name': 'early-boot', 'cmds': ['start device_manager']})
        added_start = True
    elif 'start device_manager' not in early.get('cmds', []):
        early.setdefault('cmds', []).append('start device_manager')
        added_start = True
    path.write_text(json.dumps(d, indent=4) + '\n')
    report['device_manager_boot_start'] = {
        'file': str(path.relative_to(ROOT)),
        'service': 'device_manager',
        'before_ondemand': was_ondemand,
        'after_ondemand': svc.get('ondemand'),
        'start_on_demand_removed': had_trigger,
        'early_boot_start_added': added_start,
        'state': state,
    }
    print('b373: AfterOpen XCollie recovery cleared (%s)' % report['afteropen_xcollie']['state'])
    print('b373: device_manager ondemand %s -> %s, start-on-demand removed=%s (%s)' %
          (was_ondemand, svc.get('ondemand'), had_trigger, state))

    OUT.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
