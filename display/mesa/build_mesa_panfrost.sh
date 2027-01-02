#!/usr/bin/env bash
# Reproduce the Mesa 26.3.0-devel OHOS-musl Panfrost+softpipe build used by b419.
#
# Requirements on this machine:
#   - clang-18, ld.lld, llvm-ar, llvm-strip, ninja
#   - host Mesa host tools in ./hosttools (mesa_clc, vtn_bindgen2,
#     panfrost_compile).  They were built once from the same patched source
#     with host LLVM 18 + LLVMSPIRVLib 18.1 + SPIRV-Tools 2025.1; see
#     MESA_PANFROST_BUILD.md for the exact commands.
#   - Meson >= 1.4.  The vendored work/meson-1.5.2/meson.py is used when present.
#   - MESA_SRC: the pristine mesa-panvk-xring-o1 tree.
#
# It does NOT touch stage_new; it only writes under out/mesa_panfrost/.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
MESA_SRC=${MESA_SRC:-/root/kpad_work/mesa_fork/mesa-panvk-xring-o1-main}
STAGE=${STAGE_NEW:-$ROOT/stage_new}
WORK=${WORK:-$HERE/work}
SYSROOT=$WORK/sysroot
BUILD=$WORK/build
HOSTTOOLS=$HERE/hosttools
PATCH=$HERE/patches/mesa-26.3-ohos-panfrost.patch
JOBS=${JOBS:-4}

[ -d "$MESA_SRC" ] || { echo "missing MESA_SRC=$MESA_SRC"; exit 1; }
[ -f "$PATCH" ] || { echo "missing patch $PATCH"; exit 1; }
[ -x "$HOSTTOOLS/mesa_clc" ] && [ -x "$HOSTTOOLS/vtn_bindgen2" ] && [ -x "$HOSTTOOLS/panfrost_compile" ] || {
    echo "missing host Mesa tools in $HOSTTOOLS (see MESA_PANFROST_BUILD.md)"; exit 1; }
if [ -f "$WORK/meson-1.5.2/meson.py" ]; then
    MESON=(python3 "$WORK/meson-1.5.2/meson.py")
else
    MESON=(meson)
fi
"${MESON[@]}" --version | awk '{split($0,a,"."); if ((a[1]+0) < 1 || ((a[1]+0)==1 && (a[2]+0)<4)) { print "Meson >=1.4 required"; exit 1 }}'

mkdir -p "$WORK"
# 1) pristine fork + the combined OHOS/Panfrost patch
rm -rf "$WORK/mesa"
cp -a "$MESA_SRC" "$WORK/mesa"
( cd "$WORK/mesa" && patch -p1 < "$PATCH" )

