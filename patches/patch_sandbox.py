#!/usr/bin/env python3
"""Keep the sandbox bind lists in sync with the staged system image.

The renderer runs in the system sandbox (tmpfs root + a few binds).  A path
that exists in the image but is not bound is simply invisible inside the
sandbox (that is how /system/variant disappeared).  This script:
  * audits every top-level entry under stage_new/system against the four
    sandbox JSON files and prints the matrix,
  * adds the read-only /system directories that the service sandboxes need
    (idempotent: existing src-path entries are never duplicated),
  * repairs the permissions of /system/variant/default (it was copied with a
    0700 umask, which is what made the renderer get EACCES / errno 13).
It is called by build_image_only.sh.
"""
import json
import os
import stat
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SYSTEM = os.path.join(ROOT, "stage_new", "system")
SANDBOX_DIR = os.path.join(SYSTEM, "etc", "sandbox")

# The four sandboxes that matter for the render/service chain.
FILES = [
    "system-sandbox.json",
    "chipset-sandbox.json",
    "appdata-sandbox.json",
    "appdata-sandbox-isolated.json",
]

# /system/variant must be visible everywhere; the renderer reads the product
# graphic config from it.  Entries are added only when the src-path is absent.
VARIANT = "/system/variant"

# Directories the service sandboxes were missing.  /system/framework carries
# the system framework resources, /system/resource the theme/media resources;
# both are already bound in appdata-sandbox.json.
REQUIRED = {
    "system-sandbox.json": ["/system/framework"],
    "chipset-sandbox.json": ["/system/framework", "/system/resource"],
    "appdata-sandbox.json": [],
    "appdata-sandbox-isolated.json": ["/system/framework", "/system/resource"],
}

# Deliberately not bound into the service sandboxes: internal staging copies
# (the real /vendor, /sys_prod and /chip_prod are bound instead) and the empty
# build marker file.  Listed only so the audit output explains them.
INTENTIONAL = {"/system/hm_roots", "/system/build.para"}


def load(name):
    with open(os.path.join(SANDBOX_DIR, name)) as f:
        return json.load(f)


def dump(name, data):
    path = os.path.join(SANDBOX_DIR, name)
    with open(path, "w") as f:
        json.dump(data, f, indent=1)
        f.write("\n")


def mount_list(data, name):
    """Return the mount-paths list used by this sandbox file."""
    if name.startswith("appdata"):
        return data["common"][0]["app-base"][0]["mount-paths"]
    return data["mount-bind-paths"]


def src_paths(data):
    out = set()

    def walk(o):
        if isinstance(o, dict):
            if "src-path" in o:
                out.add(o["src-path"])
            if "source" in o:
                out.add(o["source"])
            for v in o.values():
                walk(v)
        elif isinstance(o, list):
            for v in o:
                walk(v)

    walk(data)
    return out


def insert_entry(lst, entry, after_src="/system/bin"):
    """Insert after the entry for after_src, else append (stable order)."""
    for i, e in enumerate(lst):
        if isinstance(e, dict) and e.get("src-path") == after_src:
            lst.insert(i + 1, entry)
            return
    lst.append(entry)


def add_dir(data, name, src):
    lst = mount_list(data, name)
    if any(e.get("src-path") == src for e in lst if isinstance(e, dict)):
        return False
    if name.startswith("appdata"):
        entry = {
            "src-path": src,
            "sandbox-path": src,
            "sandbox-flags": ["bind", "rec"],
            "check-action-status": "false",
        }
    else:
        entry = {
            "src-path": src,
            "sandbox-path": src,
            "sandbox-flags": ["bind", "rec", "private"],
        }
    insert_entry(lst, entry)
    return True


def fix_variant_perms():
    """Dirs 0755 and files 0644 below /system/variant/default (was 0700/0600).
    The renderer runs as a non-root uid, hence the EACCES on default even once
    /system/variant itself is bound."""
    fixed = 0
    base = os.path.join(SYSTEM, "variant")
    for dirpath, dirnames, filenames in os.walk(base):
        for d in dirnames:
            p = os.path.join(dirpath, d)
            if os.path.islink(p):
                continue
            mode = stat.S_IMODE(os.stat(p).st_mode)
            if mode != 0o755:
                os.chmod(p, 0o755)
                fixed += 1
        for f in filenames:
            p = os.path.join(dirpath, f)
            if os.path.islink(p):
                continue
            mode = stat.S_IMODE(os.stat(p).st_mode)
            if mode != 0o644:
                os.chmod(p, 0o644)
                fixed += 1
    return fixed


def main():
    top = sorted(os.listdir(SYSTEM))
    top_dirs = [n for n in top if os.path.isdir(os.path.join(SYSTEM, n))]
    print("== system top-level entries ==")
    print("  " + " ".join(top))

    datas = {name: load(name) for name in FILES}

    print("== sandbox bind audit ==")
    for name in FILES:
        bound = src_paths(datas[name])
        sys_bound = sorted(p[len("/system/"):] for p in bound
                           if p.startswith("/system/") and p.count("/") == 2)
        missing = [d for d in top_dirs
                   if ("/system/" + d) not in bound
                   and ("/system/" + d) not in INTENTIONAL]
        print("  %-34s bound=%s" % (name, ",".join(sys_bound)))
        print("  %-34s missing=%s" % ("", ",".join(missing) or "-"))

    # /system/variant is required in every sandbox.
    changed = []
    for name in FILES:
        data = datas[name]
        if add_dir(data, name, VARIANT):
            changed.append((name, VARIANT))

    # Complete the read-only /system directories for the service sandboxes.
    for name, dirs in REQUIRED.items():
        data = datas[name]
        for src in dirs:
            if not os.path.isdir(os.path.join(SYSTEM, src[len("/system/"):])):
                print("  SKIP %s: %s is not in the stage" % (name, src))
                continue
            if add_dir(data, name, src):
                changed.append((name, src))

    # Validate every JSON before writing anything back.
    for name, data in datas.items():
        json.dumps(data)

    if changed:
        for name, src in changed:
            print("  ADD %s <- %s" % (name, src))
        for name in FILES:
            dump(name, datas[name])
    else:
        print("  no sandbox bind changes")

    fixed = fix_variant_perms()
    print("  variant permissions repaired: %d" % fixed)
    print("  /system/variant/default=%s" % oct(stat.S_IMODE(
        os.stat(os.path.join(SYSTEM, "variant", "default")).st_mode)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
