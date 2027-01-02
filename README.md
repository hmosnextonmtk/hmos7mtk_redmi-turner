# 红米 Kpad 开机华为 HarmonyOS 7

可能适用于所有天玑 9400+（MT6991）的机型。本方案为 DSU，因 DSU 相关方案原作者不开源 DSU 相关源码，故此项目仅开放能够基本开机的源码，其他 MTK 或许也可以借用此思路/源码编辑开机。

**免责声明：** 本项目不含华为官方固件内的任何二进制 ELF 文件、闭源固件组件，全部代码都是借助 AI Agent 工具独立开发。源码仅供个人学习研究使用，严禁商用。本项目不适配其他机型，但相关实现思路与部分修复方案代码可通用，编译、移植、刷入操作带来的设备损坏、变砖、数据丢失、厂商三包服务失效等全部风险，由使用者自行承担，作者不负任何责任。

---

> ## ⚠️ 重要警告（必读）：**本仓库只发布 / 只支持 1080p**；下面 5 处“看起来像 bug”的地方**绝对不能修**
>
> **发布默认且唯一支持的分辨率：1080p（1080×1728，259 dpi，bilinear 上采样到 1880×3008）。**
> **1.5K 与 3K native 已知有问题（1.5K：文字/缩放异常；3K：慢 / 黑屏等），仅作为实验性开关保留；不推荐、不要作为发布默认。** 构建/镜像默认固定 1080p（见 `build/build_image_only.sh` 的 `oss1080` 断言）。
>
> 下面 5 项是当前“能亮屏 / 有桌面”的**承重条件**，不是待修 bug。**不要顺手修、不要恢复、不要“优化”成更正统的实现**；任何一项被改动都可能触发连锁反应，导致**系统无法亮屏 / 黑屏 / 卡死**。完整说明见 `docs/FIVE_BUGS.md`。
>
> 1. **OOBE/guide 被禁用**（HAP `.disabled` + `bm uninstall`）：不能“修 OOBE”或恢复 guide。
> 2. **fake DataShare**：不能用真 DataShare（WMS orientation 查询会死循环 → `SetRoot=0` 黑屏）。
> 3. **锁屏禁用**（`libscreenlock.disabled` 变体）：无 TEE/凭据，恢复锁屏会黑锁 / 密码页。
> 4. **1080p 是唯一发布分辨率**：1.5K / 3K 都出问题（慢 / 黑 / 缩放），**不要改默认**。
> 5. **theme/wallpaper 的 `/data` 种子 + `/sys_prod/resource` bind**：不要清 `/data/service/el1/public/themes`、不要把 `theme_cfg.json` 的键写成 `theme`/`icon_id`（必须是 `ohos.application.themeId` + 正确的 `const.product.software.version`）、不要删 `/sys_prod/resource`。
>
> 另：本镜像的 `/system/bin/tr`、`/system/bin/getprop` **不存在**（环境缺失，不是 bug）；输出为空时不要误判状态。
>
> > 关于 3K 的技术背景（**仅存档 / 实验参考，不发布**）：`GetDisplayCapability` / `GetDisplaySupportedModes`
> > 在 `InitDisplay` 之前被 HDI host 调用；旧 VDI（≤b422）此时 `render_w=0`，兜底回答
> > 1080×1728；native 不缩放时 1080×1728 的帧被扫到 1880×3008 的 CRTC → 黑屏（b424
> > 日志 `GetScreenActiveMode: screen[0] pixel[1080 * 1728]`）。b425 的
> > `display_probe_from_query` + client≠panel 强制缩放修掉了这条黑屏路径，但 3K 仍慢
> > （b425 实测 80–129 ms/frame），1.5K 仍有文字 / 缩放问题，**因此两者都不再作为发布默认或推荐**。
> > 详见 `docs/DISPLAY.md` §0 与 `docs/FIVE_BUGS.md` §4。


# kpad-oss — Redmi K Pad (MT6991) 上 HarmonyOS 7 DSU 的显示 / GPU / 输入链源码

本仓库是 **kpad-port**（一个把 HarmonyOS 7 Linux 用户空间以 Android DSU 方式跑在
小米 Redmi K Pad 上的个人研究项目）中**可以独立开源的部分**：我们自己写的
显示、GPU、输入、初始化、构建与补丁源码，以及文档。

