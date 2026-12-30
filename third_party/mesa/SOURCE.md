# Mesa 来源与补丁位置

本仓库**不包含** Mesa 源码或任何 Mesa 二进制。这里只保存指针与来源说明。

## 26.1（旧栈，CPU 保底）

| 项 | 值 |
|---|---|
| 上游 | Mesa 3D — <https://www.mesa3d.org/> / <https://gitlab.freedesktop.org/mesa/mesa> |
| 取得途径 | <https://github.com/tsryzenstech/hmos2sweet>（Apache-2.0 项目） |
| 路径 | `patches/11-gpu-mesa/files/lib64/chipsetsdk/` |
| 提交 | `1be080c325fee50622d4fdbd996e1dc96717feba` |
| 许可证 | MIT（Mesa 本体） |
| 构建参数 | `-Dplatforms=ohos -Degl-native-platform=ohos -Dgallium-drivers=freedreno,softpipe -Dvulkan-drivers= -Dgles1=enabled -Dgles2=enabled -Dopengl=false -Dllvm=disabled` |

本仓库不再分发这些二进制；需要时请按上述来源自行取得或重新构建。
安装脚本见 `display/mesa/install_mesa26.sh`，相关哈希与状态见
`display/mesa/SOURCE.md`。

## 26.3（Panfrost/kbase + softpipe）

| 项 | 值 |
|---|---|
| 上游 | <https://github.com/Alhkxsj/mesa> |
| 镜像/发布 | <https://github.com/PECABOO/mesa-panvk-xring-o1>，release/tag `kbase-20261208` |
| 版本 | Mesa 26.3.0-devel（本地 zip 解压后的 `mesa-panvk-xring-o1-main`） |
| 许可证 | MIT（fork 新增代码 + Mesa 继承） |
| OHOS 平台来源 | hmos2sweet commit `1be080c325fee50622d4fdbd996e1dc96717feba`（Apache-2.0） |

合并后的补丁在本仓库：

```
patches/mesa-26.3-ohos-panfrost.patch
```

补丁包含 15 个文件（`meson.build`、`meson.options`、`include/EGL/eglext.h`、
`src/egl/drivers/dri2/*`、`src/egl/main/*`、`src/egl/meson.build`、
`src/gallium/frontends/dri/dri_screen.c`、
`src/gallium/winsys/sw/kms-dri/kms_dri_sw_winsys.c`、`src/util/log.c`），
对 pristine fork 应用：

```bash
git clone https://github.com/PECABOO/mesa-panvk-xring-o1  # 或 Alhkxsj/mesa，checkout kbase-20261208
cd mesa-panvk-xring-o1
patch -p1 --dry-run < ../kpad-oss/patches/mesa-26.3-ohos-panfrost.patch
patch -p1          < ../kpad-oss/patches/mesa-26.3-ohos-panfrost.patch
```

构建脚本与报告：

- `display/mesa/build_mesa_panfrost.sh`（OHOS-musl 交叉构建）
- `display/mesa/cross.ini`（路径需按本机修改）
- `display/mesa/install_mesa_panfrost.sh`（安装到镜像）
- `docs/GPU.md`（构建参数、host 工具、验证方法）

许可证：补丁整体按 MIT 分发（Mesa 平台适配部分）；其中源自 hmos2sweet 的
OHOS 平台 hunk 遵循其 Apache-2.0，并在此保留来源。若你要再分发补丁，请同时
保留 `NOTICE` 与 `ATTRIBUTION.md`。
