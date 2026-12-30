# input/ — 触摸、锁屏、崩溃捕获与 GPU mmap 兼容

| 文件 | 目标文件名 | 作用 |
|---|---|---|
| `input_compat.c` | `libkpad_input_compat.so` | MMI 的 libevdev 兼容层（b404/b407/b416）；处理 `min==max==0` ABS 轴、重开/合成设备 |
| `iohook.c` | `libiohook.so` | 伪造华为私有 binder ioctl 成功；保留真实 errno（b416 修） |
| `segvguard/segv_guard.c` | `libsegvguard.so` | renderer 崩溃现场捕获（SIGSEGV/SIGBUS/SIGABRT；PC/LR/SP/FP、maps、FP 回溯） |
| `gpumapfix/gpumapfix.c` | `libgpumapfix.so` | 修复 MTK DMA-BUF 导入后的 mmap SIGBUS；跟踪 native-window 调用 |
| `screenlock/patch_b416_screenlock.py` | 补丁脚本 | 对 donor `libscreenlock.z.so` 打 disabled-lock NAPI 布尔点（不含原始库） |

预加载链示例（`sa_main` 由 `compat/sawrap/sa_wrap.c` 设置）：

```
libop13compat.so:libiohook.so:libkpad_input_compat.so:...
```

renderer 的 preload 由 `paramd` 设置：

```
libsegvguard.so : libgpumapfix.so : ...
```

详细说明见 `docs/INPUT.md`。

## 构建

```bash
musl-gcc -O2 -fPIC -shared -I tools/composer/inc \
    -o tools/input_compat/libkpad_input_compat.so tools/input_compat/input_compat.c -ldl
musl-gcc -O2 -fPIC -shared -o tools/iohook/libiohook.so tools/iohook/iohook.c
musl-gcc -O2 -fPIC -shared -fno-omit-frame-pointer \
    -o tools/segv/libsegvguard.so tools/segv/segv_guard.c -ldl
musl-gcc -O2 -fPIC -shared -s -Wall -Wextra -mno-outline-atomics \
    -o tools/gpumapfix/libgpumapfix.so tools/gpumapfix/gpumapfix.c
```

`input_compat.c` 为 **b422** 版本：在 b416 的 libevdev 兼容之上，增加 `udev_device_get_property_value` 合成 `ID_INPUT`/`ID_INPUT_TOUCHSCREEN`、`libinput_path_add_device` 日志与 `libevdev_get_abs_info` 落盘。
