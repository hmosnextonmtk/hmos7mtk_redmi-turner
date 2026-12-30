# 输入、锁屏与 bootevent

## 1. 触摸：`input_compat.c`

**问题**：切到 HarmonyOS 后，donor 的 libinput/libevdev 能打开 `/dev/input/event*`，
但 `libevdev_new_from_fd()` 失败，MMI（multimodalinput）看不到触摸设备。根因有两条：

1. 触摸设备（NVTCapacitiveTouchScreen）有若干 optional ABS 轴 `min==max==0`，
   libinput 判为 "kernel bug: min == max"，整个设备被丢弃；
2. 之前 `libiohook` 把失败 ioctl 的 errno 改成 EPERM，掩盖了真实错误（见 §2）。

**做法**（只在 `comm == multimodalinput` 时生效）：

- 拦截 `libevdev_new_from_fd`（`dlopen("libevdev.z.so")` + dlsym，因为 MMI 以
  `RTLD_LOCAL` 加载 libevdev，`RTLD_NEXT` 看不到）；
- 正常路径：用 `EVIOCGBIT(EV_ABS)`/`EVIOCGABS` 枚举该设备，禁用"min==max==0
  且非必需"的 ABS 轴；必需轴（`ABS_X/ABS_Y/ABS_MT_POSITION_X/Y`、
  `ABS_MT_SLOT`、`ABS_MT_TRACKING_ID`、`ABS_MT_TOOL_TYPE`）保留；
  补 `INPUT_PROP_DIRECT` 与内存中的 `ABS_X/ABS_Y/BTN_TOUCH`；
- 失败恢复：A) 自己 `open()` 同一节点重开并 `dup2` 接管；B) 仍失败则按 sysfs
  描述合成一个 libevdev 设备（name/phys/id/properties + NVT ABS 表），接上真实 fd，
  让 `libevdev_next_event()` 解析真实 MT 事件。合成路径用 guest 的
  `libevdev.z.so` 做过离线验证；
- opt-out：`/data/service/el1/public/kpad/no_input_compat`；
- 日志：`/data/harmony-logs/input_compat.log`（ABS 表、`rc`、合成/重开结果）。

**b422：libinput udev 标签（b421 无触摸的根因）**——MMI 自带的 udev 垫片
`ReadUeventFile()` 只读 eventN 自己的 `uevent`（只有 `MAJOR/MINOR/DEVNAME`），而
`CheckInputProperties()` 需要只在父 input 设备 `inputN/uevent` 里才有的
`EV/ABS/KEY/REL/PROP` 键来算 `ID_INPUT` / `ID_INPUT_TOUCHSCREEN`；标签为 0 时
libinput 打印 `not tagged as supported input device` 并把设备丢掉（MMI 已 open、
libevdev 也成功，但设备列表为空）。b422 在 `input_compat.c` 中：

- 拦截 `udev_device_get_property_value`：真实值优先；返回 NULL 且查 `ID_INPUT*`
  时，按该节点真实 evdev 能力（`EVIOCGBIT`/`EVIOCGPROP`）用 MMI 同一套规则合成
  标签；触摸屏得到 `ID_INPUT=1` + `ID_INPUT_TOUCHSCREEN=1`；
- 拦截 `libinput_path_add_device`：记录
  `b422 libinput_path_add_device path=/dev/input/eventN -> device|NULL errno=N`；
- `sanitize_device` 用 `libevdev_get_abs_info` 落盘 ABS 范围；
- `paramd` 增加 `touch-raw`（只读打开 `*TouchScreen*` 事件节点，有事件才每 2 秒
  打印计数与 MT 范围），用于区分"内核无事件"与"libinput 丢弃"。

判读链：`touch-raw` 无输出 → 内核/驱动；有输出且
`b422 udev-tags … TOUCHSCREEN=1` + `libinput_path_add_device … -> device` →
libinput 已接收；仍 `-> NULL` → 看 `b422 udev-prop ID_INPUT*=` 行与 installer 的
touch 能力段。

