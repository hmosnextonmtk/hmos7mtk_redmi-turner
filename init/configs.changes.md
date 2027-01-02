# 我们对 donor 配置的改动（不随仓库提供 donor 原文件）

本仓库只包含 `init/init.cfg` 的完整副本（OpenHarmony init 配置 + 本项目改动，
见 `init.cfg.changes.md`）。其它配置文件是 donor 文件，仅在构建期被修改，
这里记录改法与原因，**不复制 donor 文件**。对应的修改代码在
`build/build_image_only.sh` 与 `build/py/strip_hdf_hosts.py` 中。

> **2027-01-01 OSS 默认说明**：本仓库代码仍是 b425 快照；**只把显示默认与文档改为
> 1080p**。1.5K（345 dpi）/3K native（450 dpi）已知有问题，仅作实验性开关保留，
> 不发布、不推荐、不要作为默认。下面 b421/b422 的“默认 native”是**历史记录**，
> 当前构建脚本默认写 `1080p`（`oss1080` 断言）。见 `docs/FIVE_BUGS.md` §4。

## 1. `/system/etc/window/resources/display_manager_config.xml`（及两份 sys_prod 副本）

- 修改者：`build_image_only.sh` 的 `b394` Python 段。
- 改动：
  - `<dpi>` 改为所选显示模式对应的密度（1080p=259、1.5k=345、native=450）；
  - `buildInDefaultOrientation` 设为 2（横屏），缺失时插入；
  - 在 system 与 sys_prod/hm_roots 两处保持同样内容，避免 vp 尺寸漂移；
  - 生成 `display_manager_config.1080.xml`、`.15k.xml`、`.native.xml` 变体，
    由 PID1（`display_mode_bind`）根据 `/data/service/el1/public/kpad/display_mode`
    （或 `/system/etc/kpad_display_mode`）bind mount 覆盖。
- 原因：K Pad 面板是 1880×3008（450 dpi）；逻辑 vp 固定 668×1069，切分辨率时只改
  密度与渲染尺寸，避免 UI 重新布局。
- b421 默认：`1080p`（259 dpi）；**b422 历史默认：`native`（3K，1880×3008，450 dpi）**。
  b422 里 `1080p` 会真正 bind 259 dpi 变体（不再依赖基准文件），`native` 时不再 bind；
  `display_rotation_fixed` 的竖屏回退在三种分辨率下都生效（`display_rotation_fixup()`）。
- **本 OSS 发布版（2027-01-01）：默认/唯一发布 `1080p`（259 dpi，bilinear 上采样）；
  1.5K/3K 仅实验、不发布**（3K 慢、1.5K 文字/缩放；见 `docs/FIVE_BUGS.md` §4）。

## 2. `/vendor/etc/fstab.kirin9000s`（两处：vendor 与 system/hm_roots/vendor）

- 修改者：`build_image_only.sh` 的 `b393` Python 段。
- 改动：把 `/version`、`/preload`、`/patch_hw`、`/log`、`/misc` 五个挂载点
  移动到 `/data/...`；`/usr`、`/vendor`、`/sys_prod`、`/chip_prod`、`/cust`、
  `/data` 保持不变。
- 原因：donor fstab 挂载的这五个路径在 DSU root 中不存在，挂载失败会让系统停在
  "重启后需要输入密码"的强认证锁屏状态。

## 3. `/system/etc/init/graphic.cfg`

- 修改者：`build/py/strip_hdf_hosts.py`。
- 改动：去掉 `composer_host`/`allocator_host` 的 init 启动项与 render_service
  `on-restart` 里的 `reset` 动作。
- 原因：这两个 HDF host 由 `paramd` 统一启动/守护；init 再启动会导致两个
  hdf_devhost 实例争抢同一 host id / display 服务，并被 init 每 ~2.5 s SIGKILL。

## 4. `/system/etc/kpad_display_mode`

- 新增文件（构建期写入），内容 `1080p`（**本 OSS 默认/唯一发布**）、`1.5k` 或 `native`
  （含换行）。b422 历史默认是 `native`（3K）；本 OSS 发布版已改回 1080p，1.5K/3K 仅实验。
- 作用：PID1 的 `display_mode_bind()` 与 composer VDI 的渲染模式选择；
  `/data/service/el1/public/kpad/display_mode` 仍可覆盖。
