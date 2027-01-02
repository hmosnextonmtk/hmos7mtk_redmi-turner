# 状态与待办（快照 b425，2026-12-30）

> **2027-01-01 OSS 版本说明**：代码仍是 **b425 快照**；本发布版**只改默认与文档**。
> 默认 / 唯一发布分辨率改为 **1080p**（1080×1728，259 dpi，bilinear 上采样到
> 1880×3008）；**1.5K 与 3K native 已知有问题（1.5K 文字/缩放、3K 慢/黑屏），
> 仅作实验性开关，不发布、不推荐、不要作为默认**。新增 `docs/FIVE_BUGS.md`，
> 下列 5 条承重绕过**不要修**。没有合入 b426+（尤其 b457+）的代码。

> 本仓库快照为 **b425**。b425 已发布（raw 7,665,737,728，sha256
> `8e85f4169e6c45169170b45580225bd4b27bff40c9182884378ce65dc026004f`；发布
> `system.img` 7,726,108,672，sha256
> `a5fa56563cad9d5e169e15809b4a1e1a6551fbf0a1e9ebeebc4a4eee5e356372`），**未上机**。
> b425 修 b424 的 3K 黑屏（RS 在 InitDisplay 前拿到 1080×1728）并加入主题/开机动画
> 构建逻辑（华为素材不在本包，需自备 donor）。

## 0. 承重 Bug / 绕过（**不要修**，详见 `docs/FIVE_BUGS.md`）

> ⚠️ **这些看起来像 bug，但都是当前“能亮屏 / 有桌面”的承重条件。不要尝试修补、
> 不要恢复“正统实现”、不要清数据；连锁反应可能导致系统无法亮屏 / 黑屏 / 卡死。**

| # | 现状 | 不要做什么 | 修了的后果 |
|---|---|---|---|
| 1 | OOBE / guide 禁用（HAP `.disabled` + `bm uninstall`） | 不要“修 OOBE”/恢复 guide | 看门狗循环（kill #1..#20）、灰色 OOBE 页闪退/半过渡卡死；`finishOobe` 竞态 → 无图标 |
| 2 | fake DataShare（空 helper / 快失败） | 不要切真 DataShare | WMS orientation 查询死循环 → `SetRoot=0` 黑屏；`15700010` 风暴 |
| 3 | 锁屏禁用（`.disabled` 变体） | 不要恢复锁屏 / 凭据锁屏 | 无 TEE/凭据 → 黑锁 / 无法解锁的密码页 |
| 4 | **发布只有 1080p**（1080×1728，259 dpi，bilinear→1880×3008） | 不要把默认改成 1.5K/3K | 1.5K 文字/缩放异常；3K 慢 / 黑屏 |
| 5 | theme/wallpaper 的 `/data` 种子 + `/sys_prod/resource` | 不要清 `/data/service/el1/public/themes`；不要把 `theme_cfg.json` 键写成 `theme`/`icon_id`；不要删 `/sys_prod/resource` | `wallpaperDefaultDir fail=24` → 黑；themeId 空；黑屏 |

> 环境缺失（不是 bug）：`/system/bin/tr`、`/system/bin/getprop` 不存在，相关 dump 为空不代表状态为空。

## 1. 已完成

