# display/ — composer VDI、DRM 探针、renderer wrapper、Mesa 与 GPU 探针

| 路径 | 说明 |
|---|---|
| `composer/composer_vdi.c` | 当前 VDI 实现（`libdisplay_composer_vdi_impl.z.so`）：MTK legacy KMS 客户端合成、PAGE_FLIP、缩放、LCD 背光、黑帧保护、v1.4/v1.5 导出；**b425：`display_probe_from_query`（3K 根因修复）、client≠panel 强制缩放、native 黑帧策略、`composer-stats.log`** |
| `composer/composer_vdi.cpp` | 早期 C++ 实现（历史，当前不构建；getter fallback 1880×3008） |
| `composer/hdi_shim.c` | 早期 CFI 兼容 HDI shim（历史/调试；硬编码 1880×3008，1080p 不适用） |
| `composer/build_vdi.sh` | 构建 VDI（musl、`-nostartfiles`、符号断言 + b425 probe/blackguard/stats 断言） |
| `composer/inc/**` | 构建所需 UAPI 头（17 个，Linux/DRM 上游） |
| `drm/drm_probe.c` | 只读 KMS/背光枚举探针（`/system/bin/drm_probe`） |
| `drm/drm_console.c` | DRM 控制台/测试工具 |
| `drm/drm_scanout.c`、`drm_scanout_atomic.c` | scanout 试验工具（legacy/atomic；本内核只有 legacy） |
| `drm/splash.c` | 启动画面（静态画到 fb/DRM） |
| `renderwrap/render_wrap.c` | renderer 包装器：exec donor `render_service.real` |
| `mesa/install_mesa26.sh` | 安装 Mesa 26.1 softpipe 到 `/system/lib64` |
| `mesa/install_mesa_panfrost.sh` | b420 双栈布局 + 26.3 隔离 + egl_probe |
| `mesa/patch_mesa_lost.py` | 修 donor libEGL/GLES 包装器指向 Mesa |
| `mesa/build_mesa_panfrost.sh`、`cross.ini` | Mesa 26.3 OHOS-musl 交叉构建（需自备 sysroot/host 工具） |
| `mesa/SOURCE.md` | Mesa 26.1 prebuilt 的来源与哈希说明 |
| `gpuprobe/egl_probe.c` | EGL/GLES 离屏探针（MIT） |
| `gpuprobe/kbase_probe.c` | kbase UAPI 握手探针（MIT） |
| `gpuprobe/gpu_probe.c` | 更早的 GPU 探针 |
| `gpuprobe/build_probes.sh` | 探针构建脚本 |

> **本 OSS 只发布 1080p**（1080×1728，259 dpi，bilinear 上采样到 1880×3008；默认且唯一支持）。
> 1.5K / 3K native 已知有问题（1.5K 文字/缩放；3K 慢/黑屏），仅作为实验性开关保留，
> 不发布、不推荐、不要作为默认（`docs/FIVE_BUGS.md` §4）。
>
> 3K 背景（仅实验/存档）：b425 起 `GetDisplayCapability`/`GetDisplaySupportedModes`
> 在回答前先探测 DRM 面板；旧 VDI 会在 `InitDisplay` 前返回 1080×1728，导致 RS
> 建成 1080×1728 而 native 不缩放 → 黑屏。探针修复保留，但 3K 仍慢，因此不发布。
> 详见 `docs/DISPLAY.md` §0。

详见 `docs/DISPLAY.md`、`docs/GPU.md`。

## 构建速查

```bash
bash tools/composer/build_vdi.sh
aarch64-linux-gnu-gcc -O2 -static -o tools/drm_probe tools/drm_probe.c
musl-gcc -O2 -Wall -Wextra -o tools/gpuprobe/egl_probe tools/gpuprobe/egl_probe.c -ldl
musl-gcc -O2 -static -o tools/gpuprobe/kbase_probe tools/gpuprobe/kbase_probe.c
musl-gcc -O2 -static -o tools/renderwrap/render_wrap tools/renderwrap/render_wrap.c
```

Mesa 26.1/26.3 二进制不随仓库提供，见 `third_party/mesa/SOURCE.md`。
