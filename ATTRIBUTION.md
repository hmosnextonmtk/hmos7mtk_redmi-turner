# ATTRIBUTION — 出处、许可证与边界

本文档说明 `kpad-oss` 中包含的第三方代码/文档来源、许可证，以及**不包含**的内容。
与 `NOTICE`、`LICENSE` 一起构成许可证合规材料。

- 本仓库自有代码：Apache-2.0（`LICENSE`），文件内另有 SPDX 标记的以标记为准。
- 本仓库快照：kpad-port **b425**（2026-12-30）。
- b425 的 donor 主题素材（`sys_prod/media/themes/{Boundless.hwt,*jpeg}`）与
  `bootanimation` 不在本仓库；`patch_b425_bootanim_theme.py` 亦未纳入（华为素材，
  由使用者自备）。

---

## 1. 第三方组件

### 1.1 Mesa 3D（MIT）

本仓库**不含** Mesa 源码/二进制，只含：

- `patches/mesa-26.3-ohos-panfrost.patch`：对 Mesa 26.3.0-devel 的 OHOS/Panfrost 移植补丁；
- `display/mesa/*`：构建/安装脚本与来源说明。

Mesa 本体许可证（MIT）：

```
Mesa is licensed under the MIT license.

Copyright (C) 1999-2007  Brian Paul   All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.
```

来源：

| 项 | 值 |
|---|---|
| Mesa fork | <https://github.com/Alhkxsj/mesa>（镜像 <https://github.com/PECABOO/mesa-panvk-xring-o1>），release/tag `kbase-20261208`，Mesa 26.3.0-devel，MIT |
| 旧 Mesa 26.1 | <https://github.com/tsryzenstech/hmos2sweet>，commit `1be080c325fee50622d4fdbd996e1dc96717feba`，仓库整体 Apache-2.0；Mesa 本体 MIT |
| 补丁中源自 hmos2sweet 的 OHOS 平台部分 | Apache-2.0，保留来源与改动说明（本仓库补丁对其做了 26.3 ABI 适配与 Panfrost/kbase 扩展） |

Mesa fork 的 `mali_kbase` 后端新增代码同样是 MIT；`kbase_probe.c` 的 ioctl
结构/编号来自该 fork 的 `include/drm-uapi/mali_kbase_ioctl.h`
（Copyright © 2026 Alhkxsj, MIT），按 MIT 保留声明。

### 1.2 Linux / DRM UAPI 头文件

`display/composer/inc/` 下的 17 个头文件用于构建 composer VDI：

```
drm/drm.h drm/drm_mode.h drm/drm_fourcc.h
linux/types.h linux/posix_types.h linux/stddef.h linux/input.h linux/input-event-codes.h
asm/types.h asm/ioctl.h asm/bitsperlong.h asm/posix_types.h
asm-generic/bitsperlong.h asm-generic/int-ll64.h asm-generic/ioctl.h
asm-generic/posix_types.h asm-generic/types.h
```

它们来自 Linux 内核/DRM 上游，各文件保留原有版权与 SPDX 许可证（DRM 核心头
多为 MIT；部分驱动头为 `GPL-2.0 WITH Linux-syscall-note`）。它们只是用户态
ioctl/结构体常量定义，不链接或分发内核代码。

### 1.3 OpenHarmony（Apache-2.0）

- `init/init.cfg` 以用户自备 HarmonyOS 7 donor 固件中的 `/system/etc/init.cfg`
  （OpenHarmony init 配置格式）为底，追加本项目改动；改动见
  `init/init.cfg.changes.md`。OpenHarmony：<https://gitee.com/openharmony>，
  Apache-2.0。
- 本仓库**没有复制**下列项目的源码，只参照其公开语义/接口：
  `systemabilitymgr_samgr`、`distributeddatamgr_datamgr_service`、`security_huks`、
  `window_window_manager`、`communication_ipc`、OpenHarmony 文档，均为
  Apache-2.0（文档仓库为 CC-BY-4.0）。

Apache-2.0 全文：<https://www.apache.org/licenses/LICENSE-2.0>。

### 1.4 其它

- `compat/op13compat/include/{string,vector}`：本项目为编译 C++ token bridge
  写的最小 `std::string`/`std::vector` 声明（Apache-2.0，自有代码）。