## 2. `iohook.c`

- 拦截 `ioctl()`：对华为私有 binder ioctl `0xc008621e` 直接返回 0（stock Android
  内核返回 EINVAL，donor 的 DBinderConnector 会因此让 `sa_main` 退出）；
- 其余 ioctl 转 `syscall(SYS_ioctl, ...)`；**b416 修**：musl 的 `syscall()` 失败时
  返回 -1 并设置 errno，旧代码 `errno = -r` 把它改成 1（EPERM），导致 libevdev
  的 `-errno` 永远是 `-1`。现在保留真实 errno。

## 3. `segv_guard.c`

renderer 半初始化后会在 `RSUniRenderThread` 上 SIGSEGV；OHOS musl 的 sigchain 会把
信号重新抛出，日志在崩溃行截断。本库放在 renderer `LD_PRELOAD` 最前：

- 直接以 raw `rt_sigaction` 安装 SIGSEGV/SIGBUS/SIGABRT（**不**拦截 `sigaction()`、
  不装 SIGILL，避免破坏 libcrypto 的 CPU 特性探测）；
- 报告信号、si_code、si_addr、PC/LR/SP/FP、通用寄存器、相关 `/proc/self/maps`
  行与 FP 回溯（用 `process_vm_readv` 读取，避免嵌套 fault）；
- 写 `/data/harmony-logs/render-crash.log`（回退 `render-direct.log`、`/dev/kmsg`、
  fd 2），然后以 195 退出。

## 4. `gpumapfix.c`

MTK mediatek-drm 导入的 GEM 对象在 `mmap` 时没有 CPU cookie（
`mtk_gem_prime_import_sg_table` 留空），kms_swrast 映射后写入会 `SIGBUS`。
本库记录 `drmPrimeFDToHandle()` 导入的 dma-buf fd，在
`DRM_IOCTL_MODE_MAP_DUMB` + `mmap` 时改为直接 mmap 原始 dma-buf fd；并被动跟踪
OHOS native-window 的 `CreateNativeWindowFromSurface`、`RequestBuffer`、
`FlushBuffer`、`CancelBuffer`、`eglSwapBuffers` 等调用（只观察转发）。
仅 render_service 预加载。

## 5. 锁屏：`patch_b416_screenlock.py`

b415 把 `screenlock_state.xml` 的 user 0/100 写回 `false` 后锁屏出现。
`patch_b416_screenlock.py` 对 donor `module/libscreenlock.z.so` 的两个隐藏 NAPI
布尔点打补丁（按文件偏移，**不包含原始库**）：

- `NAPI_IsScreenLockDisabled`：真实 proxy 成功（status `0x04a40000`）后返回 true；
- `NAPI_IsSecureMode`：异步完成存 false。

结果：锁屏显示、滑动解锁走"无密码 disabled-lock UI"。**不做 PIN/软件 HUKS**；
`screenlock_disabled` 回退保留。补丁脚本内含对目标二进制的偏移/校验，需自备
donor `libscreenlock.z.so`。

## 6. bootevent

- `init/init.cfg` 新增 service `kpad_boot_events`，`boot` job 里
  `start kpad_boot_events`，注册 10 个 bootevent：
  `hdf_devmgr.ready`、`appspawn.started`、`renderservice.ready`、
  `bms.main.bundles.ready`、`appfwk.ready`、`account.ready`、`wms.ready`、
  `lockscreen.ready`、`launcher.ready`、`bootanimation.ready`。
- `init/scripts/kpad_boot_events.sh` 写 `bootevents_started` 标记后常驻；
  `paramd` 负责在对应阶段 `SetParameter` 写 BootEvent 值。
- `kpad_boot_logs.sh`/`kpad_after_activation.sh`/`kpad_prepare_scene_data.sh` 是
  运行时采集与桌面准备脚本（installer 的辅助）。
