# build/ — 镜像构建与签名发布

| 文件 | 说明 |
|---|---|
| `build_image_only.sh` | 主构建脚本（**b425 快照，2192 行**）：拼装 `stage_new`、应用函数/二进制补丁、编译并安装所有工具、生成 `out/system-apps.img`（EROFS） |
| `build_sign_publish.sh` | AVB 签名（`avb_sign.py sign_stream`）并把 `system.img`/tail 发布到 DSU 目录 |
| `installer/kpad_install_desktop.sh` | 运行期桌面安装/门控脚本（**2730 行**，由 `build_image_only.sh` 生成；b425 快照，含 touch/brightness/OOBE/composer-stats/主题/开机动画诊断段） |
| `py/avb_sign.py` | 本项目的 AVB 签名实现（不依赖 avbtool 源码） |
| `py/watch_boot.py` | 只读观察启动测试 |
| `py/kpad_inventory.py` | 预装包静态清单（K Pad） |
| `py/link_libs.py`、`py/strip_hdf_hosts.py`、`py/extract_fat_firmware.py` | 构建辅助 |
| `py/audit_paths_b415_b420.py` | b415–b420 路径审计 |

## 注意

- `build_image_only.sh` 引用了**未随本仓库导出**的组件：DSU 引导
  （`tools/dsu_init_kpad.c`）、DSU token 桥（`samgr_dsu_token_bridge.cpp`）、
  账号 bootstrap、codesign/install permissive、atoken、HUKS soft、appspawn wrapper、
  hilogd wrapper 等，以及 `stage_new` 中 donor/OTA 解包文件和签名密钥。DSU 部分
  **不允许开源、已移除**；其余未导出组件需自行补齐。直接运行会报缺文件；请按
  `docs/BUILD.md` 补齐或只跑需要的组件段。
- 脚本里的 `/root/kpad_work/kpad-port`、`/storage/emulated/0/...`、`donor/`、
  `kpad_rom/` 等路径都是原开发环境，按需修改。
- b425 的脚本会调用 `tools/patch_b425_bootanim_theme.py` 并校验 donor 的
  `sys_prod/media/themes` 三个文件（Boundless.hwt 等）；该脚本与华为素材**不在本包**
  （文件头声明素材不进 kpad-oss），需要自备或删掉该段。
- `kpad_install_desktop.sh` 是生成物，不应当作手写源码修改；要改就改
  `build_image_only.sh` 中对应段。
- 构建产物（`out/`、`stage_new/`、`*.img`）不进入本仓库。
