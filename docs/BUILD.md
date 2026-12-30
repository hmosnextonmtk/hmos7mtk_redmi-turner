# 构建与刷入

> 本仓库是 **kpad-port 的显示/初始化链源码子集**，不是一键可构建的完整镜像工程。
> 构建脚本保留原样，路径硬编码为原开发工作区；你需要按自己的目录调整，并自备
> donor、小米 OTA 与未导出的组件（见 README "不包含的内容"）。

## 0. 前提

- 目标机：已解锁、可运行 Android DSU 的 Redmi K Pad（MT6991，Android 16 /
  Linux 6.6.118，HyperOS）。
- **HarmonyOS 7 donor**（开发中用华为 XYAO-W00 平板固件，自行解包到
  `donor/system_tree` 等）。
- **小米 K Pad OTA/固件**（内核模块、触摸固件、`mali_csffw.bin` 等，解包到
  `kpad_rom/`）。
- 主机：Ubuntu 类 Linux；Python 3；`musl-gcc`（musl-cross）；aarch64 GNU 工具链
  （`aarch64-linux-gnu-gcc`、`nm`、`readelf`）；`mkfs.erofs` / `make_ext4fs`；
  构建 Mesa 时另需 clang-18、ld.lld、llvm-ar、llvm-strip、ninja、meson>=1.4。
- 自备 AVB 签名密钥（`keys/key.pem`、`keys/avbpubkey.bin`；**不随仓库提供**）。

## 1. 目录映射（kpad-oss → kpad-port 工作区）

构建脚本按 `kpad-port` 的布局写路径。把本仓库文件放到对应位置即可（或反过来改脚本）。

| kpad-oss | kpad-port |
|---|---|
| `display/composer/{composer_vdi.c,composer_vdi.cpp,hdi_shim.c,build_vdi.sh}` | `tools/composer/` |
| `display/composer/inc/**` | `tools/composer/inc/` |
| `display/drm/*.c`（drm_console/drm_probe/drm_scanout/drm_scanout_atomic/splash） | `tools/` |
| `display/gpuprobe/*` | `tools/gpuprobe/`（`gpu_probe.c` 单独在 `tools/`） |
| `display/renderwrap/render_wrap.c` | `tools/renderwrap/render_wrap.c` |
| `display/mesa/install_mesa26.sh` | `tools/install_mesa26.sh` |
| `display/mesa/install_mesa_panfrost.sh` | `tools/install_mesa_panfrost.sh` |
| `display/mesa/patch_mesa_lost.py` | `tools/patch_mesa_lost.py` |
| `display/mesa/build_mesa_panfrost.sh`、`cross.ini` | `out/mesa_panfrost/` |
| `init/paramd/paramd.c` | `tools/paramd/paramd.c` |
| `init/init.cfg` | `stage_new/system/etc/init.cfg` |
| `init/scripts/kpad_*.sh` | `stage_new/system/bin/`（这些文件也由 `build_image_only.sh` 生成） |
| `init/tokeninit/{initwrap.c,tokendev.c}` | `tools/tokeninit/` |
| `init/initwrap/initwrap.c` | `tools/initwrap/initwrap.c` |
| `input/*.c` | `tools/input_compat/`、`tools/iohook/`、`tools/segv/`、`tools/gpumapfix/` |
| `input/screenlock/patch_b416_screenlock.py` | `tools/` |
| `compat/op13compat/**` | `tools/op13compat/` |
| `compat/sawrap/sa_wrap.c` | `tools/sawrap/sa_wrap.c` |
| `patches/patch_*.py` | `tools/` |
| `patches/mesa-26.3-ohos-panfrost.patch` | `out/mesa_panfrost/patches/`（或 `templates/patches/`） |
| `build/build_image_only.sh`、`build/build_sign_publish.sh` | `tools/` |
| `build/installer/kpad_install_desktop.sh` | `stage_new/system/bin/`（生成物快照） |
| `build/py/*.py` | `tools/` |

> **DSU 部分不在本包**：`tools/dsu_init_kpad.c`（PID1 init / DSU 引导）、
> `build/scripts/clean_dsu.sh`、`tools/op13compat/{dsu_service_scope.h,dsu_app_registry.h,
> samgr_dsu_token_bridge.cpp}` 及其 `include/` 已按许可要求移除，需要自备。
> 因此 `compat/op13compat/` 与 `paramd.c` 在当前包内不是完整可编译的（见
> `docs/PROVENANCE.md` §3）。

## 2. 单独编译各组件

在 `kpad-port` 根目录：