- `build/py/avb_sign.py` 等脚本：本项目自有代码（Apache-2.0），不包含
  Google `avbtool` 源码；如需完整 AVB 签名工具请从 AOSP 获取。

---

## 2. 参照使用、未复制源代码的项目

| 项目 | 许可证 | 参照内容 |
|---|---|---|
| OpenHarmony `systemabilitymgr_samgr` | Apache-2.0 | `SaProfile.stopOnDemand`、`RefCountCollect`、`SaProfileParser` 语义 |
| OpenHarmony `distributeddatamgr_datamgr_service` | Apache-2.0 | DataShare/KvStore 发布与 root key 行为 |
| OpenHarmony `security_huks` | Apache-2.0 | SA 3510/HUKS 返回码语义（本仓库不含 HUKS 实现） |
| OpenHarmony `window_window_manager` | Apache-2.0 | WMS orientation/SceneSession 语义 |
| OpenHarmony `communication_ipc` | Apache-2.0 | `IPCSkeleton` 调用者 token 语义 |
| OpenHarmony 文档 | CC-BY-4.0 | 屏幕锁 API 错误码语义 |

---

## 3. OnePlus 13 / PJZ110 参考项目

**许可状态**：项目所有者确认，参考一加13/PJZ110 项目的**非 DSU 部分已取得
再分发许可**。本仓库保留并署名这些自有的移植实现，例如
`display/composer/composer_vdi.c`、`init/paramd/paramd.c`、
`build/build_image_only.sh`、`compat/op13compat/` 的其余源文件等；文件头/注释中
的参考来源说明予以保留。

**DSU 部分不包含在本包**。按最严格口径，DSU 引导/加载与 DSU token 桥相关文件
已移除，不随本仓库分发：

- `init/dsu_init_kpad.c`（PID1 init / DSU 引导）
- `build/scripts/clean_dsu.sh`
- `compat/op13compat/samgr_dsu_token_bridge.cpp`（DSU token 桥）
- `compat/op13compat/dsu_app_registry.h`
- `compat/op13compat/dsu_service_scope.h`
- `compat/op13compat/include/string`、`compat/op13compat/include/vector`
  （仅为编译上述 token 桥提供的最小 std 声明）

本仓库**不包含** `/root/kpad_work/oneplus13` 或 `/root/kpad_work/op13_ref`
中的任何源码、文档、二进制、固件或补丁，也不包含上述被移除的 DSU 文件。

**可编译性提示**：`compat/op13compat/` 因缺少被移除的 DSU 头/桥文件，不再是
完整可编译的单元——`op13compat_ops.h`、`op13compat.c`、`desktop_client.c` 都
`#include` 了已移除的 `dsu_service_scope.h`/`dsu_app_registry.h`；`paramd.c` 也
通过 `op13compat_ops.h` 间接受影响。其余源文件保留作为参考实现，使用者需自行
补齐 DSU 引导/令牌桥部分。

---

## 4. 用户自备固件（不包含）

以下内容**不进入**本仓库，使用者需自行合法取得：

- HarmonyOS 7 donor 固件（开发中为华为平板固件，如 XYAO-W00）及其 system/
  vendor/chip_prod/sys_prod/cust/preload 解包树；HAP/HSP、主题、字体、壁纸、
  EFI/AVB 材料；donor 的系统库与配置；
- 小米（Redmi K Pad / MT6991）OTA 与固件：`vendor_dlkm` 内核模块（含
  `mali_kbase_mt6991_r49.ko` 等 GPU 模块）、触摸内核模块、Novatek 触摸固件、
  `mali_csffw.bin`、`libGLES_mali.so` 等任何厂商二进制；
- 任何由 `build_image_only.sh` 生成的镜像（`out/*.img`、`system.img` 等）。

本仓库中的脚本只描述**对用户自备固件的改动**，不提供原始二进制。

---

## 5. 本项目自有代码与许可证

- 自有代码/脚本/文档：**Apache-2.0**。
- `display/gpuprobe/egl_probe.c`、`display/gpuprobe/kbase_probe.c`：
  文件头 `SPDX-License-Identifier: MIT`（与上游 Mesa kbase 文档一致）。
- `patches/mesa-26.3-ohos-panfrost.patch`：MIT（Mesa 适配部分；hmos2sweet
  来源部分保留 Apache-2.0 声明）。
- 第三方头文件：各文件原许可证。
