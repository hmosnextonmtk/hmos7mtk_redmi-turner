#!/usr/bin/env bash
# Rebuild the K Pad composer VDI and install it into both staged vendor trees.
# Link with musl and -nostartfiles: the working VDI has NEEDED libc.so, no glibc
# symbol versions, and flat VDI exports (no _init/_fini). A glibc-linked .so
# (libc.so.6 + ld-linux) will not load in composer_host.
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=tools/composer/libdisplay_composer_vdi_impl_new.z.so
musl-gcc -O2 -fPIC -shared -nostartfiles -Wall -Wextra \
    -o "$OUT" tools/composer/composer_vdi.c -I tools/composer/inc
readelf -d "$OUT" | grep -q 'Shared library: \[libc.so\]'
# 40 v1.0 exports + the v1.4/v1.5 names the 1.5 HDI service dlopens
# (GetDisplayClientTargetProperty, SetClientBufferCacheCount,
#  GetPanelPowerStatus, GetDisplayConnectionType, SetDisplayColorGamut,
#  GetDisplayVCPFeature, SetDisplayVCPFeature, GetLayerColor).
test "$(nm -D --defined-only "$OUT" | grep -c ' T ')" -eq 48
for sym in GetDisplayClientTargetProperty SetClientBufferCacheCount \
           GetPanelPowerStatus GetDisplayConnectionType SetDisplayColorGamut \
           GetDisplayVCPFeature SetDisplayVCPFeature GetLayerColor; do
    nm -D --defined-only "$OUT" | grep -q " T $sym\$" || {
        echo "VDI v1.4/v1.5 export missing: $sym"; exit 1; }
done
# b384: the 1.5 composer service never dlsyms InitDisplay, so the vblank
# thread must start from RegDisplayVBlankCallback/SetDisplayVsyncEnabled.
strings -a "$OUT" | grep -q "vblank thread started (vsync/reg path)" || {
    echo "VDI vblank lazy start is missing (b384)"; exit 1; }
# b392: every frame after the first geometry must go through PAGE_FLIP; the
# event wait and its SETCRTC fallback must both be compiled in.
strings -a "$OUT" | grep -qF "b403-blackguard" || {
    echo "VDI build id is missing (b403)"; exit 1; }
# b403: black-frame protection (keep last good frame)
strings -a "$OUT" | grep -qF "PRESENT skip-black (hold last good fb=" || {
    echo "VDI black-frame guard is missing (b403)"; exit 1; }
strings -a "$OUT" | grep -qF "allow_black_frame" || {
    echo "VDI black-frame guard has no opt-out (b403)"; exit 1; }
strings -a "$OUT" | grep -qF "black_frame_permille" || {
    echo "VDI black-frame guard has no threshold knob (b403)"; exit 1; }
strings -a "$OUT" | grep -qF "PAGE_FLIP ok fb=" || {
    echo "VDI page-flip path is missing (b394)"; exit 1; }
strings -a "$OUT" | grep -qF "PAGE_FLIP event timeout" || {
    echo "VDI page-flip timeout fallback is missing (b394)"; exit 1; }
strings -a "$OUT" | grep -qF "path=%s src=%s acq=%d wait_us=%d" || {
    echo "VDI PRESENT source/fence log is missing (b394)"; exit 1; }
strings -a "$OUT" | grep -qF "rendermode: %s render=%dx%d panel=%dx%d scaler=%s source=%s" || {
    echo "VDI has no b394 render-mode report"; exit 1; }
strings -a "$OUT" | grep -qF "PRESENT scale: src=%dx%d pitch=%d -> scan=%dx%d pitch=%d %s mode=%s took_us=%lld" || {
    echo "VDI has no b394 upscale log"; exit 1; }
strings -a "$OUT" | grep -qF "PRESENT scale: unavailable" || {
    echo "VDI has no b394 scale fallback"; exit 1; }
strings -a "$OUT" | grep -qF "GetDisplayCapability render=%dx%d panel=%dx%d mode=%s" || {
    echo "VDI does not report the virtualised render size"; exit 1; }
# b425: present/skip stats file, native-mode black-guard policy and the
# display-probe-before-answering fix (RS used to get 1080x1728 for a 3K panel)
for needle in "b425 ev=present n=%d ok=1 fb=%u" "b425 ev=skip n=%d snb=%d/%d" \
              "composer-stats.log" "display probe (query, b425)" \
              "PRESENT black-guard native: snb=%d/%d is not zero" \
              "PRESENT geometry: client %dx%d != panel %dx%d"; do
    strings -a "$OUT" | grep -qF -- "$needle" || {
        echo "VDI b425 diagnostics are missing: $needle"; exit 1; }
done
install -m 0644 "$OUT" stage_new/vendor/lib64/libdisplay_composer_vdi_impl.z.so
install -m 0644 "$OUT" stage_new/system/hm_roots/vendor/lib64/libdisplay_composer_vdi_impl.z.so
sha256sum "$OUT" \
    stage_new/vendor/lib64/libdisplay_composer_vdi_impl.z.so \
    stage_new/system/hm_roots/vendor/lib64/libdisplay_composer_vdi_impl.z.so
