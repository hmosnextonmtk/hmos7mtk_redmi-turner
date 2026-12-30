# 显示链：composer VDI / DRM / 背光

设备：Redmi K Pad，MT6991，LCD 1880×3008，450 dpi，Android GKI 6.6.118。
内核只提供 **legacy DRM**：没有 atomic properties、没有 fbdev；`/sys/class/backlight`
为空，背光节点是 `/sys/class/leds/lcd-backlight`。

## 1. 为什么替换 donor 的 VDI / HDI

- donor（Kirin9000s）的 `libdisplay_composer_vdi_impl.z.so` 直接访问麒麟显示硬件，
  在 MTK DRM 上无法工作。
- `libdisplay_composer_hdi_impl_1.5.z.so` 在 HarmonyOS 7 中受 Clang CFI 校验；
  早期 `hdi_shim.c` 用"向 donor 要真实对象、再替换 vtable 槽位"的办法绕过 CFI，
  以抓取调用序列；最终方案是直接替换 VDI（`composer_vdi.c`）。

## 2. `composer_vdi.c` 做了什么

1. **扁平 C 导出**：v1.0 的 40 个符号 + v1.4/v1.5 的 8 个
   （`GetDisplayClientTargetProperty`、`SetClientBufferCacheCount`、
   `GetPanelPowerStatus`、`GetDisplayConnectionType`、`SetDisplayColorGamut`、
   `GetDisplayVCPFeature`、`SetDisplayVCPFeature`、`GetLayerColor`），
   共 48 个 `T` 符号；`build_vdi.sh` 会断言。
2. **连接器/CRTC 选择**：扫描 `/dev/dri/card0`，按 DSI > eDP > LVDS > DP 选内置面板；
   按 encoder 的 `possible_crtcs` 选 CRTC；记录所有 mode。DSI-1 首选 1880×3008。
3. **合成方式**：客户端合成。render_service 把整帧画进 client target buffer；
   VDI 导入为 DRM framebuffer（dma-buf），通过 `DRM_IOCTL_MODE_SETCRTC` 首次显示，
   之后用 `DRM_IOCTL_MODE_PAGE_FLIP` + 事件等待（避免重复 modeset 让 DSI 面板闪）。
   驱动不支持 PAGE_FLIP 时自动回退 SETCRTC。
4. **b394 缩放**：render 分辨率可以是 1080×1728（259 dpi）、1440×2304（345 dpi）
   或 1880×3008（450 dpi，native）；VDI 用 DMA-HEAP 分配 scanout buffer 并
   nearest/bilinear 放大到面板。选择由 `/system/etc/kpad_display_mode` 或
   `/data/service/el1/public/kpad/display_mode`（`1080p` / `1.5k` / `native`）
   决定，PID1 用 bind mount 把对应的 `display_manager_config.*.xml` 覆盖到两处
   配置上并保持相同 vp 大小。**b422 默认 `native`（3K，`scale_enabled=0`）**；
   1080p 时真正 bind 259 dpi 变体。`display_rotation_fixed` 三种模式都生效。
5. **背光**：优先 `/sys/class/leds/lcd-backlight`（实测节点，max=4095），
   其次 `/sys/class/backlight/*`；逻辑量程 65535
   （`/system/etc/harmony-dsu/backlight-logical-max`）。读回当前值作为
   `GetDisplayBacklight` 初值。
6. **黑帧保护（b403）**：`PRESENT skip-black` 保留上一帧 good buffer，
   可用 `allow_black_frame` / `black_frame_permille` 调参；默认开启。
7. **PAGE_FLIP 事件超时回退**：日志 `PAGE_FLIP event timeout` 时走 SETCRTC。
8. **诊断**：启动时打印 VDI build id（`b403-blackguard`）、连接器/mode/CRTC、
   `rendermode`、`PRESENT`、`PRESENT scale` 等行，写到 `/dev/kmsg`（HiLog 可读）。

## 3. 探针与诊断

- `display/drm/drm_probe.c`：只读枚举 KMS、连接器、属性、背光/leds sysfs；
  不获取 DRM master、不做 modeset。由 paramd 在启动后运行并落盘
  `/data/harmony-logs/drm-probe.log`。
- `display/composer/build_vdi.sh` 构建时断言导出符号与关键日志字符串存在，
  防止误用旧实现。

## 4. 构建

```bash
# 需要 musl-gcc；-nostartfiles 保证 NEEDED 只有 libc.so、无 glibc 符号版本
bash display/composer/build_vdi.sh   # 输出 libdisplay_composer_vdi_impl_new.z.so
# 安装到 stage_new/{vendor,system/hm_roots/vendor}/lib64/
```

`composer_vdi.cpp` 是早期的 C++ 实现（保留作历史参考，当前不参与构建）；
`hdi_shim.c` 是 CFI 兼容原型。

## 5. 已知限制

- 只有 legacy KMS，无法用 atomic plane/CRTC 做硬件分层，所有内容走客户端合成。
- 仅 60 Hz；面板支持 120/90/60 但本链未使用。
- 26.3 Panfrost 的 OHOS 窗口路径仍待上机验证；失败时自动回退 26.1 softpipe。
- 黑帧保护/缩放阈值是经验值，不同版本应重新验证。
