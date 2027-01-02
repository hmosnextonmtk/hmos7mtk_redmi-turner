# 显示链：composer VDI / DRM / 背光（快照 b425）

设备：Redmi K Pad，MT6991，LCD 1880×3008，450 dpi，Android GKI 6.6.118。
内核只提供 **legacy DRM**：没有 atomic properties、没有 fbdev；`/sys/class/backlight`
为空，背光节点是 `/sys/class/leds/lcd-backlight`。

## 0. 显示默认与 3K 背景（**本 OSS 只发布 1080p**）

> **本 OSS 仓库的默认 / 唯一发布分辨率是 1080p（1080×1728，259 dpi，bilinear 上采样到
> 1880×3008）。1.5K（1440×2304/345 dpi）与 3K native（1880×3008/450 dpi）已知有问题
> （1.5K 文字/缩放；3K 慢/黑屏），仅作为实验性开关保留，不发布、不推荐、不要作为默认。**
> 见 `docs/FIVE_BUGS.md` §4。构建脚本 `build/build_image_only.sh` 已把
> `/system/etc/kpad_display_mode` 默认写为 `1080p`（`oss1080` 断言）。
>
> 以下 3K 根因与 b425 修复是**历史/实验参考**（3K 不发布）：b425 的
> `display_probe_from_query` 修复了“旧 VDI 在 `InitDisplay` 前回答 1080×1728 → native
> 不缩放 → 黑屏”；但 3K 仍慢（实测 80–129 ms/frame），所以不发布。若使用旧版/不完整
> VDI 又切到 native，仍会黑屏。

根因（b424 真机日志 `GetScreenActiveMode: screen[0] pixel[1080 * 1728]`）：

1. HDI host 在第一次 `InitDisplay`/present **之前**就调用
   `GetDisplayCapability`/`GetDisplaySupportedModes`；
2. 旧 VDI（≤b422）此时还没 `find_display()`，`render_w/render_h` 为 0，
   getter 兜底回答 **1080×1728**；
3. render_service 据此建立 1080×1728 的 RSScreen/client buffer；
4. b422–b425 曾默认 `display_mode=native`（本 OSS 发布版已改回 1080p）：VDI 首次 present 才探测到
   `render=1880×3008`、`scale_enabled=0`，把 1080×1728 的 fb 原样
   `ADDFB2 + SETCRTC` 到 1880×3008 的 CRTC → **黑屏**（b394 之前的默认 1080p
   因有 CPU 上采样而掩盖了它）。

b425 的修复（`display/composer/composer_vdi.c`）：

- 新增 `display_probe_from_query()`：在 getter 入口拿 mutex 后先
  `ensure_card0()` + `find_display()` + `display_mode_probe()`；在
  `GetDisplayCapability`、`GetDisplaySupportedModes`、`GetDisplayConnectionType`
  三处调用；
- 探测失败**不再回退 1080×1728**，而是按本机面板 **1880×3008** 设 `panel_w/h`
  再跑 `display_mode_probe()`（DRM mode 本身就是 1880×3008）；
- 保险：`Commit` 中只要 client buffer 尺寸 ≠ 面板尺寸就一律走 scaler 放大
  （native 也一样），并打一次
  `PRESENT geometry: client %dx%d != panel %dx%d (mode=%s scale_enabled=%d) (b425)`；
- 日志 `display probe (query, b425): panel=%dx%d render=%dx%d mode=%s source=%s`。
  修复后 RS 拿到 `GetDisplayCapability render=1880x3008` /
  `GetScreenActiveMode: screen[0] pixel[1880 * 3008]`。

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
4. **b394/b425 缩放**：render 分辨率可以是 1080×1728（259 dpi）、1440×2304（345 dpi）
   或 1880×3008（450 dpi，native）；VDI 用 DMA-HEAP 分配 scanout buffer 并
   nearest/bilinear 放大到面板。选择由 `/system/etc/kpad_display_mode` 或
   `/data/service/el1/public/kpad/display_mode`（`1080p` / `1.5k` / `native`）
   决定，PID1 用 bind mount 把对应的 `display_manager_config.*.xml` 覆盖到两处
   配置上并保持相同 vp 大小。**本 OSS 发布版默认 `1080p`（1080×1728，`scale_enabled=1`，
   bilinear 上采样到 1880×3008；唯一发布/支持模式）**；1.5K/3K 仅实验开关，不发布。
   1080p 时 PID1 会 bind 259 dpi 变体。`display_rotation_fixed` 三种模式都生效。
   **b425 起 native 下若 client 尺寸≠panel 也会缩放**（见 §0）。
5. **背光**：优先 `/sys/class/leds/lcd-backlight`（实测节点，max=4095），
   其次 `/sys/class/backlight/*`；逻辑量程 65535
   （`/system/etc/harmony-dsu/backlight-logical-max`）。读回当前值作为
   `GetDisplayBacklight` 初值。