> **不是**华为/小米/一加的固件仓库，**不包含任何厂商二进制**。
> 目标设备、HarmonyOS 7 donor 与小米 OTA 都需要使用者自行合法取得。

- 目标设备：Redmi K Pad（`missi`/`turner`，MT6991，1880×3008 LCD，450 dpi）
- GPU：Mali-G925-Immortalis MC12（12 核），Android GKI 6.6.118 + `mali_kbase`
  r49p1（UAPI 1.30，CSF）
- 用户空间：HarmonyOS 7（Kirin9000s donor，OHOS-musl）作为 DSU `system_gsi`
- 当前快照：**b425 代码**（2026-12-30）。包含 b425 的 3K 探针修复
  （`display_probe_from_query`、client≠panel 强制缩放、native 黑帧策略、
  `composer-stats.log`）、b423 OOBE cave 分支修复、b424 Wi-Fi/BT/相机闭包、
  b425 主题/开机动画的**构建逻辑**（华为素材不在本包，需自备 donor）；
  触摸 libinput udev 标签、OOBE 4-key、自动亮度开关、usb-adb stub 等 b422 内容保留。
  **本 OSS 发布版（2027-01-01）只改默认与文档**：默认 / 唯一发布分辨率改为 **1080p**
  （b425 原默认是 3K native；1.5K/3K 现标为实验性、不发布），新增 `docs/FIVE_BUGS.md`
  与顶部警告；**没有合入 b426+（尤其 b457+）的代码**。

---

## 当前状态（截至 b425）

| 链路 | 状态 |
|---|---|
| Composer VDI（`libdisplay_composer_vdi_impl.z.so`） | 已实现：直连 MTK legacy KMS（`DRM_IOCTL_MODE_SETCRTC`），客户端合成；含黑帧保护、PAGE_FLIP、缩放、LCD 背光（`/sys/class/leds/lcd-backlight`）、v1.4/v1.5 导出；**b425：getter 前 `display_probe_from_query`（旧 VDI 在 InitDisplay 前回答 1080×1728，native 不缩放会黑；本 OSS 默认 1080p 走 1080×1728 + bilinear 上采样，探针保留给可选 native）、client≠panel 强制缩放、native 黑帧仅 snb==0 / 连续 60 帧兜底、`composer-stats.log`** |
| RenderService | 通过 `render_wrap` 启动原 donor renderer；RGB 直出；b386/b396 等补丁见 `patches/` |
| Mesa | 26.1 softpipe（默认保底，`/system/lib64`）+ 26.3 Panfrost/kbase（隔离在 `/system/lib64/kpad-mesa-26.3`，由 paramd 的 EGL 探针门控） |
| GPU（Panfrost/kbase） | **已可出图**：`egl_probe` 在宿主同内核上以 `Mali-G925-Immortalis MC12 (Panfrost)`、GLES 3.1 通过 64×64 离屏三角形；b420 起失败自动回退 26.1 |
| 显示分辨率 | **唯一发布 / 默认：1080p（1080×1728，259 dpi，bilinear 上采样到 1880×3008，`scale_enabled=1`）**。**1.5K（1440×2304/345 dpi）与 3K native（1880×3008/450 dpi）已知有问题**（1.5K：文字/缩放异常；3K：慢/黑屏），仅作为实验性开关保留，**不发布、不推荐、不要作为默认**；切模式需写入 `/data/service/el1/public/kpad/display_mode` 并重启（见 `docs/FIVE_BUGS.md` §4） |
| 主题 / 开机动画 | b425：镜像需要 donor 的 `sys_prod/media/themes`（Boundless 主题/壁纸）与 `bootanimation`；**本包不含这些华为素材，使用自备 donor**；`paramd` 的 `bootanim_tick` 等 composer VDI 加载后再启动 bootanimation（`no_bootanim` 可关）。**运行时的 theme/wallpaper 数据是承重条件**：`theme_cfg.json` 必须是 `ohos.application.themeId` + `const.product.software.version`、`/data/service/el1/public/themes` 不能删、`/sys_prod/resource` 必须存在并挂到 variant 资源；见 `docs/FIVE_BUGS.md` §5 |
| 触摸 | `input_compat`（libevdev 兼容 + 设备重开 + sysfs 合成）+ `iohook` errno 修复；**b422 合成 `ID_INPUT`/`ID_INPUT_TOUCHSCREEN` udev 标签**（libinput 之前因 eventN 的 uevent 缺 EV/ABS/KEY 键而丢弃设备） |
| 锁屏 | `patch_b416_screenlock.py`：disabled-lock（无密码锁屏）+ 滑屏解锁；**承重绕过：不要恢复锁屏 / 不要启用凭据锁屏**（无 TEE/凭据会黑锁/密码页，见 `docs/FIVE_BUGS.md` §3）；不提供 PIN/软件 HUKS |
| 亮度 | VDI 写 sysfs `lcd-backlight`（逻辑量程 65535）；paramd 每秒采样背光变化；**b422 开机写 `settings.display.auto_screen_brightness=0`**（可 `auto_brightness_on` 关闭该策略） |
| OOBE / 桌面 | b422：`libsettings` 查询入口对 4 个 OOBE key 直接返回 `"1"`，`bm disable com.huawei.hmos.hwstartupguide` 兜底；**当前验证方案是直接禁用 guide HAP（`.disabled` + `bm uninstall`）**——**承重绕过：不要“修 OOBE”、不要恢复 guide**（会回到看门狗循环/卡死，见 `docs/FIVE_BUGS.md` §1）；paramd 回读 SceneBoard Oobe 判定行 |
| 上机验证 | 说明：下表的 b4xx 记录是 b425 快照时期的历史；**本 OSS 发布版默认 1080p**，不再默认 3K。b419 在机上黑屏（`/dev/mali0` 11:27 编码 bug + 26.3 softpipe 窗口崩溃）；b420–b422 已构建/发布但**未上机**；b423 修 b422 OOBE cave 绝对 `br`（SceneBoard si_addr=0xf540 黑屏）；b424 黑屏根因定位为 RS 拿到 1080×1728；**b425 已发布、未上机**（3K probe 修复待真机确认） |
| USB/ADB | b422：`usb-adb.sh` 缺失导致 PID1 每次 exec 失败 → 改为先 `access()` 并放安全 stub（默认不暴露 ADB，需 `/data/service/el1/public/kpad/enable_usb_adb` opt-in） |