- b422 历史：默认 `native` → composer 的 `render=panel=1880×3008`、`scale_enabled=0`
  （无 CPU 上采样）。本 OSS 默认 `1080p` → `render=1080×1728`、`scale_enabled=1`
  （bilinear 上采样到 1880×3008）。

## 5. `/system/etc/harmony-dsu/backlight-logical-max`

- 新增文件，内容 `65535`；VDI 用其作为逻辑背光量程。

## 5.1 `/system/etc/harmony-dsu/usb-adb.sh`（b422 新增 stub）

- 构建脚本生成的可执行 stub（0755）：只打印一行并 `exit 0`，不启动任何 ADB。
- 原因：PID1 以前每次开机 exec 这个从未存在的脚本（失败 127）；现在 PID1 先
  `access(..., F_OK)` 再要求 `/data/service/el1/public/kpad/enable_usb_adb` 才 exec。
  默认不暴露 ADB。本仓库不包含该 stub 文件（内容见 `build/build_image_only.sh`）。

## 6. `init.cfg`

见 `init/init.cfg.changes.md`（固定 fstab 名、去 `watchdog_service`、
新增 `kpad_boot_events` service）。

## 7. 其它

- donor 的 `appspawn.cfg` 等在上游历史中有过改动（去掉 env/secon 对象），
  但相关组件（appspawn wrapper）未随本次显示链快照导出；需要时按 b422 前
  的 kpad-port 历史处理。
- b422 另改 `tools/dsu_init_kpad.c` 的 `display_mode_bind()`/`usb-adb` 判断与
  `tools/patch_b422_oobe_settings.py` 的 libsettings cave；**DSU 引导文件不在本包**
  （见 `docs/PROVENANCE.md`）。
- 所有替换都在用户自备 donor/OTA 的 stage 树上进行，本仓库不含 donor 文件。

## 8. b425 追加

### 8.1 `/system/etc/init/bootanimation.cfg`

- 修改者：`tools/patch_b425_bootanim_theme.py`（**未随本包导出**，见 8.2）。
- 改动：增加 `"start-mode": "condition"`，使 init 不再在 t=22 自动启动
  bootanimation（b424 日志：started t=22、finished t=43，而 composer VDI 到
  t=43.139 才加载）。
- 替代：`paramd` 的 `bootanim_tick()` 等到 `/data/harmony-logs/composer-loaded`
  且 `render_service` 存在后才 fork/exec `/system/bin/bootanimation`；6 s 后仍未
  退出则 SIGKILL；`/data/service/el1/public/kpad/no_bootanim` 可关闭；t>120 仍
  未就绪则放弃。`/sys_prod/media/themes` 存在时桌面使用 donor 的 Boundless 主题。

### 8.2 `/sys_prod/media/themes/*`（华为素材，不进 OSS）

- b425 镜像需要 donor 的 `Boundless.hwt`（37,382,201 B）与
  `wallpaperdefault.jpeg` / `wallpaperlockdefault.jpeg`（各 1,189,065 B）。
- **本包不包含**这三个文件，也不包含 `tools/patch_b425_bootanim_theme.py`
  （其文件头明确声明素材不进 kpad-oss）。请使用自备 donor 的
  `sys_prod/media/themes` 与 `bootanimation`；构建脚本中该段需要自备脚本/素材
  或自行删除。
- 不要把它们提交到开源仓库。

### 8.3 `/data/harmony-logs/composer-stats.log`（运行期新增）

- 由 composer VDI 写入（`/metadata/gsi/dsu/logs/composer-stats.log` 镜像），
  paramd 也把它加入 `collect_dev_logs`。每 present/skip 一行、每 2 s 或每 32 帧
  汇总；与 donor 配置文件无关。

### 8.4 显示模式别名（b425 已确认的不一致）

- VDI 认 `native|off|1880`、`1.5k|15k|1440|qhd|1.5k+`、`1080p|1080|fhd`，缺省 1080p；
  PID1 认 `native|3k|1880|off`、`1.5k|15k|1440|qhd`、`1080p|1080|fhd`，缺省 native。
- 本包不含 PID1；请用 `native` / `1.5k` / `1080p` 三个标准值，避免 `3k`/`1.5k+`。
