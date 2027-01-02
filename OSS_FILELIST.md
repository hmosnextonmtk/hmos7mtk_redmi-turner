# OSS_FILELIST — 文件来源 / 许可证 / 公开性

本文件由导出时生成，列出 `kpad-oss` 中的每个文件。`是*` 表示：文件是参考
一加13/PJZ110 项目的非 DSU 实现，已取得再分发许可（随包保留并署名）。

快照：kpad-port **b425**（2026-12-30）。b425 已纳入（3K probe 修复、client≠panel 缩放、native 黑帧策略、`composer-stats.log`、b423 OOBE cave 出口修复、b424 Wi-Fi/BT/相机闭包、b425 主题/开机动画构建逻辑）。b422 内容（触摸 udev 标签、OOBE 4-key、自动亮度关闭、usb-adb stub）保留。华为主题素材与 `patch_b425_bootanim_theme.py` 未纳入（见"未导出"）。

> **2027-01-01 OSS 发布说明**：代码仍是上面的 **b425 快照**；本发布版**只改默认与文档**：
> 默认 / 唯一发布分辨率改为 **1080p**（1080×1728，259 dpi，bilinear 上采样到
> 1880×3008）；1.5K（345 dpi）/3K native（450 dpi）已知有问题（1.5K 文字/缩放、
> 3K 慢/黑屏），仅实验、不发布、不推荐；新增 `docs/FIVE_BUGS.md`（5 条承重 bug/绕过，
> 不要修）。没有合入 b426+（尤其 b457+）代码。

口径：
- “来源”列为该文件在 kpad-port 工作区中的原路径（若为映射/重写会注明）；
- “许可证”列只针对该文件本身；第三方头文件保留原许可；
- “可公开”列：`是` = 可随 Apache-2.0 仓库直接发布；`是*` = 参考衍生的非 DSU 部分，已获再分发许可；
- 本仓库**不包含**任何 `.so`/`.ko`/`.img`/`.hap`/`.zip`/固件/厂商源码，也不包含 DSU 引导/令牌桥部分。

## 文件清单