| 项 | 证据/说明 |
|---|---|
| DSU 启动链 | **不在本包**（DSU 引导不允许开源）。自备的 PID1 `dsu_init_kpad` 检测 DSU、挂 userdata、起 binder/dev、按序加载 gz/GPU/触摸/外设模块后 exec donor `init.ohos --second-stage` |
| 参数服务 | `paramd` 提供参数 socket、BootEvent、watcher、服务启动、日志镜像；b425 增加 `bootanim_tick()`（等 composer VDI + render_service 后再启动 bootanimation，6 s 超时 kill，`no_bootanim` 可关）与 `composer-stats.log` 镜像 |
| composer VDI | 直连 MTK legacy KMS 客户端合成；PAGE_FLIP、缩放、LCD 背光、黑帧保护（b403）、v1.4/v1.5 导出；**b425：getter 前 `display_probe_from_query`（回退 1880×3008）、client≠panel 强制缩放、native 黑帧仅 snb==0 / 60 帧兜底、`composer-stats.log`、几何日志** |
| Renderer | `render_wrap` 运行 donor renderer；`gpumapfix` 解决 DMA 导入 mmap SIGBUS；`segv_guard` 捕获崩溃现场 |
| Mesa 26.1 | softpipe 作为系统默认；`patch_mesa_lost.py` 修 donor libEGL 加载 |
| Mesa 26.3 | Panfrost/kbase+softpipe 构建成功；`egl_probe` 在宿主同内核上以 Panfrost/GLES3.1 通过；`install_mesa_panfrost.sh` 双栈布局 + 哈希断言 |
| GPU 门控 | `paramd` 运行 `egl_probe`（26.3），要求 `(Panfrost)` + `RESULT egl=PASS`，否则回退 26.1（b420） |
| 触摸 | `input_compat`（ABS 轴清理 + 重开/合成）+ `iohook` errno 修复（b416）；b422 合成 `ID_INPUT`/`ID_INPUT_TOUCHSCREEN` udev 标签 + `libinput_path_add_device` 日志 + `libevdev_get_abs_info` 落盘 |
| 锁屏 | `patch_b416_screenlock.py`：disabled-lock + 无密码滑动解锁；**承重绕过：不要恢复锁屏**（`docs/FIVE_BUGS.md` §3） |
| 亮度 | VDI 写 `/sys/class/leds/lcd-backlight`（逻辑 65535）；paramd 每秒采样背光变化；b422 开机写 `settings.display.auto_screen_brightness=0`（`auto_brightness_on` 可关该策略） |
| 分辨率 | **本 OSS 发布版唯一默认：1080p（1080×1728，259 dpi，bilinear 上采样到 1880×3008）**。1.5K（345 dpi）/3K native（450 dpi）变体仍在镜像里作**实验性**开关，但**已知有问题、不发布、不推荐**（1.5K 文字/缩放；3K 慢/黑屏）；`display_rotation_fixed` 三种模式都生效；**不要改默认**（`docs/FIVE_BUGS.md` §4） |
| 主题 / 开机动画 | b425：镜像需要自备 donor 的 `sys_prod/media/themes` 与 `bootanimation`（华为素材不在本包）；init 不再 t=22 自动启动动画，由 `paramd` 在 composer 加载后启动。**运行数据承重**：theme_cfg 键 `ohos.application.themeId`+`const.product.software.version`、`/data/service/el1/public/themes` 不能删、`/sys_prod/resource` 必须存在（见 `docs/FIVE_BUGS.md` §5） |
| OOBE | b422：`libsettings` 查询入口对 4 个 OOBE key 直接返回 `"1"`；b423：cave 出口改 PC-relative `b`；b425 快照里 `bm disable com.huawei.hmos.hwstartupguide` 兜底。**当前验证方案是禁用 guide HAP（`.disabled` + `bm uninstall`）；承重绕过，不要修 OOBE、不要恢复 guide（`docs/FIVE_BUGS.md` §1）** |
| 桌面/安装 | `kpad_install_desktop.sh`、DataShare/OOBE 补丁、账号 bootstrap、compat 层（部分未随本仓库导出） |
| USB/ADB | b422：PID1 先 `access()` `usb-adb.sh` 再要求 opt-in；镜像放安全 stub，默认不暴露 ADB |

## 2. 上机状态

- **b419**：在机上黑屏。根因：
  1. `/dev/mali0` 被建为 11:27（`(10<<8)|283` 的 dev_t 编码 bug），`egl_probe`
     open 失败（ENXIO）；kbase 实际已加载；
  2. 26.3 放顶层，probe 失败后 renderer 走 26.3 softpipe 的 OHOS 窗口路径，SIGSEGV；
  3. probe 只看退出码会把 kms_swrast 的"假 GPU"判为通过。
- **b420/b421**：修复上述问题（双栈、门控、`makedev(10,283)`），**已构建，未上机**。
  因此"显示/GPU 可用"目前是构建 + 离屏 EGL 验证层面的结论，窗口路径与 3K 仍需
  上机确认。
- **b422**：按 b421 实测修 4 项（3K 默认、触摸 udev 标签、默认关自动亮度、OOBE
  4-key），另加 usb-adb stub；**已构建/发布，未上机**。b421 实测确认 GPU 已走
  Panfrost（`gpu mode=mesa26.3-panfrost`、`using Panfrost on mali_kbase`），
  但渲染仍是 1080p 上采样，b422 恢复 3K。
- **b423**：修 b422 的 OOBE cave 出口（`br x17` 绝对跳转 → PC-relative `b`），
  修掉 SceneBoard/location `si_addr=0xf540` 的启动黑屏；**已发布，未上机**。
- **b424**：Wi-Fi/BT/相机闭包 + 卷键诊断；真机仍黑屏，日志
  `GetScreenActiveMode: screen[0] pixel[1080 * 1728]` → 根因是 composer getter
  在 `InitDisplay` 前回答 1080×1728（见 `docs/DISPLAY.md` §0）。
- **b425**：修上述根因（`display_probe_from_query` + 强制缩放兜底）、native 黑帧策略、
  `composer-stats.log`、主题/开机动画；**已构建/发布，未上机**。b425 报告：
  `B425_NATIVE_PRESENT_BLACKGUARD.md`。
- **2027-01-01 OSS 默认**：**只发布 1080p**（1080×1728，259 dpi，bilinear→1880×3008）。
  1.5K/3K 已知有问题（1.5K 文字/缩放；3K 慢/黑屏；b425 3K 实测 80–129 ms/frame），
  仅保留实验开关，不再作为默认/推荐。

## 3. 待办

