#!/usr/bin/env bash
# check_oss_tree.sh — audit the kpad-oss tree before publishing.
#
# Usage:
#   bash tools/check_oss_tree.sh [--strict-vendor] [--no-sha]
#
# What it enforces (hard errors):
#   1. No binary files: ELF / ar / zip / gzip / xz / bzip2 / 7z / Mach-O / PE,
#      or any file containing a NUL byte in its first 8 KiB. Documentation
#      images (png/jpg/jpeg/gif/webp/svg) are the only allowed binary-ish files,
#      and none are present in this snapshot.
#   2. No forbidden extensions: .so .ko .img .bin .zip .hap .hsp .apk .dex .jar
#      .o .a .pyc .pem .key .der .p12 .jks .tar .gz .xz .7z .exe .dll .elf.
#   3. No forbidden names: payload.bin, vendor.img, super.img, boot.img,
#      init_boot.img, vbmeta.img, dtbo.img, mali_csffw.bin, *.hap, *.hsp.
#   4. No symlinks, no file larger than 2 MiB.
#   5. No private-key material.
#   6. Vendor / reference names (huawei, xiaomi, oneplus, op13, pjz110, kirin,
#      oneplus13/, op13_ref/) may only appear in files listed in
#      tools/vendor_refs.tsv, each with a documented reason. The list is
#      expected to contain only provenance comments, platform names and
#      runtime diagnostic strings -- never vendor binaries or firmware.
#      --strict-vendor ignores the allowlist and fails on any occurrence.
#
# With --strict-vendor or --no-sha see below. On success it rewrites
# SHA256SUMS (sorted, excluding itself) and prints a summary.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

STRICT=0
WRITE_SHA=1
for arg in "$@"; do
    case "$arg" in
        --strict-vendor) STRICT=1 ;;
        --no-sha)        WRITE_SHA=0 ;;
        -h|--help)       sed -n '2,32p' "$0"; exit 0 ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

PYTHON=${PYTHON:-python3}
"$PYTHON" - "$ROOT" "$STRICT" "$WRITE_SHA" <<'PY'
import os
import re
import sys
import hashlib

root = os.path.abspath(sys.argv[1])
strict = sys.argv[2] == '1'
write_sha = sys.argv[3] == '1'
errors = []
warnings = []

ALLOWED_IMAGE_EXT = {'.png', '.jpg', '.jpeg', '.gif', '.webp', '.svg'}
FORBIDDEN_EXT = {
    '.so', '.ko', '.img', '.bin', '.zip', '.hap', '.hsp', '.apk', '.dex',
    '.jar', '.o', '.a', '.pyc', '.pem', '.key', '.der', '.p12', '.jks',
    '.tar', '.gz', '.xz', '.7z', '.exe', '.dll', '.elf', '.dat', '.raw',
}
FORBIDDEN_NAMES = {
    'payload.bin', 'vendor.img', 'super.img', 'boot.img', 'init_boot.img',
    'vbmeta.img', 'vbmeta_system.img', 'dtbo.img', 'mali_csffw.bin',
    'system.img', 'userdata.img', 'chip_prod.img', 'sys_prod.img',
}
MAGICS = (
    (b'\x7fELF', 'ELF'),
    (b'!<arch>\n', 'ar archive'),
    (b'PK\x03\x04', 'ZIP'),
    (b'PK\x05\x06', 'ZIP (empty)'),
    (b'\x1f\x8b', 'gzip'),
    (b'BZh', 'bzip2'),
    (b'\xfd7zXZ\x00', 'xz'),
    (b'7z\xbc\xaf\x27\x1c', '7z'),
    (b'MZ', 'PE/MZ'),
    (b'\xcf\xfa\xed\xfe', 'Mach-O'),
    (b'\xca\xfe\xba\xbe', 'Mach-O/Java'),
    (b'\x00asm', 'wasm'),
)
BRAND_RE = re.compile(
    r'huawei|xiaomi|oneplus|op13|pjz110|kirin|oneplus13/|op13_ref/', re.I)
PRIVATE_KEY_RE = re.compile(r'-----BEGIN [A-Z ]*PRIVATE KEY-----')
MAX_BYTES = 2 * 1024 * 1024
SKIP_DIRS = {'.git', '__pycache__'}
# Documentation and attribution files are expected to name vendors; they are
# prose, not shipped vendor content. Everything else must be listed in
# tools/vendor_refs.tsv.
DOC_FILES = {'README.md', 'ATTRIBUTION.md', 'NOTICE', 'OSS_FILELIST.md',
             'LICENSE', 'CONTRIBUTING.md'}
