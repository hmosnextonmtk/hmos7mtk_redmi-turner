# compat/ — PJZ110 服务兼容层（不含 DSU 部分）

> **许可范围**：项目所有者确认，参考一加13/PJZ110 项目的**非 DSU 部分已取得
> 再分发许可**，本目录保留其余源文件并署名；**DSU 引导/令牌桥部分不允许开源，
> 已从本包移除**。本仓库不包含一加参考树的任何文件。

## 已移除（DSU token 桥 / 作用域登记）

| 文件 | 原作用 |
|---|---|
| `op13compat/dsu_service_scope.h` | 判定"是本 DSU 已登记的 native 服务"（boot_id + pid + ticks + mount ns + root UID + 白名单） |
| `op13compat/dsu_app_registry.h` | 应用 UID/token 的 root 权威登记 |
| `op13compat/samgr_dsu_token_bridge.cpp` | DSU token 桥（`libsamgr_desktop_bridge.so`） |
| `op13compat/include/{string,vector}` | 仅为编译上述 token 桥提供的最小 std 声明 |

## 现状：不是完整可编译单元

- `op13compat_ops.h`、`op13compat.c`、`desktop_client.c` 都
  `#include "dsu_service_scope.h"`（`op13compat.c` 还 `#include "dsu_app_registry.h"`）；
- `op13compat_registry.c` 通过 `op13compat_ops.h` 间接受影响；
- `init/paramd/paramd.c` 通过 `#include "../op13compat/op13compat_ops.h"` 间接受影响。

保留的 `.c`/`.h` 作为**参考实现**（非自包含）。需要完整构建时，请自行补齐 DSU
作用域/登记/令牌桥部分（本包不提供）。详见 `docs/PROVENANCE.md` §3。

## 保留的文件

| 文件 | 作用 |
|---|---|
| `op13compat/op13compat_ops.h` | `op13compat_scan_register()`（扫 /proc 登记）、`op13compat_write_tokens()`（生成 `nativetoken.json`）——依赖已移除的 DSU 头 |
| `op13compat/op13compat.c` | bm 前台 interpose、`SetSelfTokenID`/`GetSelfTokenID`/`IPCSkeleton::*` 子进程 token 保留、`PR_SET_KEEPCAPS` 放宽、`setresuid` 前后发布应用身份、appspawn 自登记——依赖已移除的 DSU 头 |
| `op13compat/op13compat_registry.c` | `--snapshot/--status/--scan/--register PID NAME` 管理工具 |
| `op13compat/desktop_client.c` | 进入 launcher mount namespace 后 fork/暂停/登记/放行 bm 或 aa——依赖已移除的 DSU 头 |
| `sawrap/sa_wrap.c` | `sa_main` 包装器：捕获 stderr、设置 preload 链后 exec `sa_main.real` |

## 运行时约定（供参考）

- 登记表：`/metadata/gsi/dsu/op13compat/native-services-v2.tsv`
  （`boot_id<TAB>pid<TAB>ticks<TAB>mnt_ino<TAB>0<TAB>name`，0644 root）
- 应用身份：`/metadata/gsi/dsu/op13compat/app-identities/`、`app-tokens.tsv`
- token 文件：`/data/service/el0/access_token/nativetoken.json`（0640，原子 rename）
- 事件日志：`/metadata/gsi/dsu/op13compat/events.log`

## 构建（当前包内不可直接编译）

`dsu_service_scope.h` 已移除，下列命令在补齐 DSU 头/桥前会失败，仅作命令参考：

```bash
musl-gcc -O2 -fPIC -shared -o tools/op13compat/libop13compat.so \
    tools/op13compat/op13compat.c -ldl
musl-gcc -O2 -static -o tools/op13compat/op13compat_registry \
    tools/op13compat/op13compat_registry.c
musl-gcc -O2 -static -o tools/op13compat/desktop_client \
    tools/op13compat/desktop_client.c
musl-gcc -O2 -static -o tools/sawrap/sa_wrap tools/sawrap/sa_wrap.c
# DSU token 桥不在本包（samgr_dsu_token_bridge.cpp 已移除）
```

## 说明

- `paramd.c` 通过 `op13compat_ops.h` 间接受 DSU 头移除影响。
- 显示/GPU 的核心链（composer VDI、Mesa、DRM/GPU 探针、input_compat、iohook、
  segvguard、gpumapfix）不依赖本目录的 DSU 部分。