> 详细状态与后续项见 `docs/STATUS.md`；构建与运行说明见 `docs/BUILD.md`。

---

## 五个承重 Bug / 绕过（速查，**不要修**）

> **再次强调**：这些看起来像 bug，是当前“亮屏 / 进桌面”的承重条件。**不要尝试修补、不要恢复“正统实现”、不要清数据**；连锁反应可能导致黑屏 / 无显示 / 卡死。完整版见 [`docs/FIVE_BUGS.md`](docs/FIVE_BUGS.md)。

| # | 现状（看起来像 bug） | 为什么不能修 | 修了会怎样 |
|---|---|---|---|
| 1 | **OOBE / guide 被禁用**：HAP 改 `.disabled`，安装期 `bm uninstall com.huawei.hmos.hwstartupguide` | OOBE 永远完不成；settings cave 未命中 / 无 SP；guide 被看门狗反复杀（kill #1..#20） | 恢复 guide → 灰色 OOBE 页闪退 / 半过渡卡死，回到 7 s 循环；还可能触发 `finishOobe` 竞态 → 无图标 |
| 2 | **fake DataShare**：libsettings/consumer/common 走空 helper / 快失败，不接真 DataShare | 真 DataShare 在 BMS 未就绪时阻塞；WMS 的 orientation 查询会死循环 | `SetRoot=0` → 黑屏；`15700010` 风暴；桌面不发布 |
| 3 | **锁屏禁用**：`libscreenlock.disabled` + `screenlock_state=false` | 无 TEE / 无凭据；StrongAuth 会强制 after-boot 密码页 | 黑锁 / 无法解锁的 PIN 页；桌面被挡住 |
| 4 | **发布只有 1080p**：1080×1728，259 dpi，bilinear 上采样到 1880×3008 | 1.5K 有文字/缩放问题，3K 有慢/黑屏问题；1080p 是唯一稳定组合 | 改成 1.5K/3K → 慢、文字异常或黑屏；**不要改默认** |
| 5 | **theme/wallpaper 的 `/data` 种子 + `/sys_prod/resource` bind** | wallpaper_service 只认 `/system:/chipset:/sys_prod:/chip_prod` 下的 `resource/themes`；theme_cfg 键必须是 `ohos.application.themeId` + `const.product.software.version` | 缺 resource bind 或种子 → `wallpaperDefaultDir fail=24` → 黑壁纸/黑屏；键写错 → ThemeManager 校验失败 |

