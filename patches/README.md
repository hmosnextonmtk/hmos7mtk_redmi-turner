# patches/ — 对 donor 与 Mesa 的补丁

> 所有 `patch_*.py` 都只针对**用户自备的 HarmonyOS 7 donor 二进制**做地址/字节
> 补丁，脚本本身**不含原始库**。不提供 donor 库、固件或签名。

## Mesa

- `mesa-26.3-ohos-panfrost.patch`：Mesa 26.3.0-devel 的 OHOS 平台 + Panfrost/kbase
  合并补丁（对 `Alhkxsj/mesa` / `PECABOO/mesa-panvk-xring-o1` 的 `kbase-20261208`）。
  来源与许可见 `NOTICE`、`third_party/mesa/SOURCE.md`。

## donor / 服务补丁脚本

| 脚本 | 目标 | 作用 |
|---|---|---|
| `patch_ams_self_called.py` | donor AMS | AMS 自调用相关兼容 |
| `patch_b367_services.py` | donor 服务配置 | 服务 profile/启动调整 |
| `patch_b369_sa_and_freeze.py` | donor SA | SA 冻结/保活策略 |
| `patch_b373_sa1301_afteropen.py` | DataShare SA | 1301 afteropen 行为 |
| `patch_b399_settings_fastfail.py` | settings | DataShare 快失败 |
| `patch_b400_oobe_settings.py` | OOBE settings | b400 的 helper=null 分支 cave（0xefc0） |
| `patch_b422_oobe_settings.py` | libsettings OOBE 查询 | b422：查询入口 0xf538 → cave 0xefb4，4 个 OOBE key 无条件返回 `"1"`；b423 修正为 PC-relative 出口（保留 0xefc0 旧 cave） |
| `patch_b423_oobe_cave_branch.py` | libsettings cave | b423：把 b422 cave 的 `br x17` 绝对跳转改成 `b` 相对分支，修 SceneBoard/location `si_addr=0xf540` 启动黑屏 |
| `patch_b402_datashare_fastfail.py` | DataShare | 快失败 |
| `patch_b405_settings_datashare.py` | settings/DataShare | 绑定链修复 |
| `patch_b407_datashare.py` | DataShare | 无 binder 触摸属性/bootevent |
| `patch_b410_revert_getfeature.py` | DataShare | 回退 GetFeature 补丁 |
| `patch_b414_fake_helper.py` | settings helper | 假 helper 兜底 |
| `patch_b418_datashare.py` | DataShare | 桌面链（b418） |
| `patch_display_buffer_compress.py` | donor render/gralloc | 关闭 HEBC 压缩/buffer 尺寸 |
| `patch_display_buffer_heap.py` | donor gralloc | DMA-HEAP 别名/flag 兼容 |
| `patch_renderer_screen_type.py` | donor renderer | `RSScreenCapability::type` 判断 |
| `patch_sandbox.py` | donor appspawn/sandbox | 宽容沙箱（bring-up） |

`input/screenlock/patch_b416_screenlock.py` 与 `display/mesa/patch_mesa_lost.py`
按目录归类。

这些补丁依赖具体 donor 版本的函数偏移/字节模式，换 donor 版本通常需要重新定位。
脚本中的指纹/断言可帮助确认是否匹配。

> b425 的 `patch_b425_bootanim_theme.py`（拷贝 donor 的
> `sys_prod/media/themes` 三件素材 + 把 `bootanimation.cfg` 设为
> `"start-mode":"condition"`）**未随本包导出**：它处理的是华为主题素材，
> 文件头也声明素材不进 kpad-oss。需要时请使用自备 donor 的
> `sys_prod/media/themes` 与 `bootanimation`，或删掉构建脚本中的该段。