# 2) OHOS-musl sysroot: base headers/crt from hmos2sweet + libc/runtime libs from
#    the guest system image + libdrm/libsync headers captured in ./vendor.
rm -rf "$SYSROOT"
mkdir -p "$SYSROOT"
tar -xJf "$HERE/vendor/sysroot-base.tar.xz" -C "$SYSROOT"
mkdir -p "$SYSROOT/usr/lib" "$SYSROOT/usr/include/libdrm"
cp -f "$HERE/vendor/libsync.h" "$SYSROOT/usr/include/libsync.h"
cp -f "$HERE/vendor/libdrm_headers"/*.h "$SYSROOT/usr/include/libdrm/"
LIBS="ld-musl-aarch64.so.1 libc.so libc++.so libbegetutil.z.so libcrypto_openssl.z.so libdisplay_buffer_hdi_impl.z.so libdisplay_buffer_hdi_impl_v1_4.z.so libdisplay_composer_hdi_impl_1.2.z.so libdmabufheap.z.so libdrm.so libgraphic_utils.z.so libhdf_ipc_adapter.z.so libhdf_utils.z.so libhdi.z.so libhilog.so libhitrace_meter.so libipc_core.z.so libipc_single.z.so libnative_window.so libsamgr_proxy.z.so libsec_shared.z.so libshared_libz.z.so libsurface.z.so libsync_fence.z.so libutils.z.so libmetadata.z.so libbuffer_producer_sequenceable_1.0.z.so libz.so"
for l in $LIBS; do
    if [ -e "$STAGE/system/lib64/$l" ]; then cp -L "$STAGE/system/lib64/$l" "$SYSROOT/usr/lib/$l"; fi
done
for l in libm.so libdl.so libpthread.so librt.so; do ln -sf libc.so "$SYSROOT/usr/lib/$l"; done
cp -f "$HERE/vendor/ohos-clang" "$WORK/ohos-clang"
cp -f "$HERE/vendor/ohos-clang++" "$WORK/ohos-clang++"
chmod +x "$WORK/ohos-clang" "$WORK/ohos-clang++"

# 3) pkg-config shims + cross file
mkdir -p "$WORK/pc"
pc() { printf 'Name: %s\nDescription: %s\nVersion: %s\nLibs: -L%s -l%s\nCflags: %s\n' "$1" "$1" "$2" "$SYSROOT/usr/lib" "$3" "$4" > "$WORK/pc/$1.pc"; }
pc libdrm 2.4.125 drm "-I$SYSROOT/usr/include -I$SYSROOT/usr/include/libdrm"
pc libhilog 1.0 hilog ""
pc libsurface 1.0 surface.z "-I$HERE/vendor/ohos_headers/surface -I$HERE/vendor/ohos_headers/utils -I$HERE/vendor/ohos_headers/common -I$HERE/vendor/ohos_headers/buffer_handle -I$HERE/vendor/ohos_headers/display"
pc zlib 1.3 z "-I$SYSROOT/usr/include"
cat > "$WORK/cross.ini" <<EOC
[binaries]
c = '$WORK/ohos-clang'
cpp = '$WORK/ohos-clang++'
ar = 'llvm-ar'
strip = 'llvm-strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-O2', '-fno-emulated-tls', '-Wno-error', '-Wno-int-conversion', '-Wno-incompatible-function-pointer-types']
cpp_args = ['-O2', '-fno-emulated-tls', '-Wno-error']
c_link_args = ['-Wl,--no-undefined', '-Wl,--undefined-version', '$SYSROOT/usr/lib/libc.so']
cpp_link_args = ['-Wl,--no-undefined', '-Wl,--undefined-version', '$SYSROOT/usr/lib/libc++.so', '$SYSROOT/usr/lib/libc.so']

[properties]
needs_exe_wrapper = true
pkg_config_libdir = '$WORK/pc'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
EOC

# 4) target configure/build.  Mesa 26.3 panfrost needs libpan's CLC precompiled
#    shaders; use the host Mesa tools (mesa-clc=system, precomp-compiler=system)
#    so the target build stays LLVM-free.
rm -rf "$BUILD"
PATH="$HOSTTOOLS:$PATH" SYSROOT="$SYSROOT" "${MESON[@]}" setup "$BUILD" "$WORK/mesa" \
  --cross-file "$WORK/cross.ini" --buildtype=release \
  -Dplatforms=ohos -Degl-native-platform=ohos -Dandroid-stub=false \
  -Dgallium-drivers=panfrost,softpipe -Dvulkan-drivers= -Dpanfrost-kmds=kbase \
  -Dpanfrost-rust=false -Dgles1=enabled -Dgles2=enabled -Dopengl=false \
  -Dgbm=disabled -Dglx=disabled -Degl=enabled -Dllvm=disabled \
  -Dspirv-tools=disabled -Dmesa-clc=system -Dprecomp-compiler=system \
  -Dexpat=disabled -Dlibunwind=disabled -Dvalgrind=disabled -Dzstd=disabled \
  -Dbuild-tests=false -Dzlib=enabled
PATH="$HOSTTOOLS:$PATH" SYSROOT="$SYSROOT" ninja -C "$BUILD" -j"$JOBS"

# 5) collect/strip the guest libraries
mkdir -p "$HERE/artifacts"
cp -f "$BUILD/src/egl/libEGL.so.1.0.0" "$HERE/artifacts/libEGL_impl.so"
cp -f "$HERE/artifacts/libEGL_impl.so" "$HERE/artifacts/libEGL_mesa.so"
cp -f "$BUILD/src/mesa/glapi/es1api/libGLESv1_CM.so.1.1.0" "$HERE/artifacts/libGLESv1_impl.so"
cp -f "$BUILD/src/mesa/glapi/es2api/libGLESv2.so.2.0.0" "$HERE/artifacts/libGLESv2_impl.so"
cp -f "$HERE/artifacts/libGLESv2_impl.so" "$HERE/artifacts/libGLESv3_impl.so"
cp -f "$BUILD/src/gallium/targets/dri/libgallium-26.3.0-devel.so" "$HERE/artifacts/libgallium-26.3.0-devel.so"
for f in "$HERE/artifacts"/*.so; do llvm-strip --strip-unneeded "$f"; done
( cd "$HERE/artifacts" && sha256sum libEGL_impl.so libEGL_mesa.so libGLESv1_impl.so libGLESv2_impl.so libGLESv3_impl.so libgallium-26.3.0-devel.so > SHA256SUMS )
echo "built artifacts in $HERE/artifacts"