**环境缺失（不是 bug）**：`/system/bin/tr`、`/system/bin/getprop` 在本镜像不存在；相关诊断输出为空时不要据此判断状态（可能误判 `themeId` / `asound` / `sensor` 为空）。

---

---

## 架构

```
Android (HyperOS, MT6991)  --bootloader/kernel-->  DSU (system_gsi)
                                                   │
                                    Android first-stage init / gsid
                                                   │  /system/bin/init (kpad bridge)
                                                   ▼
                                     PID1: DSU 引导（不在本包，需自备）
                                     ├─ 保护实体挂载、挂 DSU userdata、binder/dev
                                     ├─ 按依赖 finit_module 加载 gz / GPU / 触摸 / 音频…
                                     └─ exec /system/bin/init.ohos --second-stage
                                                   │
                                                init.ohos (donor)
                                     ├─ init.cfg: pre-init/init/boot … + kpad_boot_events
                                     ├─ 参数服务  ──► paramd（替代 donor param service）
                                     │                  ├─ 写 BootEvent / 参数
                                     │                  ├─ 启动 renderer / composer_host
                                     │                  ├─ GPU EGL 探针（26.3 Panfrost?）
                                     │                  └─ 桌面安装/账号门控（OOBE）
                                     ├─ samgr / foundation / access_token / appspawn
                                     └─ SceneBoard / lock screen / launcher
                                                   │
   render_service (donor) ── EGL/GLES ──► Mesa 26.1 (softpipe) 或 26.3 (Panfrost/kbase)
            │                                      │
            │ client target buffer               └─ /dev/mali0 (kbase, 10:283)
            ▼
   composer_host ── VDI ──► libdisplay_composer_vdi_impl.z.so
                                     └─ DRM legacy KMS: SETCRTC / PAGE_FLIP → DSI-1
```

关键点：

1. **DSU**：不是刷主系统。Android 一阶段/`gsid` 挂载 `system_gsi` 后，由自备的
   DSU PID1 引导（`dsu_init_kpad`）接管，再 exec donor `init.ohos --second-stage`。
   该 DSU 引导代码**不在本包**（见 "不包含的内容"）。
2. **paramd**（`init/paramd/paramd.c`）：donor 的 init 参数服务在本环境不可用，
   `paramd` 监听 `/dev/unix/socket/kpad_paramsv` 与 `/dev/unix/socket/paramservice`，
   提供参数读写、BootEvent 触发、服务拉起与 GPU 探针门控。
3. **composer VDI**（`display/composer/`）：HarmonyOS composer_host 通过扁平
   C 符号调用 VDI；本实现绕过 donor 的 Kirin 显示硬件路径，直接驱动 MTK legacy DRM
   并做客户端合成。
4. **Mesa**：26.1 softpipe 作为默认保底；26.3 Panfrost（`Alhkxsj/mesa` kbase fork）
   放在独立目录，由 `paramd` 运行 `egl_probe` 通过后才让 renderer 使用。
5. **输入**：MMI 的 libinput/libevdev 遇到 "optional ABS 轴 min==max==0" 会丢弃设备；
   `input_compat` 修正 ABS 表并（必要时）重开/合成设备；`iohook` 保留真实 errno。

---

## 目录

```
display/    composer VDI、DRM 探针、renderer wrapper、Mesa 构建/安装脚本、GPU 探针
init/       paramd、init.cfg、启动/安装脚本、init wrapper（DSU PID1 已移除）
input/      input_compat、iohook、segvguard、gpumapfix、锁屏补丁
compat/     PJZ110 服务兼容层（op13compat）、sa_main wrapper —— 见下方来源说明
build/      镜像构建/签名/发布脚本、生成的 installer
patches/    对 donor/Mesa 的补丁脚本与 Mesa 26.3 补丁（不含任何原始二进制）
docs/       架构、构建、GPU、输入、状态、来源与许可证说明
third_party/第三方来源指针（Mesa）与 NOTICE
tools/      check_oss_tree.sh（二进制/内容/文件清单校验）
LICENSE     Apache-2.0
NOTICE      第三方版权与许可证
ATTRIBUTION.md  详细出处与边界
OSS_FILELIST.md 每个文件来源/许可证/可公开性
```

---

## 构建与刷入（概要）

