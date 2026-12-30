#!/usr/bin/env python3
"""Take composer_host/allocator_host out of system init's hands.

The K Pad composer_host was started by init and killed by SIGKILL roughly
2.5 s after every start.  /system/etc/init/graphic.cfg also has render_service's
on-restart job run "reset allocator_host" and "reset composer_host" (init reset
is stop+start, and stop escalates to SIGKILL).  paramd now owns both hosts
(see tools/paramd/paramd.c, hdfsup_tick), so init must neither start nor
reset them; otherwise two hdf_devhost instances fight over the same HDF host
id and the same display service.

Idempotent: safe to run on every build.  Keeps the JSON structure otherwise
untouched.
"""
import json
import pathlib
import sys

HOSTS = ("composer_host", "allocator_host")
ROOT = pathlib.Path(__file__).resolve().parent.parent
FILES = [
    ROOT / "stage_new/chip_prod/etc/init/hdf_devhost.cfg",
    ROOT / "stage_new/system/hm_roots/chip_prod/etc/init/hdf_devhost.cfg",
]
RESET_JOBS = [
    ROOT / "stage_new/system/etc/init/graphic.cfg",
]


def strip_hosts(path: pathlib.Path) -> int:
    if not path.exists():
        print(f"strip_hdf_hosts: missing {path}")
        return 0
    data = json.loads(path.read_text())
    services = data.get("services", [])
    kept = [s for s in services if s.get("name") not in HOSTS]
    removed = [s.get("name", "?") for s in services if s.get("name") in HOSTS]
    if removed:
        data["services"] = kept
        path.write_text(json.dumps(data, indent=4, ensure_ascii=False) + "\n")
    print(f"strip_hdf_hosts: {path.relative_to(ROOT)} removed {removed}")
    return len(removed)


def strip_reset_cmds(path: pathlib.Path) -> int:
    if not path.exists():
        print(f"strip_hdf_hosts: missing {path}")
        return 0
    data = json.loads(path.read_text())
    removed = 0
    for job in data.get("jobs", []):
        cmds = job.get("cmds", [])
        keep = []
        for cmd in cmds:
            if cmd in (f"reset {h}" for h in HOSTS):
                removed += 1
                continue
            keep.append(cmd)
        if len(keep) != len(cmds):
            job["cmds"] = keep
    if removed:
        path.write_text(json.dumps(data, indent=4, ensure_ascii=False) + "\n")
    print(f"strip_hdf_hosts: {path.relative_to(ROOT)} removed {removed} reset cmd(s)")
    return removed


def main() -> int:
    n = 0
    for f in FILES:
        n += strip_hosts(f)
    for f in RESET_JOBS:
        n += strip_reset_cmds(f)
    if n == 0:
        print("strip_hdf_hosts: already clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
