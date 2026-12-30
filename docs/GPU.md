# GPU：Mesa 26.3 Panfrost / mali_kbase + 26.1 softpipe 回退

目标：Mali-G925-Immortalis MC12（12 核，kbase r49p1，UAPI 1.30，CSF）。Android
内核已经加载小米的 `mali_kbase`，节点 `/dev/mali0` 应为 `10:283`；GPU 用户态
不使用小米 DDK，而用 Mesa Panfrost（MIT）。

## 1. 两套 Mesa

| 位置 | 版本 | 驱动 | 用途 |
|---|---|---|---|
| `/system/lib64/` | Mesa 26.1.0-devel（hmos2sweet） | softpipe | 系统默认，保底 |
| `/system/lib64/kpad-mesa-26.1/` | 同上 | softpipe | 备份 |
| `/system/lib64/kpad-mesa-26.3/` | Mesa 26.3.0-devel（fork） | panfrost + softpipe | 仅当 paramd 的 EGL 探针通过 |

- 26.3 目录**不放** `libEGL.so` 包装器，只放 6 个 Mesa 库；
- 26.3 的 **softpipe 窗口路径会 SIGSEGV**（b419 实测），所以 26.3 不作为默认，
  renderer 只在 Panfrost 探针通过后通过 `LD_LIBRARY_PATH` 使用；
- 探针判定要求同时满足：退出码 0、日志含 `(Panfrost)`、含 `RESULT egl=PASS`。

## 2. 源码与补丁

| 项 | 值 |
|---|---|
| Mesa fork | <https://github.com/Alhkxsj/mesa> / <https://github.com/PECABOO/mesa-panvk-xring-o1>，release/tag `kbase-20261208`，26.3.0-devel，MIT |
| OHOS EGL 平台 | hmos2sweet commit `1be080c325fee50622d4fdbd996e1dc96717feba`（Apache-2.0） |
| 本项目补丁 | `patches/mesa-26.3-ohos-panfrost.patch`（15 个文件，1352 行） |
| 补丁内容 | `meson.build`/`meson.options` 的 `ohos` 平台、26.3 DRI2 ABI 适配（`dri_loader_funcs`、新 `__DRIimageLoaderExtension`、去 `Kgsl`）、`EGL_PLATFORM_OHOS_KHR=0x34E0`、`EGL_NATIVE_BUFFER_OHOS=0x34E1`、`platform_ohos.c` 的 Panfrost 分支（默认打开 `/dev/mali0`；`OHOS_MESA_SOFTWARE=1` 或 `OHOS_MESA_PANFROST=0` 回退 kms_swrast） |

应用：

```bash
git clone https://github.com/PECABOO/mesa-panvk-xring-o1
cd mesa-panvk-xring-o1 && git checkout kbase-20261208   # 或使用本地 zip 解压树
patch -p1 --dry-run < /path/to/patches/mesa-26.3-ohos-panfrost.patch
patch -p1          < /path/to/patches/mesa-26.3-ohos-panfrost.patch
```

## 3. 构建（OHOS-musl 交叉）

脚本：`display/mesa/build_mesa_panfrost.sh`；配置：`display/mesa/cross.ini`。
需要：

- clang-18 / lld / llvm-ar / llvm-strip / ninja / meson >= 1.4；
- OHOS-musl sysroot（**不随本仓库提供**）：hmos2sweet 的基础头/crt，加上 guest
  system image 的 musl 库，以及 `libdrm`/`libsync` 头；
- 3 个 host 工具（同源构建，**不进入镜像**）：`mesa_clc`、`vtn_bindgen2`、
  `panfrost_compile` —— 用宿主 LLVM 18 + LLVMSPIRVLib 18.1 + SPIRV-Tools 2025.1
  构建，放在 `out/mesa_panfrost/hosttools/`。

关键 meson 选项：

```
-Dplatforms=ohos -Degl-native-platform=ohos \
-Dgallium-drivers=panfrost,softpipe -Dvulkan-drivers= \
-Dpanfrost-kmds=kbase -Dllvm=disabled \
-Dmesa-clc=system -Dprecomp-compiler=system -Dzlib=enabled
```

目标库**不链接 LLVM**（LLVM 只用于 host 工具生成 libpan CLC 预编译）。

产物（已 strip，**不随仓库提供**）：

```
libgallium-26.3.0-devel.so  libEGL_impl.so  libEGL_mesa.so
libGLESv1_impl.so  libGLESv2_impl.so  libGLESv3_impl.so
```

`display/mesa/install_mesa_panfrost.sh` 会：

1. 备份/恢复 26.1 到顶层；
2. 安装 26.3 到 `/system/lib64/kpad-mesa-26.3/`；
3. 编译 `egl_probe` 到 `/system/bin/egl_probe` 与 `/system/etc/kpad-gpu/`；
4. 断言顶层是 26.1、26.3 目录含 panfrost 与 `OHOS_MESA_PANFROST` 字符串。

## 4. 验证

```bash
# kbase 握手（需 GPU 闭包已加载、/dev/mali0 为 10:283）
/system/etc/kpad-gpu/kbase_probe

# EGL 离屏（26.3 Panfrost 门控用的就是它）
LD_LIBRARY_PATH=/system/lib64/kpad-mesa-26.3:/system/lib64 \
OHOS_MESA_PANFROST=1 \
  /system/bin/egl_probe --lib libEGL_impl.so --display default
```

期望（b419 在宿主同内核上实测）：

```
renderer: gl vendor=Mesa renderer=Mali-G925-Immortalis MC12 (Panfrost) version=OpenGL ES 3.1 Mesa 26.3.0-devel
gpu-probe: RESULT egl=PASS ...
```

回退验证：`OHOS_MESA_SOFTWARE=1`（或 26.1 默认）应走 kms_swrast/softpipe，
`RESULT egl=PASS` 但 renderer 不含 Panfrost。

常见问题：

| 现象 | 原因/处理 |
|---|---|
| `open /dev/mali0 errno=6 (ENXIO)` | 节点 major/minor 错（曾为 11:27）；应 `makedev(10,283)`，与 `/sys/class/misc/mali0/dev` 一致 |
| 模块 `EEXIST` | 小米 Android 内核已加载 kbase；PID1 `periph_insmod` 按 `/sys/module` 跳过 |
| `mmap EPERM` | kbase flags 缺 CPU_RW，或 GPU 闭包/固件未齐 |
| renderer 用 26.3 后崩溃 | 26.3 softpipe 窗口路径已知会崩；确保只走 Panfrost，否则回退 26.1 |

## 5. 已知状态/待办

- 离屏 EGL（Panfrost、GLES3.1）已通过；**窗口路径**（render_service 使用
  Panfrost）与 3K 分辨率需上机验证。
- 26.3 softpipe 窗口 SIGSEGV 未修；当前由"只用于门控后 Panfrost"规避。
- `kbase_probe` 只验证 UAPI 握手与 CPU 映射，不代表渲染。
- Mesa 26.3 构建依赖的 host 工具/sysroot 未随仓库提供，需要自行构建（见上）。