> 本仓库是**源码子集**，不是一键构建的完整镜像工程。DSU 引导/PID1
> （`dsu_init_kpad.c`）、DSU token 桥及账号/安装/签名/HUKS 等部分**不在本包**，
> 需要自备或补齐；详见 `docs/BUILD.md`。所有构建脚本都保留原样，其中的路径
> （`/root/kpad_work/kpad-port`、`donor/`、`kpad_rom/`、`out/`）需要按你的工作区调整。

### 1. 需要准备

- 一台已解锁、可运行 Android DSU 的 Redmi K Pad（MT6991，Android 16/6.6 内核）；
- **自备 HarmonyOS 7 donor 固件**（开发中使用华为平板固件 XYAO-W00），自行解包到
  `donor/{system_tree,vendor_tree,chipprod_tree,sysprod_tree,...}`；
- **自备小米 K Pad OTA/固件**，提取内核模块（GPU 闭包、触摸、音频等）与固件
  （`mali_csffw.bin`、Novatek 触摸固件等）到 `kpad_rom/`；
- 工具链：aarch64 musl 交叉编译器（`musl-gcc`）、`aarch64-linux-gnu-gcc`、
  Python 3、`mkfs.erofs`/`make_ext4fs`、ninja/meson/clang-18（构建 Mesa）；
- 一台 Linux 主机（本项目在 Ubuntu 上开发）。

### 2. 构建顺序（显示链）

```bash
# 在 kpad-port 工作区中（本仓库文件需映射回 tools/ 布局，见 docs/BUILD.md）
bash tools/install_mesa26.sh          # 26.1 softpipe（需自备 prebuilt 或自行构建）
python3 tools/patch_mesa_lost.py      # donor libEGL 指向 Mesa 26.1
bash tools/install_mesa_panfrost.sh   # 26.3 Panfrost 隔离目录 + egl_probe
bash tools/build_image_only.sh        # 生成 stage_new 并打包 out/system-apps.img
bash tools/build_sign_publish.sh      # AVB 签名 + 发布到 DSU 目录（需自备 key）
```

Mesa 26.3 需要先按 `docs/GPU.md` 用
`patches/mesa-26.3-ohos-panfrost.patch` 构建（产物不随仓库分发）。

> **b425 主题/开机动画**：`build/build_image_only.sh` 会调用
> `tools/patch_b425_bootanim_theme.py` 并校验 donor 的
> `sys_prod/media/themes` 三个文件；该脚本与华为素材**不在本包**。
> 请使用自备 donor 的 `sys_prod/media/themes` 与 `bootanimation`，或删掉/改写
> 构建脚本中的这一段。`paramd` 仍会在 composer VDI 加载后启动 bootanimation
> （`no_bootanim` 可关）。

### 3. 刷入 / 启动

本项目**不使用 fastboot 刷写任何实体分区**。开发流程是：

1. 把构建出的 `system.img` 放入手机上 Android DSU 使用的镜像位置
   （开发中为 `/storage/emulated/0/Download/KPADhmos7/dsu-l0/harmony/system.img`；
   由 `build_sign_publish.sh` 写入），并保留原有 DSU 的 vendor/chip_prod/sys_prod
   等映射（它们来自你的 donor/OTA 组装，不在本仓库）；
2. 通过 Android 的 DSU 机制重启进入该镜像；
3. 查看 `/data/harmony-logs/` 与 `/metadata/gsi/dsu/logs/` 下的 `paramd.log`、
   `gpu-probe.log`、`composer` 相关日志确认显示/GPU 状态。

**警告**：请勿把实验镜像刷入 `super`/`boot`/`init_boot`/`vbmeta` 等实体分区。
本仓库不提供分区表、不提供 OTA、不提供签名私钥。

---

## 不包含的内容（明确排除）

- **HarmonyOS 7 donor**：华为 system/vendor/chip_prod/sys_prod/cust/preload 解包树、
  HAP/HSP、主题/字体/壁纸、EFI/AVB 材料、donor 的系统库与配置；
- **b425 主题/开机动画素材**：`sys_prod/media/themes/{Boundless.hwt,wallpaperdefault.jpeg,
  wallpaperlockdefault.jpeg}`、donor `bootanimation`/`bootanimation.cfg` 等；
  **本包不包含，请使用自备 donor 的 `sys_prod/media/themes` 与 `bootanimation`**。
  b425 的 `patch_b425_bootanim_theme.py` 因其文件头声明“华为素材不进 kpad-oss”也
  未纳入；`build/build_image_only.sh` 仍会调用它，需要自备该脚本/素材或自行调整该段；
