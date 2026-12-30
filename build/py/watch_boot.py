#!/usr/bin/env python3
"""Observe a boot test without writing to the connected phone."""
import argparse
import datetime
import os
from pathlib import Path
import stat
import subprocess
import time

p = argparse.ArgumentParser()
p.add_argument('out', type=Path)
p.add_argument('--seconds', type=int, default=240)
a = p.parse_args()
a.out.mkdir(parents=True, exist_ok=True)
serial = '3B1F4UE5MS13HQRR'
last = None
end = time.monotonic() + a.seconds
while time.monotonic() < end:
    usb = []
    for d in Path('/sys/bus/usb/devices').iterdir():
        try:
            vendor = (d / 'idVendor').read_text().strip()
            if vendor not in ('22d9', '18d1', '05c6'):
                continue
            bus = int((d / 'busnum').read_text())
            dev = int((d / 'devnum').read_text())
            ma, mi = map(int, (d / 'dev').read_text().split(':'))
            node = Path(f'/dev/bus/usb/{bus:03}/{dev:03}')
            node.parent.mkdir(parents=True, exist_ok=True)
            if not node.exists():
                os.mknod(node, stat.S_IFCHR | 0o660, os.makedev(ma, mi))
            usb.append((d.name, vendor, (d / 'idProduct').read_text().strip(), str(node)))
        except (OSError, ValueError):
            pass
    if not usb:
        # Cable role negotiation after the target reboots can turn the Android
        # host into a peripheral. Request only its data role back to host.
        role = Path('/sys/class/typec/port0/data_role')
        try:
            if '[device]' in role.read_text():
                role.write_text('host\n')
                print('Restored Droidspaces host USB data role', flush=True)
        except OSError:
            pass
        # Some negotiations lose the Type-C partner and leave the controller
        # at "none" despite cached data_role=host.
        if not Path('/sys/bus/usb/devices/usb2').exists():
            controller = Path('/sys/class/usb_role/a600000.ssusb-role-switch/role')
            try:
                if controller.read_text().strip() == 'none':
                    controller.write_text('host\n')
                    print('Restored Droidspaces USB controller host role', flush=True)
            except OSError:
                pass
    try:
        state = subprocess.check_output(['adb', 'devices', '-l'], stderr=subprocess.STDOUT, timeout=5).decode()
    except (OSError, subprocess.SubprocessError) as e:
        state = str(e)
    value = (usb, state)
    if value != last:
        line = f'{datetime.datetime.now().isoformat()} USB={usb} ADB={state.strip()}'
        print(line, flush=True)
        with (a.out / 'connection.log').open('a') as f:
            f.write(line + '\n')
        last = value
    if serial in state and 'device ' in state:
        try:
            result = subprocess.check_output(['adb', '-s', serial, 'shell',
                'cat /proc/sys/kernel/random/boot_id; readlink /proc/1/exe; uname -a; getprop sys.boot_completed 2>/dev/null; '
                'cat /data/harmony/logs/entry.txt 2>/dev/null; '
                'ls -l /mnt/vendor/oplusreserve/harmony_dsu_logs 2>/dev/null; '
                'cat /metadata/gsi/dsu/booted 2>/dev/null; exit 0'], stderr=subprocess.STDOUT, timeout=6).decode()
            (a.out / 'latest_state.txt').write_text(result)
            if len(result.splitlines()) >= 2 and result.splitlines()[1].strip() == '/system/bin/init.ohos':
                print('HARMONY_DSU_BRIDGE_REACHED', flush=True)
                subprocess.run(['adb', '-s', serial, 'pull', '/data/harmony/logs', str(a.out / 'harmony_logs')], timeout=30)
                break
        except (OSError, subprocess.SubprocessError):
            pass
    time.sleep(2)