DOC_PREFIXES = ('docs/', 'third_party/')

def read_allowlist():
    allow = {}
    p = os.path.join(root, 'tools', 'vendor_refs.tsv')
    if not os.path.exists(p):
        return allow
    with open(p, encoding='utf-8') as f:
        for line in f:
            line = line.rstrip('\n')
            if not line or line.startswith('#'):
                continue
            cols = line.split('\t')
            if len(cols) < 2:
                errors.append('vendor_refs.tsv: malformed line: %r' % line)
                continue
            allow[cols[0]] = cols[1]
    return allow

allow = read_allowlist()
files = []
for dirpath, dirnames, filenames in os.walk(root):
    dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
    for name in filenames:
        full = os.path.join(dirpath, name)
        rel = os.path.relpath(full, root).replace(os.sep, '/')
        files.append((rel, full))
files.sort()

brand_hits = {}
for rel, full in files:
    if os.path.islink(full):
        errors.append('%s: symlink not allowed' % rel)
        continue
    st = os.stat(full)
    if not os.path.isfile(full):
        errors.append('%s: not a regular file' % rel)
        continue
    if st.st_size > MAX_BYTES:
        errors.append('%s: %d bytes > %d limit' % (rel, st.st_size, MAX_BYTES))
    base = os.path.basename(rel).lower()
    ext = os.path.splitext(base)[1]
    if base in FORBIDDEN_NAMES:
        errors.append('%s: forbidden filename' % rel)
    if ext in FORBIDDEN_EXT and ext not in ALLOWED_IMAGE_EXT:
        errors.append('%s: forbidden extension %s' % (rel, ext))
    if ext in ALLOWED_IMAGE_EXT:
        continue  # documentation images: skipped for text checks
    with open(full, 'rb') as f:
        head = f.read(8192)
    if b'\x00' in head:
        errors.append('%s: NUL byte in first 8 KiB (binary?)' % rel)
    for magic, kind in MAGICS:
        if head.startswith(magic):
            errors.append('%s: %s magic detected' % (rel, kind))
            break
    try:
        text = open(full, encoding='utf-8').read()
    except UnicodeDecodeError:
        errors.append('%s: not valid UTF-8 (binary?)' % rel)
        continue
    if PRIVATE_KEY_RE.search(text):
        errors.append('%s: private key material' % rel)
    if rel == 'SHA256SUMS':
        continue
    hits = sorted(set(m.group(0).lower() for m in BRAND_RE.finditer(text)))
    if hits:
        brand_hits[rel] = hits
        is_doc = (os.path.basename(rel) in DOC_FILES or rel.startswith(DOC_PREFIXES)
                  or os.path.basename(rel) == 'README.md')
        if strict:
            errors.append('%s: vendor/reference names %s (--strict-vendor)' % (rel, ','.join(hits)))
        elif rel in allow or is_doc:
            pass
        else:
            errors.append('%s: vendor/reference names %s not in tools/vendor_refs.tsv' % (rel, ','.join(hits)))

if not strict:
    for rel, hits in sorted(brand_hits.items()):
        if rel in allow:
            warnings.append('%s: %s  (%s)' % (rel, ','.join(hits), allow[rel]))
    for rel in sorted(allow):
        if not os.path.exists(os.path.join(root, rel)):
            warnings.append('vendor_refs.tsv: listed file missing: %s' % rel)
        elif rel not in brand_hits:
            warnings.append('vendor_refs.tsv: stale entry (no brand word now): %s' % rel)

print('kpad-oss tree: %d files' % len(files))
if warnings:
    print('\nBrand/reference name occurrences (documented in tools/vendor_refs.tsv):')
    for w in warnings:
        print('  WARN ' + w)
if errors:
    print('\nERRORS (%d):' % len(errors))
    for e in errors:
        print('  ' + e)
    sys.exit(1)

if write_sha:
    out = []
    for rel, full in files:
        if rel == 'SHA256SUMS':
            continue
        h = hashlib.sha256()
        with open(full, 'rb') as f:
            for chunk in iter(lambda: f.read(1 << 20), b''):
                h.update(chunk)
        out.append('%s  %s' % (h.hexdigest(), rel))
    with open(os.path.join(root, 'SHA256SUMS'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(out) + '\n')
    print('\nSHA256SUMS written: %d entries' % len(out))
print('OK: no binaries, no forbidden names, vendor references accounted for.')
PY
