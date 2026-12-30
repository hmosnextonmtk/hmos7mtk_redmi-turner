#!/usr/bin/env bash
# Build the two GPU probes.
#
#   ./build_probes.sh            musl target (guest): kbase_probe + egl_probe
#   ./build_probes.sh --android  additionally build the bionic EGL probe with
#                                an Android NDK (needs ANDROID_NDK_HOME); the
#                                bionic probe is only for a DDK/bionic sandbox.
#
# The image build uses tools/gpuprobe/*.c directly; nothing here is needed to
# build the system image.  Run this only when a fresh probe binary is wanted.
set -euo pipefail
cd "$(dirname "$0")"

MUSL_CC="${MUSL_CC:-aarch64-linux-musl-gcc}"

# kbase_probe is self-contained; static is convenient in the guest.
"$MUSL_CC" -O2 -Wall -Wextra -static -o kbase_probe kbase_probe.c

# egl_probe uses dlopen; keep it dynamically linked against the guest's musl.
"$MUSL_CC" -O2 -Wall -Wextra -o egl_probe egl_probe.c -ldl

if [ "${1:-}" = "--android" ]; then
    if [ -z "${ANDROID_NDK_HOME:-}" ]; then
        echo "ANDROID_NDK_HOME is required for --android" >&2
        exit 1
    fi
    CC="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android35-clang"
    "$CC" -O2 -Wall -Wextra -o egl_probe_android egl_probe.c
fi

ls -l kbase_probe egl_probe 2>/dev/null
