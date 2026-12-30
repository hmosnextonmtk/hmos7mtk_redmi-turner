# GPU probes (MT6991 / Mali-G925 / mali_kbase)

两个最小探针，配合 `GPU_PLAN.md` 的 P0/P1 使用。**不进入开源仓库的闭源 blobs**：
这里只有自写的 MIT 源码；OTA 里的 `libGLES_mali.so`、`mali_csffw.bin` 等只在
本机镜像/测试目录使用（见 `GPU_PLAN.md` §5）。

| 文件 | 用途 |
|---|---|
| `kbase_probe.c` | 只做 kbase UAPI 握手：open `/dev/mali0` → VERSION_CHECK → SET_FLAGS → MEM_ALLOC_EX/MEM_ALLOC → mmap → CPU 读写。证明 guest 能直接驱动内核 GPU 驱动，不依赖任何厂商用户态库。 |
| `egl_probe.c` | EGL/GLES 离屏探针：surfaceless/pbuffer 上下文 → FBO → 画三角形 → `glReadPixels`。可在 OHOS/musl（Mesa softpipe/Panfrost）或 bionic（厂商 DDK）下跑。 |
| `build_probes.sh` | 构建脚本（musl；可选 NDK 构建 bionic 版 `egl_probe_android`）。 |

## 构建

```bash
# musl（guest）
cd /root/kpad_work/kpad-port/tools/gpuprobe
./build_probes.sh
# bionic（仅做厂商 DDK 诊断时）
ANDROID_NDK_HOME=/path/to/ndk ./build_probes.sh --android
```

## P0：kbase 握手（先做）

镜像里把 `kbase_probe` 放到 `/system/etc/kpad-gpu/kbase_probe`（0755）。guest 启动后：

```bash
/system/etc/kpad-gpu/kbase_probe
```

期望（本机宿主内核实测输出见 `GPU_PLAN.md` 附录 B）：

```
gpu-probe: node=/dev/mali0 char=1 mode=0666 dev=10:283
gpu-probe: gpuinfo=Mali-G925-Immortalis 12 cores r0p1 0x0D080300
gpu-probe: kbase: version=1.30 flavour=CSF (UAPI)
gpu-probe: set_flags ok (create_flags=0)
gpu-probe: alloc variant=alloc_ex_normal flags_in=0x280f flags_out=0x280f gpu_va=0x41000
gpu-probe: mmap len=16384 prot=3 offset=0x41000 ok
gpu-probe: cpu write/read back 4 pages PASS
gpu-probe: RESULT kbase=PASS variant=alloc_ex_normal flags_out=0x280f
```

失败判读（详见 `GPU_PLAN.md` P0）：

- `open ... ENODEV`：kbase 模块还没有加载（补 GPU 闭包）。
- `version_check ... ENOTTY`：`/dev/mali0` 不是 kbase，或内核模块不对。
- `mmap EPERM`：请求 flags 的 CPU 权限与 `prot` 不匹配；本探针已使用带 CPU_RW 的 flags。
- `gpuinfo=MISSING`：模块没加载或 sysfs 不可读。

## P1：EGL 离屏（Mesa 软/硬渲染）

先在当前 softpipe 上验证探针，再换成 Mesa Panfrost 构建：

```bash
# 当前镜像（softpipe）基线
/system/etc/kpad-gpu/egl_probe --lib libEGL.so --display default

# 换用 panfrost 后（Mesa 编译时已加 panfrost + kbase 后端）
PAN_KMOD_RESTRICT_TO_BACKENDS=kbase \
PANFROST_KBASE_DEVICE=/dev/mali0 \
PANFROST_KBASE_DVFS=off \
MESA_LOADER_DRIVER_OVERRIDE=panfrost \
OHOS_MESA_PANFROST=1 \
LD_LIBRARY_PATH=/system/lib64/kpad-gpu:/system/lib64 \
  /system/etc/kpad-gpu/egl_probe --lib libEGL.so --display default
```

`egl_probe` 不创建窗口、不申请 gralloc buffer；它只创建 FBO 并回读，所以
可以先独立证明“用户态驱动 + kbase 能出图”，再谈 RenderService/合成。

期望关键行：

```
renderer: egl vendor=Mesa Project version=... client_apis=OpenGL_ES
renderer: gl vendor=Mesa renderer=Mali-G925-Immortalis MC12 (Panfrost) version=OpenGL ES 3.x ...
gpu-probe: pixels center=00ff00ff corner=000000ff green=... checksum=0x...
gpu-probe: RESULT egl=PASS platform=default gles=2 size=64 renderer=Mali-G925...
```

## 厂商 DDK 离屏诊断（可选，bionic）

只有把 OTA DDK 及其 bionic/Android 依赖链按 `GPU_PLAN.md` §2/§6 放进
一个 bionic 沙箱后才可尝试。`egl_probe_android` 用 `dlopen` 直接加载
`libGLES_mali.so`（该库同时导出 EGL 与 GLES 入口）：

```bash
# 路径示意；bionic 运行环境待 P3 实测
LD_LIBRARY_PATH=/system/etc/kpad-gpu/android:/system/etc/kpad-gpu/vendor \
  ./egl_probe_android --lib /system/etc/kpad-gpu/vendor/libGLES_mali.so --display default
```

DDK 只有 `EGL_KHR_platform_android`，没有 `EGL_MESA_platform_surfaceless`；
因此 `--display default` 是唯一平台入口。若 `eglInitialize` 或 pbuffer 失败，
先按 `GPU_PLAN.md` §2.4 检查 allocator/mapper AIDL/HIDL 服务，而不是怀疑 kbase。

## 其他

- 这两个探针不写任何文件（日志只写 stderr、可选 `--log FILE` 和 `/dev/kmsg`）。
- 不提交任何 OTA 闭源库；`egl_probe_android` 的源码是 MIT，二进制是否包含
  bionic 依赖由使用者自行处理。
- 探针源码 SPDX-License-Identifier: MIT；`kbase_probe.c` 的 ioctl 结构/编号
  来自 Mesa kbase fork 的 `include/drm-uapi/mali_kbase_ioctl.h`
  （Copyright © 2026 Alhkxsj, MIT），按 MIT 保留声明。
