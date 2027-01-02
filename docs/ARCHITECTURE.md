# 架构与启动链

本文描述本仓库所涉及的组件如何把 HarmonyOS 7 用户空间跑在 Redmi K Pad（MT6991）
的 Android DSU 上，以及"显示/GPU"链的每一层在哪里。

## 1. 总体思路

- **不改实体启动链**：保留小米 bootloader / 内核（GKI 6.6.118）/ Android 一阶段。
- **用 DSU 承载 HarmonyOS 7 用户空间**：把 donor 的 `system` 等做成 `system_gsi`
  映射，由 Android DSU 机制启动。
- **用户态打补丁**：donor 面向麒麟的库在 MTK 硬件上不适用，用 LD_PRELOAD、VDI
  替换、配置与参数服务兼容层逐项替换/修正，而不是改内核。
- **硬件驱动复用 Android 侧**：GPU 用小米 kernel 的 `mali_kbase`（`/dev/mali0`），
  显示用 MTK legacy DRM（`/dev/dri/card0`），触摸用小米触摸内核模块。

## 2. 启动链

```
Android first-stage init
   └─ gsid / DSU mount（system_gsi + vendor_gsi + userdata_gsi …）
         │
         ▼
   /system/bin/init            ← 自备 DSU PID1 引导（dsu_init_kpad；不在本包）
   ├─ 校验：PID==1、/metadata/gsi/dsu/booted、system_gsi dm 名称、根设备号
   ├─ 保护实体挂载、挂 DSU /data、准备 /dev /tmp /log /binder
   ├─ 按依赖 finit_module 加载：
   │    gz_trusty_mod → gz_ipc_mod → gz_tz_system → tmem_ffa → mtk_sec_heap
   │    → GPU 闭包（mali_kbase_mt6991_r49 等）
   │    → 触摸（xiaomi_touch_turner、nt36536e_touch_turner）
   │    → 音频/相机/其它外设（用户自备 KO）
   ├─ 启动 mini-adbd（可选；默认关闭）
   └─ exec /system/bin/init.ohos.real --second-stage
         │
         ▼
   donor init.ohos（PID1 第二阶段）
   ├─ init.cfg（本仓库 init/init.cfg）：
   │    pre-init / init / post-fs / post-fs-data / boot
   │    boot job → start kpad_boot_events（注册 10 个 bootevent）
   ├─ 参数服务：本镜像用 paramd 代替 donor 参数服务
   ├─ samgr / foundation / access_token / appspawn / …
   └─ 服务：render_service、composer_host、SceneBoard、锁屏、launcher
         │
         ▼
   paramd（init/paramd/paramd.c）
   ├─ 监听 /dev/unix/socket/kpad_paramsv 与 /dev/unix/socket/paramservice
   ├─ 读写参数、转发 watcher、写 BootEvent
   ├─ 启动并守护 renderer（经 render_wrap → render_service.real）
   ├─ 启动 composer_host、gralloc 兼容设置
   ├─ GPU：运行 egl_probe（26.3 Panfrost 门控；失败回退 26.1）
   ├─ 触摸/亮度/显示模式等诊断
   └─ 桌面安装/账号门控（installer）
         │
         ▼
   显示：composer_host → VDI → DRM SETCRTC/PAGE_FLIP → DSI-1 LCD
   渲染：render_service → EGL/GLES → Mesa 26.1 (softpipe) / 26.3 (Panfrost)
                                       └─ /dev/mali0 (kbase)
```

## 3. 组件的角色

