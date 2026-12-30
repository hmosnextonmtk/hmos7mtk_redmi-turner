#!/usr/bin/env bash
# b420: DUAL Mesa layout.
#
#   /system/lib64                       -> old Mesa 26.1 softpipe (default, known good)
#   /system/lib64/kpad-mesa-26.1        -> same old 26.1 backup
#   /system/lib64/kpad-mesa-26.3        -> Mesa 26.3 Panfrost+softpipe (only loaded when
#                                          paramd's EGL probe passes; Panfrost only)
#
# Run after tools/install_mesa26.sh + tools/patch_mesa_lost.py.  The old 26.1
# top-level libs are restored here even if a previous b419 image left 26.3 in
# /system/lib64.  This is the b420 CPU-safe default; 26.3 softpipe is NOT used
# for the renderer (it crashes in the OHOS window path).
set -euo pipefail
cd "$(dirname "$0")/.."
A=out/mesa_panfrost/artifacts
S=stage_new/system/lib64
N=$S/kpad-mesa-26.3
O=$S/kpad-mesa-26.1
mkdir -p "$N" "$O" stage_new/system/etc/kpad-gpu
chmod 0755 "$N" "$O" stage_new/system/etc/kpad-gpu
[ -f "$A/libgallium-26.3.0-devel.so" ] || { echo "b420: missing $A/libgallium-26.3.0-devel.so"; exit 1; }

# 1) keep the old 26.1 (b384-patched) backup and restore it as top-level default.
for f in libEGL_impl.so libEGL_mesa.so libGLESv1_impl.so libGLESv2_impl.so \
         libGLESv3_impl.so libgallium-26.1.0-devel.so; do
    if [ ! -e "$O/$f" ] && [ -e "$S/$f" ]; then
        cp -pf "$S/$f" "$O/$f"
    fi
    if [ -e "$O/$f" ] && ! cmp -s "$S/$f" "$O/$f"; then
        install -m 0644 "$O/$f" "$S/$f"
    fi
done

# 2) install the 26.3 stack into its own directory.
install -m 0644 "$A/libgallium-26.3.0-devel.so" "$N/libgallium-26.3.0-devel.so"
install -m 0644 "$A/libEGL_impl.so" "$N/libEGL_impl.so"
install -m 0644 "$A/libEGL_impl.so" "$N/libEGL_mesa.so"
install -m 0644 "$A/libGLESv1_impl.so" "$N/libGLESv1_impl.so"
install -m 0644 "$A/libGLESv2_impl.so" "$N/libGLESv2_impl.so"
install -m 0644 "$A/libGLESv3_impl.so" "$N/libGLESv3_impl.so"
# 26.3 must never be the default at top level.
rm -f "$S/libgallium-26.3.0-devel.so"

# 3) build/install the EGL offscreen probe.
musl-gcc -O2 -Wall -Wextra -o tools/gpuprobe/egl_probe tools/gpuprobe/egl_probe.c -ldl
install -m 0755 tools/gpuprobe/egl_probe stage_new/system/bin/egl_probe
install -m 0755 tools/gpuprobe/egl_probe stage_new/system/etc/kpad-gpu/egl_probe

# 4) hard checks: default 26.1, backup 26.1, isolated 26.3.
[ "$(sha256sum "$S/libEGL_impl.so" | cut -d' ' -f1)" = "3b5d649433852934c99458e99979184ce6e77662374382bb9051aa597186aa1f" ] || { echo "b420: top-level libEGL_impl is not old 26.1"; exit 1; }
[ "$(sha256sum "$S/libEGL_mesa.so" | cut -d' ' -f1)" = "3b5d649433852934c99458e99979184ce6e77662374382bb9051aa597186aa1f" ] || { echo "b420: top-level libEGL_mesa is not old 26.1"; exit 1; }
[ "$(sha256sum "$S/libgallium-26.1.0-devel.so" | cut -d' ' -f1)" = "f840cd6cbe5ecf391adc01c4df624123fa7e76fa3792d3ec65730e4b7bae153e" ] || { echo "b420: top-level libgallium is not old 26.1"; exit 1; }
[ "$(sha256sum "$N/libEGL_impl.so" | cut -d' ' -f1)" = "be4f4f73ab7465cdfb8611b5fdc67e08c4526f25eac24abddb4c6c00747ea9d2" ] || { echo "b420: 26.3 libEGL hash mismatch"; exit 1; }
[ "$(sha256sum "$N/libgallium-26.3.0-devel.so" | cut -d' ' -f1)" = "20570f85837ddf4c68980bb8c7245cea4b452cd800b131f2404c6bfd66ae0617" ] || { echo "b420: 26.3 libgallium hash mismatch"; exit 1; }
[ ! -e "$S/libgallium-26.3.0-devel.so" ] || { echo "b420: 26.3 gallium is still top-level"; exit 1; }
readelf -d "$N/libEGL_impl.so" > /tmp/b420_egl_needed.txt
grep -qF 'libgallium-26.3.0-devel.so' /tmp/b420_egl_needed.txt || { echo "b420: 26.3 libEGL does not need new gallium"; exit 1; }
[ "$(grep -ac 'softpipe' "$N/libgallium-26.3.0-devel.so" || true)" -gt 0 ] || { echo "b420: 26.3 gallium has no softpipe"; exit 1; }
[ "$(grep -ac 'panfrost' "$N/libgallium-26.3.0-devel.so" || true)" -gt 0 ] || { echo "b420: 26.3 gallium has no panfrost"; exit 1; }
[ "$(grep -ac 'OHOS_MESA_PANFROST' "$N/libEGL_impl.so" || true)" -gt 0 ] || { echo "b420: 26.3 libEGL has no Panfrost switch"; exit 1; }
[ -f "$O/libgallium-26.1.0-devel.so" ] || { echo "b420: old 26.1 backup missing"; exit 1; }
echo "b420 dual mesa installed: default=$(stat -c%s "$S/libgallium-26.1.0-devel.so") (26.1 softpipe), 26.3=$(stat -c%s "$N/libgallium-26.3.0-devel.so") (Panfrost+softpipe)"
