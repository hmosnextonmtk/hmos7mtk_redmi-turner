# Mesa 26.1.0-devel software-GL prebuilts (OHOS EGL/GLES)

Origin: https://github.com/tsryzenstech/hmos2sweet
Path: `patches/11-gpu-mesa/files/lib64/chipsetsdk/`
Commit: `1be080c325fee50622d4fdbd996e1dc96717feba` (main, fetched 2026-12-19)
License: Mesa is MIT (see that repository's LICENSE / NOTICE.md).

Built by that project's `build/build_mesa.sh` with:

    -Dplatforms=ohos -Degl-native-platform=ohos
    -Dgallium-drivers=freedreno,softpipe -Dvulkan-drivers=
    -Dgles1=enabled -Dgles2=enabled -Dopengl=false -Dllvm=disabled

So this is an OHOS-musl Mesa 26.1 EGL/GLES stack with a **real softpipe**
software rasterizer.  The donor `/system/lib64/libgallium-25.0.1.so` in this
port has no llvmpipe/softpipe at all and its OHOS EGL platform hard-codes the
zink driver, while the guest has no Vulkan ICD.

`platform_ohos.c` in this build adds:

* `OHOS_MESA_SOFTWARE=1` (or `/data/local/tmp/mesa_software`) which skips
  `/dev/kgsl-3d0` and opens `/dev/dri/card0` (`ohos_open_kms_swrast`), setting
  the DRI driver name to `kms_swrast` (softpipe).  The guest's `drm_console`
  and composer VDI both create that node 0666.
* the OHOS NativeWindow/NativeBuffer image loader used by render_service.

File hashes (sha256) and upstream git blob sha1:

    libgallium-26.1.0-devel.so
      f840cd6cbe5ecf391adc01c4df624123fa7e76fa3792d3ec65730e4b7bae153e
      git blob 9d70af65dc50288d78ef27a0a62ceb95b5e5c49d  (17475800 bytes)
    libEGL_impl.so               (Mesa libEGL.so.1)
      7e0c5c946f4720e65f31605afa008eb7a6dba92a63327ae7b35d7f743419b714
      git blob 1b65fb657117d60033e42a79e579d08dbaccabad
    libGLESv1_impl.so            (Mesa libGLESv1_CM.so)
      3f1d20dd4806ee13d0738502961c437acd95a1022312c760defc633d3ac86dfa
      git blob 394d0c6742d2df87661a851235275ec58d42b12a
    libGLESv2_impl.so / libGLESv3_impl.so (same file, Mesa libGLESv2.so)
      0619b968480ac0b08491b868295523525e146a3d8d3ee1dfc06c13b1f6ca0056
      git blob 1f1dc97e41d93911542d1e3b65e001b5457623f3

Installed by `tools/install_mesa26.sh` into `/system/lib64` as
`libEGL_impl.so`, `libEGL_mesa.so` (same bytes), `libGLESv{1,2,3}_impl.so`
and `libgallium-26.1.0-devel.so`.  The default OHOS loader namespace searches
`/system/lib64` before `/vendor/lib64/passthrough`, so these names shadow the
vendor `*_impl.so` symlinks and the vendor `libEGL_impl.so` target.  The OHOS
`libGLESv3.so` dispatcher is kept (it obtains the hook table from libEGL,
which now contains Mesa's softpipe GLES entry points).