### GPU / 显示
- [ ] **上机验证默认 1080p（唯一发布模式）**：`GetScreenActiveMode: screen[0] pixel[1880 * 3008]`
  （面板）、`GetDisplayCapability render=1080x1728`、`display probe (query, b425)`；
  `composer-stats.log` 持续 `ev=present`、`snb` 非 0、`scaled=1`（1080p 上采样到面板）；
  字体/SceneBoard 1080p 适配。**不要为了“更清晰”把默认改成 1.5K/3K**。
- [ ] 验证 26.3 Panfrost 的 **OHOS 窗口路径**（render_service 出图）与 1080p 下性能；
  目前只证明了离屏 EGL。
- [ ] 26.3 softpipe 窗口 SIGSEGV 未修（当前靠"不默认使用"规避）。
- [ ] **3K/1.5K 仅实验、不发布**：3K 慢（b425 实测 80–129 ms/frame）、1.5K 文字/缩放
  异常；可选开关仍在（`display_mode`），但**不要改默认、不要在发布说明里推荐**。
- [ ] b425 遗留（仅实验模式相关）：`3k`、`1.5k+` 别名两端不一致 / `VDI_BUILD`
  仍 b403；native 分支是否 bind `.native.xml`（system 基准缺 rotationPolicy）待确认。
  VDI 缺省 1080p 与 OSS 默认一致；PID1/镜像缺省不再是 native。
- [ ] 主题/开机动画：按 `docs/FIVE_BUGS.md` §5 核对 `/data/service/el1/public/themes`
  结构、`theme_cfg.json` 键、`/sys_prod/resource`、`wallpaperDefaultDir fail=0`；
  **不要清 themes、不要改 theme_cfg 键名**；`bootanim:` 日志等 composer 后启动。
- [ ] 亮度：b422 已默认关自动亮度；待上机看 `bright: backlight X -> Y` 序列是否
  仍有写入抖动；平滑/迟滞（Hysteresis）未做。
- [ ] 黑帧保护/缩放阈值在不同版本上重新标定。
- [ ] 120 Hz / 动态刷新率未使用（当前 60 Hz）。

### 触摸
- [ ] b422 的 udev 标签（`libinput_path_add_device`/`udev_device_get_property_value`）
  待上机验证：`b422 udev-tags dev=/dev/input/event2 … TOUCHSCREEN=1` +
  `libinput_path_add_device … -> device`；以及 `touch-raw` 事件计数。
- [ ] 触摸笔/多点触控、手势、旋转坐标映射验证。
- [ ] 触摸固件/KO 为用户自备，不同 OTA 版本需重新确认路径与依赖。

### OOBE / 桌面 / 账号
- [ ] **不要修 OOBE / 不要恢复 guide**（承重绕过，`docs/FIVE_BUGS.md` §1）：当前验证方案是
  guide HAP `.disabled` + 安装期 `bm uninstall`；只核对 `guide killed=0`、无
  `.hwstartupguide` 进程、无 `start/finish oobe`。恢复 guide 会回到 7 s 循环/卡死。
- [ ] **不要修 DataShare / 不要切真 DataShare**（承重绕过，`docs/FIVE_BUGS.md` §2）：
  fake helper（快失败/空 proxy）是保持 WMS 不阻塞、`SetRoot` 能发布的前提；真 DataShare
  会导致 WMS orientation 查询死循环 → `SetRoot=0` 黑屏。
- [ ] 账号激活、BMS/安装、codesign/install permissive 等链（部分未导出）需继续。
- [ ] HUKS/TEE：本仓库不含 HUKS 实现；不伪造 TEE/密钥/attestation。**锁屏保持
  disabled-lock（`.disabled` 变体 + `screenlock_state=false`）；不要恢复锁屏/凭据锁屏**
  （`docs/FIVE_BUGS.md` §3）。
- [ ] DataShare 快失败、设置/主题等（b399–b418 补丁已导出，状态见各自报告）。

### 构建/开源
- [ ] DSU 引导/令牌桥已按许可要求移除；若需完整构建，自备 `dsu_init_kpad.c` 与 DSU 头/桥，并补齐 `compat/op13compat` 的缺口。
- [ ] 把构建脚本中的硬编码路径参数化；提供从本仓库映射回 `kpad-port` 的脚本。
- [ ] 补充 Mesa 26.3 构建的 host 工具/sysroot 说明或可复现构建容器。
- [ ] 上机日志与 CI 校验（当前只有静态 check）。

## 4. 不在本快照范围内的组件

DSU 引导/令牌桥（不允许开源，已移除）、账号 bootstrap、codesign/install permissive、
atoken、HUKS soft、appspawn wrapper、桌面安装器依赖的若干模块等未导出
（详见 `OSS_FILELIST.md` 的"未导出"）。
`build/build_image_only.sh` 仍引用它们，直接运行会缺文件。
b425 追加：donor 的 `sys_prod/media/themes` 三件素材与 `bootanimation`、
`patch_b425_bootanim_theme.py` 未导出（华为素材，使用自备 donor）；
`build_image_only.sh` 的 b425 主题/动画段会缺脚本/素材，需要自备或删段。