| 文件 | 来源 | 许可证 | 可公开 |
|---|---|---|---|
| `ATTRIBUTION.md` | 本仓库新写 | Apache-2.0（文档） | 是 |
| `CONTRIBUTING.md` | 本仓库新写 | Apache-2.0（文档） | 是 |
| `LICENSE` | Apache Software Foundation（apache.org 标准文本） | Apache-2.0 | 是 |
| `NOTICE` | 本仓库新写 | Apache-2.0（文档） | 是 |
| `OSS_FILELIST.md` | 本仓库新写 | Apache-2.0（文档） | 是 |
| `README.md` | 本仓库新写 | Apache-2.0（文档） | 是 |
| `SHA256SUMS` | 由 tools/check_oss_tree.sh 生成 | — | 是 |
| `build/README.md` | 本仓库新写（README） | Apache-2.0（文档） | 是 |
| `build/build_image_only.sh` | kpad-port: tools/build_image_only.sh（b425） | Apache-2.0 | 是*（已获再分发许可） |
| `build/build_sign_publish.sh` | kpad-port: tools/build_sign_publish.sh | Apache-2.0 | 是 |
| `build/installer/kpad_install_desktop.sh` | kpad-port: stage_new/system/bin/kpad_install_desktop.sh（b425 生成物快照） | Apache-2.0 | 是 |
| `build/py/audit_paths_b415_b420.py` | kpad-port: tools/audit_paths_b415_b420.py | Apache-2.0 | 是 |
| `build/py/avb_sign.py` | kpad-port: tools/avb_sign.py | Apache-2.0 | 是 |
| `build/py/extract_fat_firmware.py` | kpad-port: tools/extract_fat_firmware.py | Apache-2.0 | 是 |
| `build/py/kpad_inventory.py` | kpad-port: tools/kpad_inventory.py | Apache-2.0 | 是 |
| `build/py/link_libs.py` | kpad-port: tools/link_libs.py | Apache-2.0 | 是 |
| `build/py/strip_hdf_hosts.py` | kpad-port: tools/strip_hdf_hosts.py | Apache-2.0 | 是 |
| `build/py/watch_boot.py` | kpad-port: tools/watch_boot.py | Apache-2.0 | 是 |
| `compat/README.md` | 本仓库新写（文档） | Apache-2.0（文档） | 是 |
| `compat/op13compat/desktop_client.c` | kpad-port: tools/op13compat/desktop_client.c | Apache-2.0 | 是*（已获再分发许可；当前不完整可编译） |
| `compat/op13compat/op13compat.c` | kpad-port: tools/op13compat/op13compat.c | Apache-2.0 | 是*（已获再分发许可；当前不完整可编译） |
| `compat/op13compat/op13compat_ops.h` | kpad-port: tools/op13compat/op13compat_ops.h | Apache-2.0 | 是*（已获再分发许可；当前不完整可编译） |
| `compat/op13compat/op13compat_registry.c` | kpad-port: tools/op13compat/op13compat_registry.c | Apache-2.0 | 是*（已获再分发许可；当前不完整可编译） |
| `compat/sawrap/sa_wrap.c` | kpad-port: tools/sawrap/sa_wrap.c | Apache-2.0 | 是 |
| `display/README.md` | 本仓库新写（README） | Apache-2.0（文档） | 是 |
| `display/composer/build_vdi.sh` | kpad-port: tools/composer/build_vdi.sh（b425 断言） | Apache-2.0 | 是 |
| `display/composer/composer_vdi.c` | kpad-port: tools/composer/composer_vdi.c（b425） | Apache-2.0 | 是*（已获再分发许可） |
| `display/composer/composer_vdi.cpp` | kpad-port: tools/composer/composer_vdi.cpp | Apache-2.0 | 是* |
| `display/composer/hdi_shim.c` | kpad-port: tools/composer/hdi_shim.c | Apache-2.0 | 是* |
| `display/composer/inc/asm-generic/bitsperlong.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm-generic/int-ll64.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm-generic/ioctl.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm-generic/posix_types.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm-generic/types.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm/bitsperlong.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm/ioctl.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm/posix_types.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/asm/types.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/drm/drm.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/drm/drm_fourcc.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/drm/drm_mode.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/linux/input-event-codes.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/linux/input.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/linux/posix_types.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/linux/stddef.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/composer/inc/linux/types.h` | Linux/DRM UAPI 上游头文件（17 个） | 原文件头：MIT 或 GPL-2.0 WITH Linux-syscall-note | 是（保留原许可） |
| `display/drm/drm_console.c` | kpad-port: tools/drm_console.c | Apache-2.0 | 是 |
| `display/drm/drm_probe.c` | kpad-port: tools/drm_probe.c | Apache-2.0 | 是 |
| `display/drm/drm_scanout.c` | kpad-port: tools/drm_scanout.c | Apache-2.0 | 是 |
| `display/drm/drm_scanout_atomic.c` | kpad-port: tools/drm_scanout_atomic.c | Apache-2.0 | 是 |
| `display/drm/splash.c` | kpad-port: tools/splash.c | Apache-2.0 | 是 |
| `display/gpuprobe/README.md` | kpad-port: tools/gpuprobe/README.md | Apache-2.0（文档） | 是 |
| `display/gpuprobe/build_probes.sh` | kpad-port: tools/gpuprobe/build_probes.sh | Apache-2.0 | 是 |
| `display/gpuprobe/egl_probe.c` | kpad-port: tools/gpuprobe/egl_probe.c | MIT（SPDX） | 是 |
| `display/gpuprobe/gpu_probe.c` | kpad-port: tools/gpu_probe.c | Apache-2.0 | 是 |
| `display/gpuprobe/kbase_probe.c` | kpad-port: tools/gpuprobe/kbase_probe.c（ioctl 表来自 Mesa fork，MIT） | MIT（SPDX） | 是 |
| `display/mesa/SOURCE.md` | kpad-port: tools/mesa26/SOURCE.md | Apache-2.0（文档） | 是 |
| `display/mesa/build_mesa_panfrost.sh` | kpad-port: out/mesa_panfrost/build_mesa_panfrost.sh | Apache-2.0 | 是 |
| `display/mesa/cross.ini` | kpad-port: out/mesa_panfrost/cross.ini | Apache-2.0 | 是 |
| `display/mesa/install_mesa26.sh` | kpad-port: tools/install_mesa26.sh | Apache-2.0 | 是 |
| `display/mesa/install_mesa_panfrost.sh` | kpad-port: out/b421/install_mesa_panfrost.sh | Apache-2.0 | 是 |
| `display/mesa/patch_mesa_lost.py` | kpad-port: tools/patch_mesa_lost.py | Apache-2.0 | 是 |
| `display/renderwrap/render_wrap.c` | kpad-port: tools/renderwrap/render_wrap.c | Apache-2.0 | 是 |
| `docs/ARCHITECTURE.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/BUILD.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/DISPLAY.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/FIVE_BUGS.md` | 本仓库新写（2027-01-01；据 kpad-port 已验证的 5 条承重绕过整理） | Apache-2.0（文档） | 是 |
| `docs/GPU.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/INPUT.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/PROVENANCE.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/STATUS.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `docs/VENDOR_REFS.md` | 本仓库新写（据 kpad-port B4xx 报告重写，未整篇复制） | Apache-2.0（文档） | 是 |
| `init/README.md` | ? | ? | ? |
| `init/configs.changes.md` | 本仓库新写（据构建脚本的配置改动整理） | Apache-2.0（文档） | 是 |
| `init/init.cfg` | OpenHarmony init 配置（donor 原文件）+ 本项目改动；改动见 init.cfg.changes.md | Apache-2.0（OpenHarmony）；本项目改动 Apache-2.0 | 是 |
| `init/init.cfg.changes.md` | 本仓库生成（donor vs 本项目 init.cfg 的语义 diff） | Apache-2.0（文档） | 是 |
| `init/initwrap/initwrap.c` | kpad-port: tools/initwrap/initwrap.c | Apache-2.0 | 是 |
| `init/paramd/paramd.c` | kpad-port: tools/paramd/paramd.c（b425） | Apache-2.0 | 是*（已获再分发许可） |
| `init/scripts/kpad_after_activation.sh` | kpad-port: stage_new/system/bin/kpad_after_activation.sh（由 build_image_only.sh 生成） | Apache-2.0 | 是 |
| `init/scripts/kpad_boot_events.sh` | kpad-port: stage_new/system/bin/kpad_boot_events.sh（由 build_image_only.sh 生成） | Apache-2.0 | 是 |
| `init/scripts/kpad_boot_logs.sh` | kpad-port: stage_new/system/bin/kpad_boot_logs.sh（由 build_image_only.sh 生成） | Apache-2.0 | 是 |
| `init/scripts/kpad_prepare_scene_data.sh` | kpad-port: stage_new/system/bin/kpad_prepare_scene_data.sh（由 build_image_only.sh 生成） | Apache-2.0 | 是 |
| `init/tokeninit/initwrap.c` | kpad-port: tools/tokeninit/initwrap.c | Apache-2.0 | 是 |
| `init/tokeninit/tokendev.c` | kpad-port: tools/tokeninit/tokendev.c | Apache-2.0 | 是 |
| `input/README.md` | kpad-port: input/README.md | Apache-2.0 | 是 |
| `input/gpumapfix/gpumapfix.c` | kpad-port: tools/gpumapfix/gpumapfix.c | Apache-2.0 | 是* |
| `input/input_compat.c` | kpad-port: tools/input_compat/input_compat.c | Apache-2.0 | 是* |
| `input/iohook.c` | kpad-port: tools/iohook/iohook.c | Apache-2.0 | 是 |
| `input/screenlock/patch_b416_screenlock.py` | kpad-port: tools/patch_b416_screenlock.py | Apache-2.0 | 是* |
| `input/segvguard/segv_guard.c` | kpad-port: tools/segv/segv_guard.c | Apache-2.0 | 是* |
| `patches/README.md` | 本仓库新写（说明） | Apache-2.0（文档） | 是 |
| `patches/mesa-26.3-ohos-panfrost.patch` | kpad-port: out/mesa_panfrost/patches/（Mesa fork + hmos2sweet） | MIT（Mesa 适配）+ Apache-2.0（hmos2sweet 部分） | 是（保留 NOTICE） |
| `patches/patch_ams_self_called.py` | kpad-port: tools/patch_ams_self_called.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b367_services.py` | kpad-port: tools/patch_b367_services.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b369_sa_and_freeze.py` | kpad-port: tools/patch_b369_sa_and_freeze.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b373_sa1301_afteropen.py` | kpad-port: tools/patch_b373_sa1301_afteropen.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b399_settings_fastfail.py` | kpad-port: tools/patch_b399_settings_fastfail.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b400_oobe_settings.py` | kpad-port: tools/patch_b400_oobe_settings.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b402_datashare_fastfail.py` | kpad-port: tools/patch_b402_datashare_fastfail.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b405_settings_datashare.py` | kpad-port: tools/patch_b405_settings_datashare.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b407_datashare.py` | kpad-port: tools/patch_b407_datashare.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b410_revert_getfeature.py` | kpad-port: tools/patch_b410_revert_getfeature.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b414_fake_helper.py` | kpad-port: tools/patch_b414_fake_helper.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b418_datashare.py` | kpad-port: tools/patch_b418_datashare.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b422_oobe_settings.py` | kpad-port: tools/patch_b422_oobe_settings.py（b423 修正） | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_b423_oobe_cave_branch.py` | kpad-port: tools/patch_b423_oobe_cave_branch.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_display_buffer_compress.py` | kpad-port: tools/patch_display_buffer_compress.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_display_buffer_heap.py` | kpad-port: tools/patch_display_buffer_heap.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_renderer_screen_type.py` | kpad-port: tools/patch_renderer_screen_type.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `patches/patch_sandbox.py` | kpad-port: tools/patch_sandbox.py | Apache-2.0 | 是*（仅补丁脚本，不含目标库） |
| `third_party/NOTICE.md` | 本仓库新写（来源指针） | Apache-2.0（文档） | 是 |
| `third_party/mesa/SOURCE.md` | 本仓库新写（来源指针） | Apache-2.0（文档） | 是 |
| `tools/check_oss_tree.sh` | 本仓库新写（开源校验） | Apache-2.0 | 是 |
| `tools/vendor_refs.tsv` | 本仓库新写（开源校验） | Apache-2.0 | 是 |

## 未导出（明确排除）

| 路径/组件 | 原因 |
|---|---|
| **DSU 引导/加载与 DSU token 桥（已移除，不允许开源）** | `init/dsu_init_kpad.c`、`build/scripts/clean_dsu.sh`、`compat/op13compat/samgr_dsu_token_bridge.cpp`、`compat/op13compat/dsu_app_registry.h`、`compat/op13compat/dsu_service_scope.h`、`compat/op13compat/include/{string,vector}`；需自备 |
| `stage_new/**` 中的 donor/OTA 文件 | 华为 donor 系统库/HAP/HSP/主题/配置；小米 OTA 内核模块/固件；不含 |
| `tools/composer/*.so`、`stage_new/**/*.so`、`*.ko` | 编译产物与厂商二进制；不含 |
| `tools/mesa26/*.so`、`out/mesa_panfrost/artifacts/*.so` | Mesa 二进制（MIT 但体积大，由用户自建/自取） |
| `out/**`、`*.img`、`*.log` | 构建产物与日志；不含 |
| `tools/op13compat/README.md` | 逐文件记录一加13参考路径的文档；未导出（参考文档禁区） |
| `tools/build.sh` | 引用 account/codesign/huks 等未导出组件；未导出 |
| `tools/build_dsu*.py`、`update_dsu_system.py`、`validate_v20_image.py`、`watch_dsu.py` | 一加13/PJZ110 项目遗留脚本（路径 /root/huawei、PJZ110）；未导出 |
| `tools/account_bootstrap/`、`tools/codesign/`、`tools/atoken/`、`tools/appspawn/`、`tools/hukssoft/` | 非显示链 / 一加参考衍生 / HUKS 相关；未导出 |
| `tools/hdfprobe`、`tools/sahost`、`tools/tokenfix` 等未列入者 | 不属于显示/输入/初始化链；未导出 |
| `keys/`、`*.pem`、AVB 密钥 | 签名材料；不含 |
| `oneplus13/`、`op13_ref/` | 一加参考代码/文档（禁区）；完全不含 |
| `mali_csffw.bin`、`libGLES_mali.so`、触摸 KO/固件 | 厂商二进制/固件；不含 |
| `tools/patch_b379_xcollie_huks.py`、`tools/hukssoft/` | HUKS/TEE 相关；不含 |
| `tools/patch_b425_bootanim_theme.py`、donor `sys_prod/media/themes/*`、`bootanimation` | 处理华为主题/开机动画素材；脚本头声明素材不进 kpad-oss。需要时用自备 donor 的 `sys_prod/media/themes` 与 `bootanimation` |
