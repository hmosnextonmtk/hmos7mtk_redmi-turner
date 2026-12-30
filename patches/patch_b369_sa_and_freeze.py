#!/usr/bin/env python3
"""b369: stop the SceneBoard main-process THREAD_BLOCK kill and supply its SAs.

Evidence from the b368 boot (device_info/desktop_install.log,
harmony-kmsg-latest.txt):

  LIFECYCLE_TIMEOUT (faultType 3) was reported for
  com.ohos.sceneboard:EngineServiceAbility:N ("ability:EngineServiceAbility
  foreground timeout"), the engineservice UIExtensionAbility that hosts the
  wallpaper engine.  The main SceneBoard process was not killed by that
  lifecycle timeout: 11629/11880/18398 were ended after AppDfr reported
  THREAD_BLOCK_6S / THREAD_BLOCK_3S (freeze_20261220210139_18398.txt,
  THREAD_BLOCK_3S reportTimes:2), i.e. AppFreeze (faultType 3), because their
  main thread was continuously busy for >6 s during startup.

  The startup stalls are visible in the same log and are environmental:
    - SA 1301 (distributeddata) finished OnStart after 132846 ms, then its
      process exited cleanly 41 s later (idle delay-unload); SceneBoard started
      ~90 s later and logged 89 "Load SA: 1301 failed" plus hundreds of
      RdbManagerImpl / data_share_manager_impl failures.
    - SA 2802 (locationhub) and 1120/1121 (wifi_manager_service) are
      "ondemand": true in their init configs.  The kpad init never started
      them (no ServiceStart line, no SA insert), so SceneBoard's
      Locator::WaitLoadStateChange blocked 1 s per attempt and WifiDeviceImpl
      retried "failed to get DEVICE_SERVICE" for seconds.

This script does two things:

  1) libappkit_native.z.so: OHOS::AppExecFwk::Watchdog::CheckReportEvent(long)
     is the in-process watchdog's "report this THREAD_BLOCK?" gate.  The
     b368 log's "watchdog.cpp353 In Background, thread may be blocked in, not
     report time" is this function skipping the report while the app is
     treated as background.  Evidence: 24506 logged the same two lines
     ("watchdog.cpp391" then "watchdog.cpp353 ... In Background ... enableCheck:
     1") and was not killed, while 18398 (same startup, foreground transient)
     reported THREAD_BLOCK_6S and was force-exited after THREAD_BLOCK_3S
     reportTimes:2.  Force CheckReportEvent to return false: the main thread's
     busy startup then cannot trigger the 30 s SIGKILL restart loop, while the
     extension's separate LIFECYCLE_TIMEOUT path (foundation/Ext -> AppDfr ->
     AppMS) still returns an error and retries, so the wallpaper-engine start
     is not silently turned into a hang.  (lib64/libappkit_native.z.so is a
     symlink to this one file.)

  2) locationhub / wifi_manager_service init services: set "ondemand": false
     so init starts their processes at boot.  Their SAs are run-on-create:false
     and the keepalive daemon drives SAMGR's LoadSystemAbility for them.
"""
import json
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SYS = ROOT / 'stage_new' / 'system'
OUT = ROOT / 'out' / 'b369-sa-freeze-patches.json'


def main():
    report = {}

    # --- 1) app Watchdog THREAD_BLOCK report gate ---------------------------
    # .text vaddr 0x9b0ac -> file offset 0x9a0ac; CheckReportEvent at vaddr 0x13d780.
    #   d503237f pacibsp
    #   d102c3ff sub sp, sp, #0xb0
    # Replace the first 8 bytes with "mov w0, #0 ; ret" (no report).
    lib = SYS / 'lib64' / 'platformsdk' / 'libappkit_native.z.so'
    data = bytearray(lib.read_bytes())
    text_vaddr, text_off = 0x9b0ac, 0x9a0ac
    vaddr = 0x13d780
    off = vaddr - text_vaddr + text_off
    before = list(struct.unpack_from('<2I', data, off))
    want = [0x52800000, 0xd65f03c0]
    if before == want:
        state = 'already patched'
    elif before == [0xd503237f, 0xd102c3ff]:
        data[off:off + 8] = struct.pack('<2I', *want)
        lib.write_bytes(bytes(data))
        state = 'patched'
    else:
        raise SystemExit('libappkit_native CheckReportEvent prologue mismatch at '
                         '0x%x: %s' % (vaddr, ' '.join('0x%x' % w for w in before)))
    report['watchdog_report_gate'] = {
        'file': str(lib.relative_to(ROOT)),
        'function': 'OHOS::AppExecFwk::Watchdog::CheckReportEvent(long)',
        'vaddr': '0x%x' % vaddr,
        'state': state,
        'before': ' '.join('0x%x' % w for w in before),
        'after': ' '.join('0x%x' % w for w in want),
        'effect': 'THREAD_BLOCK reports return false; main-process force-exit loop stops',
    }

    # --- 2) start locationhub and wifi_manager_service at boot ----------------
    cfg_edits = [
        ('etc/init/locationsa.cfg', 'locationhub'),
        ('etc/init/wifi_standard.cfg', 'wifi_manager_service'),
    ]
    init_report = []
    for rel, service in cfg_edits:
        path = SYS / rel
        d = json.loads(path.read_text())
        found = None
        for s in d.get('services', []):
            if s.get('name') == service:
                found = s
                break
        if found is None:
            raise SystemExit('%s has no service %s' % (path, service))
        was = found.get('ondemand')
        if was is False:
            state = 'already off'
        else:
            found['ondemand'] = False
            path.write_text(json.dumps(d, indent=4) + '\n')
            state = 'ondemand false'
        init_report.append({
            'file': str(path.relative_to(ROOT)),
            'service': service,
            'before_ondemand': was,
            'after_ondemand': found.get('ondemand'),
            'state': state,
        })
    report['init_services'] = init_report

    OUT.write_text(json.dumps(report, indent=2) + '\n')
    print('b369: AppExecFwk::Watchdog::CheckReportEvent forced false (%s)' %
          report['watchdog_report_gate']['state'])
    for r in init_report:
        print('b369: %s %s ondemand %s -> %s (%s)' %
              (r['service'], r['file'], r['before_ondemand'],
               r['after_ondemand'], r['state']))


if __name__ == '__main__':
    main()