```bash
# 注意：DSU PID1（dsu_init_kpad.c）不在本包，需自备后用
#   aarch64-linux-gnu-gcc -O2 -static -o tools/dsu_init_kpad tools/dsu_init_kpad.c
# 构建；paramd 依赖已移除的 compat/op13compat/dsu_service_scope.h，需先补齐 DSU 头。

# paramd（musl 静态；需要 DRM UAPI 头）
( cd tools/paramd && musl-gcc -O2 -static -I ../composer/inc -o paramd paramd.c )

# composer VDI（生成 libdisplay_composer_vdi_impl_new.z.so）
bash tools/composer/build_vdi.sh

# DRM 工具
aarch64-linux-gnu-gcc -O2 -static -o tools/drm_probe    tools/drm_probe.c
aarch64-linux-gnu-gcc -O2 -static -o tools/drm_console  tools/drm_console.c
aarch64-linux-gnu-gcc -O2 -static -o tools/drm_scanout  tools/drm_scanout.c
aarch64-linux-gnu-gcc -O2 -static -o tools/drm_scanout_atomic tools/drm_scanout_atomic.c
aarch64-linux-gnu-gcc -O2 -static -o tools/splash       tools/splash.c

# GPU 探针
musl-gcc -O2 -Wall -Wextra -o tools/gpuprobe/egl_probe tools/gpuprobe/egl_probe.c -ldl
musl-gcc -O2 -static -o tools/gpuprobe/kbase_probe tools/gpuprobe/kbase_probe.c

# 输入兼容 / ioctl 修复 / 崩溃捕获 / GPU mmap
musl-gcc -O2 -fPIC -shared -I tools/composer/inc -o tools/input_compat/libkpad_input_compat.so \
    tools/input_compat/input_compat.c -ldl
musl-gcc -O2 -fPIC -shared -o tools/iohook/libiohook.so tools/iohook/iohook.c
musl-gcc -O2 -fPIC -shared -fno-omit-frame-pointer -o tools/segv/libsegvguard.so \
    tools/segv/segv_guard.c -ldl
musl-gcc -O2 -fPIC -shared -s -Wall -Wextra -mno-outline-atomics \
    -o tools/gpumapfix/libgpumapfix.so tools/gpumapfix/gpumapfix.c

# wrapper
musl-gcc -O2 -static -o tools/renderwrap/render_wrap tools/renderwrap/render_wrap.c
musl-gcc -O2 -static -o tools/sawrap/sa_wrap tools/sawrap/sa_wrap.c
musl-gcc -O2 -static -o tools/tokeninit/initwrap tools/tokeninit/initwrap.c
musl-gcc -O2 -fPIC -shared -o tools/tokeninit/libtokendev.so tools/tokeninit/tokendev.c -ldl

# compat 层（详见 compat/README.md）
# 注意：DSU 头/桥（dsu_service_scope.h、dsu_app_registry.h、samgr_dsu_token_bridge.cpp）
# 已按许可要求移除，以下命令在当前包中会因缺头文件/源文件失败；保留仅作参考。
musl-gcc -O2 -fPIC -shared -o tools/op13compat/libop13compat.so \
    tools/op13compat/op13compat.c -ldl
musl-gcc -O2 -static -o tools/op13compat/op13compat_registry \
    tools/op13compat/op13compat_registry.c
```

> 各库的实际安装位置与构建断言以 `build/build_image_only.sh` 为准。

## 3. Mesa

- **26.1 softpipe**：执行 `bash tools/install_mesa26.sh`，需要
  `tools/mesa26/` 下的 26.1 prebuilt（本仓库不提供；来源见
  `third_party/mesa/SOURCE.md`）。
- **26.3 Panfrost**：按 `docs/GPU.md` 用
  `patches/mesa-26.3-ohos-panfrost.patch` 构建，把产物放到
  `out/mesa_panfrost/artifacts/`，然后：
  ```bash
  python3 tools/patch_mesa_lost.py
  bash tools/install_mesa_panfrost.sh
  ```

## 4. 打包与发布

```bash
# 生成 stage_new 与 out/system-apps.img（需要完整的 donor/OTA stage 树）
bash tools/build_image_only.sh

# AVB 签名并发布 system.img 到 DSU 目录（路径在脚本里，按需修改）
bash tools/build_sign_publish.sh
```

`build_image_only.sh` 仍会尝试编译 `tools/dsu_init_kpad.c` 与 `samgr_dsu_token_bridge.cpp`，
二者不在本包（DSU 部分），运行前需要自备或跳过对应段。它同时依赖大量未导出的源码/脚本（账号 bootstrap、codesign、atoken、
appspawn wrapper、HUKS soft 等）以及 `stage_new` 中由 donor/OTA 解包来的文件。
只做显示链开发时，可以先跑脚本里对应组件段（`composer`、`paramd`、`install_mesa*`、
`segv`、`gpumapfix`、`input_compat`）；`dsu_init_kpad` 段需要自备源文件。

## 5. 刷入 / 启动

1. 把 `system.img` 放到 Android DSU 使用的镜像位置（开发中：
   `/storage/emulated/0/Download/KPADhmos7/dsu-l0/harmony/system.img`）。
2. DSU 的 vendor / chip_prod / sys_prod / system_dlkm / vendor_dlkm 映射由你自己
   组装的 donor + 小米 OTA 提供；本仓库不包含。
3. 通过 Android 的 DSU 机制重启进入。
4. 采集日志：
   ```bash
   /data/harmony-logs/paramd.log          # paramd
   /data/harmony-logs/gpu-probe.log       # egl_probe
   /data/harmony-logs/render-direct.log   # renderer
   /metadata/gsi/dsu/logs/                # 镜像到 metadata 的日志
   ```
5. 切换显示模式（b422）：把 `native` / `1.5k` / `1080p` 写入
   `/data/service/el1/public/kpad/display_mode` 后重启；b422 起默认 `native`（3K）。

**不要**使用 fastboot 写 `super`、`boot`、`init_boot`、`vbmeta` 等实体分区。

## 6. 校验源码包

```bash
bash tools/check_oss_tree.sh        # 扫描二进制/扩展名/厂商产物标识；生成 SHA256SUMS
```

脚本语义与白名单见脚本头部注释与 `docs/VENDOR_REFS.md`。