| 组件 | 文件 | 作用 |
|---|---|---|
| PID1 bridge | （已移除，不在本包）`dsu_init_kpad.c` | DSU 检测、userdata、binder/dev、内核模块加载、exec `init.ohos --second-stage`；b421 加入 gz/GPU/外设模块组与 `no_gpu`/`no_camera` 开关。**DSU 引导不允许开源，需自备** |
| init 配置 | `init/init.cfg` | donor init.cfg + 我们改动（`kpad_boot_events`、固定 fstab 名、去 watchdog）；语义 diff 见 `init/init.cfg.changes.md` |
| param 服务 | `init/paramd/paramd.c` | 参数/事件/服务启动/GPU 探针/日志镜像/桌面门控；b421 修 watcher；b422 加 touch-raw、亮度采样/自动亮度关闭、guide disable、OOBE 判定；b425 加 `bootanim_tick()`（等 composer+renderer）与 `composer-stats.log` 镜像 |
| init wrapper | `init/tokeninit/initwrap.c`、`tokendev.c` | 预建 `/dev/access_token_id` + 假 token 设备（donor init 早期需要） |
| sa_main wrapper | `compat/sawrap/sa_wrap.c` | 捕获 stderr、设置 preload 链后 exec `sa_main.real`，让 native 服务带上兼容层 |
| 兼容层 | `compat/op13compat/*` | 服务身份登记、token 兼容、appspawn/bm 兼容、桌面 token 生成（见 §5 来源） |
| renderer wrapper | `display/renderwrap/render_wrap.c` | 只 exec 原 donor `render_service.real`（保持 argv/env/fd） |
| composer VDI | `display/composer/composer_vdi.c` | 替换 donor VDI：DRM KMS 客户端合成、PAGE_FLIP、黑帧保护、背光、v1.4/1.5 导出；b425：getter 前 `display_probe_from_query`（3K 根因修复）、client≠panel 缩放兜底、native 黑帧策略、`composer-stats.log` |
| composer HDI shim | `display/composer/hdi_shim.c` | 早期 CFI 兼容方案：给 donor HDI 对象替换 vtable 槽位（保留作历史/调试） |
| DRM 探针 | `display/drm/drm_probe.c` | 只读枚举 KMS/背光/连接器，给 paramd 的 LCD 诊断 |
| GPU 探针 | `display/gpuprobe/egl_probe.c`、`kbase_probe.c` | kbase UAPI 握手；EGL/GLES 离屏三角形并打印 renderer；用于门控 Panfrost |
| 输入兼容 | `input/input_compat.c` | 拦截 `libevdev_new_from_fd`，处理 `min==max==0` 的 ABS 轴；重开/合成设备；b422 合成 `ID_INPUT*` udev 标签并记录 `libinput_path_add_device` |
| ioctl 修复 | `input/iohook.c` | 伪造华为私有 binder ioctl 成功；保留真实 errno（b416 修） |
| 崩溃捕获 | `input/segvguard/segv_guard.c` | renderer 的 SIGSEGV/SIGBUS/SIGABRT 现场（PC/LR/SP/FP、maps、FP 回溯） |
| GPU mmap 兼容 | `input/gpumapfix/gpumapfix.c` | 拦截 mmap/`drmPrimeFDToHandle`/drmIoctl，兼容 gralloc/DRM 导入并跟踪 native window |
| 锁屏补丁 | `input/screenlock/patch_b416_screenlock.py` | 对 donor `libscreenlock.z.so` 打 NAPI 布尔点（disabled-lock） |
| OOBE 补丁 | `patches/patch_b422_oobe_settings.py`、`patch_b423_oobe_cave_branch.py` | b422：`libsettings` 查询入口 4 个 OOBE key 返回 `"1"`（保留 0xefc0 旧 cave）；b423：cave 出口改 PC-relative `b`（修 `br x17` 绝对跳转导致的 SceneBoard `si_addr=0xf540` 黑屏） |
| 主题 / 开机动画 | 构建期（donor 素材，不在本包） | b425：需要自备 donor 的 `sys_prod/media/themes` 与 `bootanimation`；`paramd` 等 composer 加载后再启动动画 |

## 4. 显示与 GPU 的数据流

```
SceneBoard / app
   │  surface
   ▼
render_service (donor)
   │  EGL/GLES: Mesa
   │   ├─ softpipe (26.1, 顶层默认)      纯 CPU
   │   └─ panfrost (26.3, 隔离目录)       /dev/mali0 (kbase)
   ▼  client target buffer
composer_host (donor)
   │  dlsym VDI: InitDisplay / GetDisplayCapability / SetClientBuffer / Present …
   ▼
libdisplay_composer_vdi_impl.z.so（本仓库）
   │  DRM legacy ioctl: SETCRTC + PAGE_FLIP（首次 SETCRTC，后续 PAGE_FLIP）
   │  缩放：render 分辨率 → 面板 1880×3008
   │  黑帧保护：可选保留上一帧
   │  背光：/sys/class/leds/lcd-backlight（逻辑 65535）
   ▼
/dev/dri/card0（MTK legacy KMS）→ DSI-1 → LCD 1880×3008
```

### Mesa 双栈

- `/system/lib64/`：Mesa 26.1 softpipe（系统默认，任何渲染器都能加载）。
- `/system/lib64/kpad-mesa-26.3/`：Mesa 26.3（panfrost+softpipe），由 `paramd`
  在 `t≥40` 运行 `egl_probe`，只有日志同时出现 `(Panfrost)` 与 `RESULT egl=PASS`
  才让 renderer 使用；否则继续用 26.1。26.3 的 softpipe 在 OHOS 窗口路径会崩溃，
  因此不作为默认。
- 26.3 的 Panfrost 需要 `/dev/mali0` 正确（`makedev(10,283)`，b420 修）以及
  GPU 闭包（b417）与 `mali_csffw.bin` 固件（用户自备）。

## 5. compat/ 的来源与不完整性

`compat/op13compat/` 的命名（`op13compat`、`PJZ110`）和接口来自一加13（PJZ110）
鸿蒙7 移植项目的兼容层思路。项目所有者确认其**非 DSU 部分已取得再分发许可**，
随包保留并署名；**DSU 引导/令牌桥部分不允许开源，已移除**
（`samgr_dsu_token_bridge.cpp`、`dsu_app_registry.h`、`dsu_service_scope.h` 等）。

因此 `compat/op13compat/` 目前**不是完整可编译单元**：`op13compat_ops.h`、
`op13compat.c`、`desktop_client.c` 依赖已移除的 `dsu_service_scope.h`。
详见 `ATTRIBUTION.md` §3、`docs/PROVENANCE.md`。

## 6. 为什么是这些补丁

- donor 的 composer VDI 面向麒麟 DRM，MTK legacy KMS 没有 atomic/brightness 属性，
  因此整套显示输出必须替换（`composer_vdi.c`）。
- donor 的 GL 栈没有可用 rasterizer（没有 Vulkan ICD，gallium 无 llvmpipe/softpipe），
  必须换 Mesa（`install_mesa26.sh`）。
- donor libinput 对 `min==max==0` 的 optional ABS 轴判定设备无效，触摸必须兼容
  （`input_compat.c`）。
- donor 的 `libiohook` 把失败 ioctl 的 errno 吞成 EPERM，导致 libevdev 报 `-1`，
  b416 修复。
- donor 参数服务在 DSU 下不可用，`paramd` 必须自己实现参数 socket 与 BootEvent。
