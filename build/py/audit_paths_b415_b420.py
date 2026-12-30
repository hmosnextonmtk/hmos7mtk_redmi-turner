#!/usr/bin/env python3
"""b421 audit: verify the guest paths referenced by the b415-b420 reports and
by the staged paramd/init/sa_wrap/input-compat binaries against stage_new.

Only /system, /vendor and /odm are image paths.  /data, /metadata, /dev, /proc
and /sys are runtime paths (created by PID1/paramd), so they are not checked.
"""
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
STAGE = ROOT / "stage_new"
REPORTS = [
    "B415_LOCKSCREEN_HUKS_TOUCH.md",
    "B416_TOUCH_LIBEVDEV_LOCKSCREEN.md",
    "B417_GPU_P0.md",
    "B418_DESKTOP_AND_ALL.md",
    "B419_GPU_PANFROST.md",
    "B420_GPU_FALLBACK.md",
]
BINARIES = [
    "system/bin/paramd",
    "system/bin/init",
    "system/bin/sa_main",
    "system/lib64/libkpad_input_compat.so",
    "system/lib64/libiohook.so",
]
REPORT_PATH = re.compile(r"(?<![\w./-])/(?:system|vendor|odm)[A-Za-z0-9_./*?+~{}$%:-]*")
BIN_PATH = re.compile(r"/(?:system|vendor|odm)/[A-Za-z0-9_][A-Za-z0-9_./-]*")
# Files referenced as opt-out markers: absence is the normal/enabled state.
OPTIONAL_MARKERS = {
    "/system/bin/drm-no-console",
    "/system/bin/drm-no-hijack",
}
# Explicitly documented as intentionally absent.
KNOWN_ABSENT = {
    "/vendor/etc/mali_platform.config": "b417: Panfrost/Mesa do not read mali_platform.config",
    "/system/etc/harmony-dsu/usb-adb.sh": (
        "pre-existing: start_usb_adb() in dsu_init_kpad.c execs this path, "
        "but the image never installs it; the child exits 127"
    ),
}


def clean(raw: str) -> str:
    return raw.rstrip("`.,;:)]}\"'")


def skipped(p: str) -> bool:
    return (
        "%" in p
        or "{" in p
        or "}" in p
        or ":" in p
        or "," in p
        or p.endswith("/")
        or p.endswith(".")
    )


def check(path: str):
    return (STAGE / path.lstrip("/")).exists()


def main() -> int:
    problems = []
    print("== paths extracted from B415-B420 reports ==")
    seen = set()
    for name in REPORTS:
        text = (ROOT / name).read_text(encoding="utf-8", errors="replace")
        for raw in REPORT_PATH.findall(text):
            p = clean(raw)
            if p in seen or skipped(p):
                continue
            seen.add(p)
            if p in KNOWN_ABSENT:
                print("known-absent", p)
                continue
            if not check(p):
                problems.append((name, p))
                print("MISSING", p, "in", name)
    print("report paths checked:", len(seen), "problems:", len(problems))

    print("== paths embedded in staged binaries ==")
    missing_bin = []
    for rel in BINARIES:
        pbin = STAGE / rel
        if not pbin.is_file():
            problems.append(("<binary>", f"/{rel}"))
            print("MISSING BINARY", rel)
            continue
        out = subprocess.check_output(["strings", "-a", str(pbin)], text=True, errors="replace")
        for line in out.splitlines():
            for raw in line.split():
                if not raw.startswith(("/system/", "/vendor/", "/odm/")):
                    continue
                p = clean(raw)
                if skipped(p) or p in {"/system/bin", "/vendor/bin", "/odm/bin"}:
                    continue
                if p in OPTIONAL_MARKERS:
                    continue
                if p in KNOWN_ABSENT:
                    print("known-absent", p, "(" + rel + ")")
                    continue
                if not check(p):
                    missing_bin.append((rel, p))
                    print("MISSING", p, "in", rel)
    print("binary paths missing:", len(missing_bin))

    print("== b420-specific files ==")
    for p in [
        "/system/bin/egl_probe",
        "/system/etc/kpad-gpu/egl_probe",
        "/system/bin/kbase_probe",
        "/system/lib64/kpad-mesa-26.1/libEGL_impl.so",
        "/system/lib64/kpad-mesa-26.3/libEGL_impl.so",
        "/system/lib64/kpad-mesa-26.3/libgallium-26.3.0-devel.so",
        "/system/lib64/libkpad_input_compat.so",
        "/system/lib64/libiohook.so",
        "/system/lib64/kpad-mesa-26.3",
        "/system/etc/kpad-gpu",
        "/system/etc/kpad-periph",
        "/system/etc/kpad-touch",
    ]:
        print(("OK     " if check(p) else "MISSING"), p)

    if problems or missing_bin:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
