# Vendor / reference name references

`tools/check_oss_tree.sh` scans the tree for vendor and reference-project names
(huawei, xiaomi, oneplus, op13, pjz110, kirin, oneplus13/, op13_ref/).
Documentation and attribution files (`README.md`, `ATTRIBUTION.md`, `NOTICE`,
`CONTRIBUTING.md`, `OSS_FILELIST.md`, `docs/**`, `third_party/**`, per-directory
`README.md`) may mention them as prose. Every other file that mentions them must be
listed in `tools/vendor_refs.tsv` with a reason; otherwise the check fails.
`--strict-vendor` ignores the list and fails on any occurrence.

These are text mentions only: comments, platform names, runtime diagnostic strings,
or preload paths. No vendor binary, firmware, or reference-project source is shipped.

## Current exceptions

| File | Reason |
|---|---|
| `build/build_image_only.sh` | K Pad build script: donor/OTA platform names, reference notes, runtime diagnostics |
| `build/installer/kpad_install_desktop.sh` | generated installer snapshot: diagnostics that name donor bundle IDs |
| `build/py/kpad_inventory.py` | K Pad inventory tool: comment comparing preinstall counts with the reference |
| `compat/op13compat/desktop_client.c` | compat layer: default preload path /system/lib64/libop13compat.so |
| `compat/op13compat/op13compat.c` | compat layer source (non-DSU part, licensed; see docs/PROVENANCE.md) |
| `compat/op13compat/op13compat_ops.h` | compat layer API name (op13compat_*) |
| `compat/op13compat/op13compat_registry.c` | compat layer tool name (op13compat_registry) |
| `compat/sawrap/sa_wrap.c` | preload chain includes libop13compat.so |
| `display/composer/composer_vdi.c` | comments: LCD/backlight rationale, donor platform names, reference file name |
| `display/composer/composer_vdi.cpp` | comments: donor platform name (historical implementation) |
| `display/composer/hdi_shim.c` | comments: donor platform name (historical implementation) |
| `display/drm/drm_probe.c` | comment: OLED vs LCD backlight rationale |
| `display/gpuprobe/gpu_probe.c` | comment: donor Mesa platform note |
| `display/renderwrap/render_wrap.c` | preload chain includes libop13compat.so |
| `init/init.cfg` | donor init config: platform name kirin9000s |
| `init/init.cfg.changes.md` | donor init config semantic diff: platform name kirin9000s |
| `init/paramd/paramd.c` | compat API include, runtime diagnostics, self-supplied module names |
| `init/scripts/kpad_after_activation.sh` | runtime diagnostics / preload paths |
| `init/scripts/kpad_boot_logs.sh` | runtime diagnostics / preload paths |
| `init/scripts/kpad_prepare_scene_data.sh` | runtime diagnostics / preload paths |
| `init/tokeninit/tokendev.c` | comment: donor access-token device |
| `input/iohook.c` | comment: donor private binder ioctl |
| `input/screenlock/patch_b416_screenlock.py` | patch script: target library name and reference note |
| `patches/mesa-26.3-ohos-panfrost.patch` | Mesa platform_ohos.c header comment (upstream copyright/provenance) |
| `patches/patch_ams_self_called.py` | comment: token compatibility (op13compat) |
| `patches/patch_b367_services.py` | comment: token compatibility (op13compat) |
| `patches/patch_b400_oobe_settings.py` | comments/diagnostics: donor bundle names |
| `patches/patch_renderer_screen_type.py` | comment: donor platform name and reference note |
| `tools/check_oss_tree.sh` | the brand-name pattern enforced by this checker |
| `tools/vendor_refs.tsv` | this allowlist itself (file names and reasons) |
| `init/configs.changes.md` | donor config modification notes: platform name kirin9000s |
| `patches/patch_b422_oobe_settings.py` | comment: donor bundle name (com.huawei.hmos.hwstartupguide) |

`tools/vendor_refs.tsv` is the machine-readable source of this table.
`SHA256SUMS` is generated after the scan and is skipped by the content scan.
The checker itself (`tools/check_oss_tree.sh`) and the allowlist list their own
pattern/entries.
