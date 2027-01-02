# 来源、许可范围与 DSU 移除说明

本仓库只包含 kpad-port 自有的源码/脚本/文档/补丁，**不包含**任何厂商或参考项目
的二进制、固件或源码文件。许可范围以项目所有者的确认为准：

> 参考一加13/PJZ110 项目的**非 DSU 部分已取得再分发许可**；
> **DSU 部分不允许开源**，已从本包移除。

## 1. 已取得许可并随包保留的参考衍生文件

项目所有者确认，以下文件（自有移植实现，参考一加13/PJZ110 项目）已获再分发许可，
本仓库保留并署名：

- `display/composer/composer_vdi.c`（以及 `composer_vdi.cpp`、`hdi_shim.c`）
- `init/paramd/paramd.c`
- `build/build_image_only.sh`
- `compat/op13compat/` 的其余源文件（`op13compat.c`、`op13compat_ops.h`、
  `op13compat_registry.c`、`desktop_client.c`）
- `input/input_compat.c`、`input/screenlock/patch_b416_screenlock.py` 等（思路参考，
  实现自有）
- `patches/patch_*.py`（部分思路参考 OpenHarmony/一加13，各报告有记录）

文件头与注释中的参考来源说明予以保留。本仓库**不包含**
`/root/kpad_work/oneplus13` 或 `/root/kpad_work/op13_ref` 中的任何文件。

## 2. DSU 部分已移除（不允许开源）

按最严格口径（文件名/职责属 DSU 引导或 DSU token 桥），以下文件已从 `kpad-oss`
删除，不随本仓库分发：

| 已移除文件 | 原职责 |
|---|---|
| `init/dsu_init_kpad.c` | PID1 init / DSU 引导（DSU 检测、userdata、模块加载、exec `init.ohos`） |
| `build/scripts/clean_dsu.sh` | DSU 测试前清理脚本 |
| `compat/op13compat/samgr_dsu_token_bridge.cpp` | DSU token 桥（C++） |
| `compat/op13compat/dsu_app_registry.h` | DSU 应用 UID/token 登记 |
| `compat/op13compat/dsu_service_scope.h` | DSU 服务作用域判定 |
| `compat/op13compat/include/string`、`.../include/vector` | 仅为编译上述 token 桥提供的最小 std 声明 |

已用 `find kpad-oss -type f | grep -i dsu` 复查：树内不再有文件名含 `dsu` 的文件。

## 3. 由此产生的可编译性缺口

`compat/op13compat/` 现在**不是完整可编译单元**：

- `op13compat_ops.h`、`op13compat.c`、`desktop_client.c` 都
  `#include "dsu_service_scope.h"`（及 `dsu_app_registry.h`）；
- `op13compat_registry.c` 通过 `op13compat_ops.h` 间接受影响；
- `init/paramd/paramd.c` 通过 `#include "../op13compat/op13compat_ops.h"` 间接受影响。

保留这些文件作为**参考实现**（非自包含）。需要完整构建时，请自行补齐 DSU 引导/
作用域/令牌登记部分（本包不提供）。显示链中不依赖 DSU 文件的部分（composer VDI、
DRM/GPU 探针、Mesa 补丁、input_compat、iohook、segvguard、gpumapfix 等）不受影响。

## 4. 不存在的风险项

- 没有 `oneplus13/`、`op13_ref/` 路径下的文件；
- 没有从一加参考树拷贝的二进制、截图、文档（本目录的 docs 是重写的）；
- 没有 HUKS/TEE 第三方实现；
- 没有华为/小米固件二进制；
- 没有 b425 的华为主题素材（`sys_prod/media/themes/{Boundless.hwt,*jpeg}`）与
  `bootanimation`；`tools/patch_b425_bootanim_theme.py` 亦未导出，镜像需使用自备
  donor 的主题/开机动画素材；
- 没有私钥（`build_sign_publish.sh` 引用 `keys/key.pem`，但文件不随仓库提供）；
- 没有 DSU 引导/令牌桥文件（见 §2）。

## 5. 保留声明

- 参考项目的非 DSU 部分：已取得再分发许可（项目所有者确认），随包保留并署名；
- DSU 部分：不包含、不分发；
- 若许可范围有变化，请同步更新本文件、`ATTRIBUTION.md` 与 `NOTICE`。
