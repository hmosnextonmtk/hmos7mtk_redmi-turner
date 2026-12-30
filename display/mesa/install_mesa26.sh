#!/usr/bin/env bash
# Replace the donor Mesa 25.0.1 EGL stack with the OHOS Mesa 26.1 build that
# carries a real softpipe rasterizer.  The guest has no Vulkan ICD, and the
# donor gallium has neither llvmpipe nor softpipe, so its OHOS EGL platform
# (which hard-codes zink) can never create a screen.  See tools/mesa26/SOURCE.md.
set -euo pipefail
cd "$(dirname "$0")/.."
D=tools/mesa26
S=stage_new/system/lib64

[ -f "$D/libgallium-26.1.0-devel.so" ] || { echo "Mesa prebuilts missing in $D"; exit 1; }
install -m 0644 "$D/libgallium-26.1.0-devel.so" "$S/libgallium-26.1.0-devel.so"
install -m 0644 "$D/libEGL_impl.so" "$S/libEGL_impl.so"
# The vendor libEGL_impl.so symlink resolves here in the already written
# vendor image, and libEGL's NEED_OPENGL fallback loads this name too.
install -m 0644 "$D/libEGL_impl.so" "$S/libEGL_mesa.so"
install -m 0644 "$D/libGLESv1_impl.so" "$S/libGLESv1_impl.so"
install -m 0644 "$D/libGLESv2_impl.so" "$S/libGLESv2_impl.so"
install -m 0644 "$D/libGLESv3_impl.so" "$S/libGLESv3_impl.so"
# The old gallium is only used by the old libEGL_mesa; do not ship dead 15 MB.
rm -f "$S/libgallium-25.0.1.so"

grep -aq 'softpipe' "$S/libgallium-26.1.0-devel.so" || { echo "Mesa26 gallium has no softpipe"; exit 1; }
grep -aq 'OHOS_MESA_SOFTWARE' "$S/libEGL_impl.so" || { echo "Mesa26 EGL has no OHOS_MESA_SOFTWARE switch"; exit 1; }
echo "mesa26 installed: $(stat -c%s "$S/libgallium-26.1.0-devel.so") bytes gallium, softpipe present"
