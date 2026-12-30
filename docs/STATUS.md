# 状态与待办（快照 b422，2026-12-29）

> 本仓库快照为 **b422**。b422 已发布（raw 7,620,632,576；发布 sha256
> `771d1582d86776de8bc7420fc8f1c1c74618413c9ab63fead5bac9c2c0a228c9`），**未上机**。

## 1. 已完成

| 项 | 证据/说明 |
|---|---|
| DSU 启动链 | **不在本包**（DSU 引导不允许开源）。自备的 PID1 `dsu_init_kpad` 检测 DSU、挂 userdata、起 binder/dev、按序加载 gz/GPU/触摸/外设模块后 exec donor `init.ohos --second-stage` |
| 参数服务 | `paramd` 提供参数 socket、BootEvent、watcher（b421 修初始值语义）、服务启动、日志镜像 |
| composer VDI | 直连 MTK legacy KMS 客户端合成；PAGE_FLIP、缩放、LCD 背光、黑帧保护（b403）、v1.4/v1.5 导出 |
| Renderer | `render_wrap` 运行 donor renderer；`gpumapfix` 解决 DMA 导入 mmap SIGBUS；`segv_guard` 捕获崩溃现场 |
| Mesa 26.1 | softpipe 作为系统默认；`patch_mesa_lost.py` 修 donor libEGL 加载 |
| Mesa 26.3 | Panfrost/kbase+softpipe 构建成功；`egl_probe` 在宿主同内核上以 Panfrost/GLES3.1 通过；`install_mesa_panfrost.sh` 双栈布局 + 哈希断言 |
| GPU 门控 | `paramd` 运行 `egl_probe`（26.3），要求 `(Panfrost)` + `RESULT egl=PASS`，否则回退 26.1（b420） |
| 触摸 | `input_compat`（ABS 轴清理 + 重开/合成）+ `iohook` errno 修复（b416）；b422 合成 `ID_INPUT`/`ID_INPUT_TOUCHSCREEN` udev 标签 + `libinput_path_add_device` 日志 + `libevdev_get_abs_info` 落盘 |
| 锁屏 | `patch_b416_screenlock.py`：disabled-lock + 无密码滑动解锁 |
| 亮度 | VDI 写 `/sys/class/leds/lcd-backlight`（逻辑 65535）；paramd 每秒采样背光变化；b422 开机写 `settings.display.auto_screen_brightness=0`（`auto_brightness_on` 可关该策略） |
| 分辨率 | **b422 默认 3K native（1880×3008/450 dpi）**；1.5k/1080p 变体保留；`display_rotation_fixed` 三种模式都生效 |
| OOBE | b422：`libsettings` 查询入口（0xf538 → cave 0xefb4）对 4 个 OOBE key 直接返回 `"1"`，保留 0xefc0 旧 cave；`bm disable com.huawei.hmos.hwstartupguide` 兜底（guide killed≥8），paramd 回读 SCBOobeManager 判定行 |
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

## 3. 待办

### GPU / 显示
- [ ] 上机验证 b422：3K native 出图/性能、`PRESENT scale` 不应再出现、字体/SceneBoard
  适配；GPU 若失败仍应自动回 26.1。
- [ ] 验证 26.3 Panfrost 的 **OHOS 窗口路径**（render_service 出图）；目前只证明了
  离屏 EGL。
- [ ] 26.3 softpipe 窗口 SIGSEGV 未修（当前靠"不默认使用"规避）。
- [ ] 3K 原生（b422）：已改默认 `native`；待上机验证性能与 SceneBoard/字体适配。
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
- [ ] b422：OOBE 4-key 读路径（libsettings cave）与 hwstartupguide 兜底待上机确认；
  `oobe: SceneBoard/guide decision line` 应显示已完成/无 guide 重启。
- [ ] 未修：DataShare `Creator#2`（`isProxy_=false` → `CreateExtHelper`），b421 的
  `15700010=0`；OOBE 已不依赖它读取，留给后续。
- [ ] 账号激活、BMS/安装、codesign/install permissive 等链（部分未导出）需继续。
- [ ] HUKS/TEE：本仓库不含 HUKS 实现；不伪造 TEE/密钥/attestation。锁屏只做
  disabled-lock，不做 PIN/软件 HUKS。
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