6. **黑帧保护**：`PRESENT skip-black` 保留上一帧 good buffer，
   可用 `allow_black_frame` / `black_frame_permille` 调参；默认开启。
   **b425：native 模式（`render==panel && scale_enabled==0`）只有 `snb==0`
   （纯黑）才允许 hold，`snb>0` 一律直接 present；连续 hold 达到 60 帧
   （`BLACK_FORCE_PRESENT`）强制 present；1080p/1.5k 的 permille 语义不变。**
7. **PAGE_FLIP 事件超时回退**：日志 `PAGE_FLIP event timeout` 时走 SETCRTC。
8. **诊断**：启动时打印 VDI build id（当前仍为 `b403-blackguard`，b425 的版本
   以 probe/blackguard/stats 字符串和构建断言区分）、连接器/mode/CRTC、
   `rendermode`、`PRESENT`、`PRESENT scale` 等行，写到 `/dev/kmsg`（HiLog 可读）。
9. **b425 `composer-stats.log`**：每个 present / skip-black 各写一行，至少每 2 s
   或每 32 次 present 写一条汇总；同时写
   `/data/harmony-logs/composer-stats.log`（kmsg 丢失也能判读）与
   `/metadata/gsi/dsu/logs/composer-stats.log`。字段含 `buf/scan/scaled/mode/
   render/panel/skips/blacks/snb` 等。

## 3. 探针与诊断

- `display/drm/drm_probe.c`：只读枚举 KMS、连接器、属性、背光/leds sysfs；
  不获取 DRM master、不做 modeset。由 paramd 在启动后运行并落盘
  `/data/harmony-logs/drm-probe.log`。
- `display/composer/build_vdi.sh` 构建时断言导出符号与关键日志字符串存在，
  防止误用旧实现。b425 起额外断言：`b425 ev=present`、`b425 ev=skip`、
  `composer-stats.log`、`display probe (query, b425)`、两条 native blackguard 日志、
  `PRESENT geometry`。
- `build/build_image_only.sh` 在安装 VDI 后再次 `strings` 断言同一组 b425 字符串，
  旧 VDI 会直接让构建失败。
- `tools/patch_renderer_screen_type.py` 只改 `RSScreenCapability::type` 分类分支，
  `HdiScreen::GetScreenCapability` 的尺寸查询保持不变（3K 数值来自 composer）。

## 4. 构建

```bash
# 需要 musl-gcc；-nostartfiles 保证 NEEDED 只有 libc.so、无 glibc 符号版本
bash display/composer/build_vdi.sh   # 输出 libdisplay_composer_vdi_impl_new.z.so
# 脚本会安装到 stage_new/{vendor,system/hm_roots/vendor}/lib64/ 并打印三份 sha256
```

`composer_vdi.cpp` 是早期的 C++ 实现（保留作历史参考，当前不参与构建；
其 getter fallback 直接是 1880×3008）；`hdi_shim.c` 是 CFI 兼容原型
（硬编码 1880×3008，1080p 模式不适用）。

## 5. 已知限制 / 待修

- 只有 legacy KMS，无法用 atomic plane/CRTC 做硬件分层，所有内容走客户端合成。
- 仅 60 Hz；面板支持 120/90/60 但本链未使用。
- 26.3 Panfrost 的 OHOS 窗口路径仍待上机验证；失败时自动回退 26.1 softpipe。
  3K 下 softpipe 的 `RenderFrame` 可能需 9–21 s（paramd 注释），性能取决于
  Panfrost 是否接管，**需上机实测**。
- 黑帧保护/缩放阈值是经验值，不同版本应重新验证。
- **模式别名两端不一致（b425 遗留）**：VDI 认 `1.5k+` 但不认 `3k`；PID1 认
  `3k` 但不认 `1.5k+`。本包不含 PID1。建议统一为
  `native|3k|1880|off`、`1.5k|15k|1440|qhd|1.5k+`、`1080p|1080|fhd`。
- **VDI 缺省为 1080p**（`KPAD_DEFAULT_MODE "1080p"`），与 OSS 默认一致；
  b425 PID1 的编译缺省仍是 `native`，但它优先读 `/system/etc/kpad_display_mode`
  （本 OSS 构建写 `1080p`），因此以文件为准。若该文件缺失，PID1 会回落到 native →
  3K（慢/黑风险），**不要删该文件**。
- 切换 1080p/1.5k 需要 PID1 把 `display_manager_config.{1080,15k}.xml` bind 到
  `/system` 与 `/sys_prod` 两处；本包不含 PID1，若只改 `display_mode` 不实现该
  bind，密度仍是 450 dpi（只有 native 完全正确）。
- 主题/开机动画：本包不含 donor 的 `sys_prod/media/themes` 与 `bootanimation` 素材；
  使用自备 donor。b425 的 `patch_b425_bootanim_theme.py` 未随包导出。
- 3K native（**仅实验，不发布**）的 `PRESENT scale` 是否消失、字体/SceneBoard 适配仍需上机确认；
  1.5K 的文字/缩放问题仍未解决。
