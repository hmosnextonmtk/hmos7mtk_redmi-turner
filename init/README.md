# init/ — paramd、init 配置与启动脚本

| 文件 | 说明 |
|---|---|
| `paramd/paramd.c` | 参数服务 + BootEvent + 服务启动/守护 + GPU EGL 探针门控 + 日志镜像 + 桌面安装门控（b422：touch-raw、亮度采样/自动亮度关闭、guide disable、OOBE 判定；**b425：`bootanim_tick()` 等 composer VDI + render_service 后再启动开机动画，`no_bootanim` 可关；镜像 `composer-stats.log`**）。 |
| `init.cfg` | donor `init.cfg`（OpenHarmony init 配置） + 本项目改动；**不写厂商路径以外的专有内容**。语义 diff 见 `init.cfg.changes.md`。 |
| `configs.changes.md` | 其它 donor 配置（display_manager_config、fstab、graphic.cfg 等）的改动记录；不复制 donor 文件 |
| `scripts/kpad_boot_events.sh` | bootevent 服务脚本（写 `bootevents_started` 标记） |
| `scripts/kpad_boot_logs.sh` | 启动日志采集 |
| `scripts/kpad_prepare_scene_data.sh` | SceneBoard 数据准备 |
| `scripts/kpad_after_activation.sh` | 账号激活后步骤 |
| `tokeninit/initwrap.c`、`tokendev.c` | 早期 init wrapper：预建 `/dev/access_token_id` + 假 token 设备（`libtokendev.so`） |
| `initwrap/initwrap.c` | 更早的 init wrapper（保留作历史） |

## init.cfg 改动

`init.cfg.changes.md` 自动生成自 donor 与本仓库文件的 JSON 语义比较：

- import 固定为 `/vendor/etc/init.kirin9000s.cfg`（DSU 根没有 `ohos.boot.hardware`）；
- pre-init 删除 `start watchdog_service`；
- boot 增加 `start kpad_boot_events`；
- 新增 service `kpad_boot_events`（10 个 bootevent，`disabled:1`，`once:1`）。

> **DSU 引导不在本包**：`dsu_init_kpad.c`（PID1）已按许可要求移除，需自备。
> `paramd.c` 通过 `op13compat_ops.h` 间接依赖已移除的 DSU 头
> （`dsu_service_scope.h`/`dsu_app_registry.h`），当前包内不能直接编译；见
> `docs/PROVENANCE.md` §3。

## 构建

```bash
( cd tools/paramd && musl-gcc -O2 -static -I ../composer/inc -o paramd paramd.c )
musl-gcc -O2 -static -o tools/tokeninit/initwrap tools/tokeninit/initwrap.c
musl-gcc -O2 -fPIC -shared -o tools/tokeninit/libtokendev.so tools/tokeninit/tokendev.c -ldl
```

## 注意

- `paramd.c` 为 b425 版本（含 b422 的 touch-raw/亮度/guide/OOBE 判定，以及 b423/b424 的 Wi-Fi/BT/相机与卷键诊断、b425 的 `bootanim_tick`、`composer-stats` 镜像）；与 b425 镜像一致。DSU 引导 `dsu_init_kpad.c` 不在本包。
- 安装器 `kpad_install_desktop.sh` 的生成物快照在 `build/installer/`。
- 模块路径（`/system/etc/kpad-periph/*.ko`、`/system/etc/kpad-touch/*.ko`）是用户
  自备 OTA 的产物，本仓库不提供。