- **小米 / 一加 / 华为二进制**：`mali_csffw.bin`、`libGLES_mali.so`、任何 `.ko`
  （含 `kpad-periph` 的 KO）、触摸固件（Novatek）、`vendor.img`/`payload.bin`；
- **小米 OTA 的任何内容**、vendor/odm 解包物；
- **构建产物**：`out/`、`stage_new/`、任何 `.img`/`.so`/`.o`/`.a`/`.zip`；
- **OnePlus 13 / PJZ110 参考项目的源码/文档/二进制**；
- **DSU 引导/加载与 DSU token 桥部分**（已移除）：`init/dsu_init_kpad.c`、
  `build/scripts/clean_dsu.sh`、`compat/op13compat/samgr_dsu_token_bridge.cpp`、
  `compat/op13compat/dsu_app_registry.h`、`compat/op13compat/dsu_service_scope.h`、
  `compat/op13compat/include/{string,vector}`；`compat/op13compat` 因此不完整可编译；
- **HUKS/TEE 相关第三方实现**（本仓库不含 `hukssoft` 等）；
- 账号 bootstrap、codesign/install permissive、atoken 等未纳入本显示链的子项目
  （见 `OSS_FILELIST.md` 的"未导出"列表）。

`tools/check_oss_tree.sh` 会扫描并拒绝二进制文件、禁用扩展名以及若干厂商产物
标识；当前快照的文件清单与 sha256 见 `SHA256SUMS`。

---

## 来源与许可证

- 自有代码：**Apache-2.0**（`LICENSE`）。
- `display/gpuprobe/*.c`：MIT（文件头 SPDX）。
- `patches/mesa-26.3-ohos-panfrost.patch`：MIT（Mesa 适配部分）+ hmos2sweet
  Apache-2.0 来源（保留声明）。
- 第三方组件与出处：`NOTICE`、`ATTRIBUTION.md`、`third_party/mesa/SOURCE.md`。

**来源许可**：项目所有者确认，参考一加13/PJZ110 项目的**非 DSU 部分已取得
再分发许可**，本仓库保留并署名这些自有移植实现（`paramd.c`、`composer_vdi.c`、
`build_image_only.sh`、`compat/op13compat/` 其余源文件等）。**DSU 引导/加载与
DSU token 桥部分不包含在本包**，已移除 `init/dsu_init_kpad.c`、
`build/scripts/clean_dsu.sh`、`compat/op13compat/samgr_dsu_token_bridge.cpp`、
`compat/op13compat/dsu_app_registry.h`、`compat/op13compat/dsu_service_scope.h`
及仅用于编译该桥的 `compat/op13compat/include/{string,vector}`。
`compat/op13compat` 因此不是完整可编译单元（见 `docs/PROVENANCE.md`）；其余
文件作为参考实现保留。本仓库不包含一加参考树的任何文件。

---

## 文档

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — DSU→PID1→paramd→renderer/composer→Mesa/GPU 全链
- [docs/BUILD.md](docs/BUILD.md) — 环境、目录映射、构建与刷入步骤
- [docs/DISPLAY.md](docs/DISPLAY.md) — composer VDI、DRM、背光、黑帧保护
- [docs/GPU.md](docs/GPU.md) — Mesa 26.3 Panfrost/kbase 构建与应用
- [docs/INPUT.md](docs/INPUT.md) — 触摸兼容、锁屏、bootevents
- [docs/STATUS.md](docs/STATUS.md) — 已知状态与待办（GPU/显示 1080p/触屏/亮度/OOBE）
- [docs/PROVENANCE.md](docs/PROVENANCE.md) — 来源、许可范围与 DSU 移除说明
- [OSS_FILELIST.md](OSS_FILELIST.md) — 每个文件的来源/许可证/是否可公开
- [SHA256SUMS](SHA256SUMS) — 文件校验和

## 免责声明

本项目仅供个人研究/学习，**禁止商用**。不提供任何华为、小米、一加或其他厂商的
专有文件、固件、密钥或签名；使用前请确保你拥有合法取得的镜像，并自行承担刷机、
数据丢失、设备损坏与法律风险。本项目与华为、小米、一加官方无关，未获其认可或
授权。所有商标归其各自所有者。
