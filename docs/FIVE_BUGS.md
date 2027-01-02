# 五个承重 Bug / 绕过（**不要修**）

> ## ⚠️ 强警告（先读这一段）
>
> **下面 5 项看起来像 bug，但它们不是待修问题，而是当前“能亮屏 / 有桌面”的承重条件。**
> **绝对不要尝试修补、不要“顺手修”、不要恢复成更正统的实现、不要清除相关数据。**
> 任何一项被改动都可能触发连锁反应，导致**系统无法亮屏 / 黑屏 / 卡死 / 无法进桌面**。
>
> 本仓库（kpad-oss）只发布 **1080p**；**1.5K 与 3K 已知有问题，仅实验，不发布**。
> 本文件对应的是 **kpad-port 已上机验证的运维状态**（b455/b456/b457 时期），
> 代码快照仍是 **b425**（本仓库只改了默认与文档，没有合入 b426+ 代码）。
>
> 相关：`README.md` 顶部警告、`docs/STATUS.md` §0、`docs/DISPLAY.md` §0。

---

## 1. OOBE / guide 被禁用（HAP `.disabled` + `bm uninstall`）

### 现象

- OOBE（开机向导 `com.huawei.hmos.hwstartupguide`）永远完不成；**设置 cave 未命中 / 无 SP
  （OobePreferences）**；guide 被看门狗反复杀（`guide: killed` 计数 #1..#20）；
- 界面上表现为：**灰色 OOBE 页闪退 / 半过渡卡死**，或者桌面在 OOBE 与首页之间抖动；
- 若 guide 在 SceneBoard 启动途中被 `finishOobe()` 提前结束，会触发
  `LayoutConfig_empty` → `launcherLayoutStyleConfig is invalid` → `loadAppList` 抛出 → **无图标**。

### 根因

- 这条移植链没有可用的激活 / 凭据 / TEE 闭环：OOBE 的 `device_provisioned` /
  `user_setup_complete` 等 key 在 fake DataShare 下读不到真实值（或读到 cave 的 `"1"`），
  而 OobePreferences 里也没有正确 SP；
- `SCBOobeManager` 于是不断 `startOobe`；guide 起来后无法完成，看门狗 / AMS 反复杀；
  同时 `finishOobe` 发布 `OOBE_CHANGE_EVENT` 的时机与 launcher 的布局初始化竞争，
  产生 `LayoutConfig_empty`。

### 为什么不能修

- **没有“正确的 OOBE 完成路径”可修**：没有 TEE/账号/云激活，不能伪造激活；
  往 cave 里塞更多 `"1"`、改设置或恢复 guide 只会把“启动 OOBE”变成“启动后立刻 finish”，
  把竞态放大；
- 只要 guide 还注册/运行，它在当前系统里就一定会进入上述循环；
- **当前验证方案是直接禁用 guide HAP**（`HwStartupGuide.hap.disabled`）并在安装期
  `bm uninstall com.huawei.hmos.hwstartupguide`，让 SceneBoard 不再被 OOBE 打扰。

### 修了会怎样

- 恢复 guide → 回到 **7 s 循环**、灰色 OOBE 页闪退 / 半过渡卡死；
- 进一步“修 OOBE”（伪造 key / 恢复 SP / 改 finish 时机）→ `finishOobe` 竞态 →
  `LayoutConfig_empty` → **桌面无图标**，或启动期黑屏；
- 为 OOBE 打开真实凭据 / 账号又会牵出 TEE、HUKS、锁屏（见 §3）等更深问题。

### 正确做法

- **保持 guide HAP `.disabled`**；安装期执行 `bm uninstall`/`bm disable`；
- 不要恢复 `.hap`、不要为了让 OOBE 跑通去改 settings cave / SP / SceneBoard；
- 只有做一次性取证时才用 `run_oobe` 开关，且**不要在日常镜像 / 发布镜像**上打开；
- 核对日志：`guide: killed` = 0、无 `.hwstartupguide` 进程、无 `start oobe ability` /
  `finish oobe`。

---

## 2. fake DataShare（空 helper / 快失败）

### 现象

- 一旦切到“真 DataShare”：`SetRootSceneSessionCreated=0`（桌面 root 不发布）→ **黑屏**；
- `15700010`（`The DataShareHelper is not initialized successfully`）风暴、
  `registerSettings init helper error`、`SCENEBOARD LIFECYCLE_TIMEOUT`；
- 日志里 `1050 (BMS not ready)` 反复出现，`distributeddata` 被重启；
- WMS 的 orientation settings 查询报 `DataShare error`，并在启动路径上循环/阻塞。

### 根因

- 本系统里 DataShare（SA 1301）依赖 BMS/分布式数据就绪与进程时序；当前环境经常
  `1050 (BMS not ready)`，真实 helper 创建会阻塞或返回 null；
- WMS 在启动时会查 orientation settings；如果 DataShare 阻塞/长时间不返回，
  SceneBoard 的启动被拖住，`SetRoot` 发布不了 → 无桌面；
- 因此本移植使用 **fake DataShare**：libsettings 的 `getDataShareHelper()` 返回 null
  （空 helper）、`GetFeatureInterface` 快失败、consumer 构造出“有对象但空 proxy”的
  helper，让所有 DataShare 调用**快速失败而不是阻塞**。（b399/b400/b414/b418 等补丁。）

### 为什么不能修

- 真 DataShare 在当前 BMS/SA1301 时序下不可靠；这不是“多打几个补丁”能解决的，
  它取决于 BMS 就绪、账号、分布式数据服务、DataShare 服务的启动顺序；
- 一旦切真 DataShare，WMS/SceneBoard 可能再次进入阻塞/错误循环，**直接黑屏**；
- fake 路径已经让桌面能启动；它看起来“不完整”，但正是它能工作。

### 修了会怎样

- 切 `datashare_real` → 大概率回到 **`SetRoot=0` + 黑屏**，15700010/1050 风暴；
- 修 DataShare 还会牵出 OOBE（§1）、锁屏（§3）等依赖真实设置/凭据的路径。

### 正确做法

- **保持 fake DataShare**（fake libsettings / common / consumer）；
- 不要切 `datashare_real`，不要在发布镜像里恢复真 DataShare 库；
- 不要为了“把 Settings 修好”去改 helper/consumer 的 fake 逻辑；
- 若必须排查，只在一次性 / 可回退镜像里做，并准备好恢复 fake。

---

## 3. 锁屏禁用（`libscreenlock.disabled` 变体）

### 现象

- 恢复默认锁屏后：出现 **黑锁 / 密码页**（“重启后需要输入密码”/PIN 输入页）、
  after-boot StrongAuth 拦截、没有输入设备/无法解锁 → 桌面被挡住；
- 或 `StrongAuthManager` 认为需要 `AFTER_BOOT` 强认证，即使没有录入凭据也弹密码页。

### 根因

- 没有 TEE / 安全凭据 / 完整 userauth 闭环：无法真正完成 PIN/密码校验与 `Unlock`；
- 锁屏服务的 `NAPI_IsScreenLockDisabled` / `IsSecureMode` / `GetStrongAuth` 在
  “无凭据 + after-boot” 状态下仍会走强认证/密码页路径；
- 一旦密码页出现，本环境**没有可用于解锁的合法凭据**，就锁死在黑屏/密码页。

### 为什么不能修

- 不是“把 PIN 页面修好”的问题，而是**没有可用的认证后端**（TEE/HUKS/useriam）；
- 任何“恢复锁屏”的尝试都会把设备带到无法解锁的状态；
- 当前方案是 `libscreenlock.disabled`（forced disabled-lock）+ `screenlock_state.xml`
  `false`（user 0/100）+ 滑屏解锁，不提供 PIN/软件 HUKS。

### 修了会怎样

- 恢复默认 `libscreenlock.z.so`（或启用 `lock_has_credential`）→ **黑锁 / 无法解锁的
  密码页**；如果帧缓冲还在但 keyguard 覆盖其上，看起来就是“黑屏/无桌面”；
- 若进一步“造”一个软件 HUKS/TEE 来解锁，会破坏安全边界（本仓库明确不做）。

### 正确做法

- **保持 `libscreenlock.disabled` 变体 + `screenlock_state=false`**；
- 不要恢复默认 libscreenlock、不要启用凭据锁屏 / `lock_has_credential`；
- 不要实现软件 PIN / 假解锁；HUKS/TEE 不在本仓库范围。

---

## 4. 发布只有 1080p；1.5K / 3K 都出问题（慢 / 黑 / 缩放）

### 现象

- **1080p（1080×1728，259 dpi，bilinear 上采样到 1880×3008）**：当前唯一稳定组合；
- **1.5K（1440×2304，345 dpi）**：文字 / 缩放异常（采样/过渡问题）；
- **3K native（1880×3008，450 dpi）**：慢（b425 实测 80–129 ms/frame，约 8–12 fps）、
  黑屏风险；旧 VDI / 不完整实现下 native 更容易黑；
- 切到 1.5K/3K 后还可能出现 bootanim/桌面时序问题与字体/SceneBoard 适配问题。

### 根因

- 早期黑屏：HDI host 在 `InitDisplay` 之前就调用
  `GetDisplayCapability`/`GetDisplaySupportedModes`；旧 VDI（≤b422）此时
  `render_w=0`，兜底回答 **1080×1728**，RS 按 1080×1728 建屏；native 不缩放时
  1080×1728 的帧被原样扫到 1880×3008 的 CRTC → **黑屏**（b424 日志
  `GetScreenActiveMode: screen[0] pixel[1080 * 1728]`）；
- b425 用 `display_probe_from_query` + client≠panel 强制缩放修掉了这条黑屏路径，
  但 3K 仍是性能不可用（80–129 ms/帧），1.5K 也有文字/缩放问题；
- 因此**发布只保留 1080p**；1.5K/3K 只作为实验性开关存在。

### 为什么不能修

- 不是“再调一下缩放/字体就能把 3K 修好”的问题：当前 GPU/softpipe/合成链在 3K 下
  性能与黑屏风险都不可接受；1.5K 的文字/缩放问题也没有解决；
- **把默认改回 1.5K/3K = 让发布镜像变慢或黑屏**；
- 本仓库只改默认与文档，不包含 b426+ 的显示改动（也没有验证过）。

### 修了会怎样

- 默认 1.5K → 文字/缩放异常、UI 观感问题；
- 默认 3K → **慢（8–12 fps）**；在旧 VDI/不完整实现或 probe 失效时为 **黑屏**；
- 如果只改默认值而不同步 `/system/etc/kpad_display_mode` / `display_manager_config.*.xml`
  / PID1 bind，还会出现“渲染尺寸与面板/密度不一致”的次级黑屏。

### 正确做法

- **发布 / 默认 / 唯一支持：1080p**（1080×1728，259 dpi，bilinear→1880×3008）；
- 构建脚本 `build/build_image_only.sh` 已把 `/system/etc/kpad_display_mode` 默认写
  `1080p`，并用 `oss1080` 断言 base dpi=259、mode=1080p；
- 1.5K/3K 开关可以保留用于实验，但**不要改默认、不要在发布说明里推荐**；
  不要因为“3K 更清晰”改默认；
- 若验证 3K：确保使用带 b425 probe 的 VDI，并做好黑屏回退（重启 / 改回 1080p）。

---

## 5. theme / wallpaper 的 `/data` 种子 + `/sys_prod/resource` bind

### 现象

- `wallpaperDefaultDir get failed!`（实测 `fail=24`）→ 默认壁纸找不到 → **黑壁纸/黑屏**；
- `themeId`（`theme_cfg.json`）为空 / 不对；主题不生效、图标/壁纸异常；
- `wallpaper_service` 的 `GetDefaultResDir` / `get default path failed` 反复失败。

### 根因

- wallpaper_service 读主题的 `home/manifest.json` / `lock/manifest.json`（
  `"image": {"src": "..."}`），再用 `GetCfgFiles("resource/themes/theme/")` 找主题根；
  该工具只搜 `/system:/chipset:/sys_prod:/chip_prod` 四个根；
- 本镜像的主题资源实际在 `/sys_prod/variant/region_comm/china/resource/themes`，
  **没有 `/sys_prod/resource`**（也没有 `/system/resource/themes`）→ 找不到默认主题资源；
- 主题数据在 `/data/service/el1/public/themes`：`a/b` A/B 槽（默认主题包在
  `<uid>/a/system`）、`theme_cfg.json`、per-uid `ThemeFormDatabase.db`（`container/` 只是字体容器）；
- `theme_cfg.json` 的键必须是 **`ohos.application.themeId`**（值 `"2"`）与
  **`const.product.software.version`**；写成 `theme`/`icon_id` 是错的
  （那是 theme manifest 的键），ThemeManager 不认，还可能让软件版本判断出错。

### 为什么不能修

- 这两个不是“多余文件/多余挂载”：`/sys_prod/resource` 是 wallpaper/ThemeManager 的
  配置策略搜索根；`/data/.../themes` 是当前主题数据的唯一来源；
- 清 `/data/service/el1/public/themes` 会删掉 A/B 主题与 theme_cfg → 主题/壁纸直接坏；
- 把 `theme_cfg.json` 的键改回 `theme`/`icon_id` 会让 ThemeManager 校验失败；
- 本环境没有可替代的“在线下载主题/壁纸”渠道。

### 修了会怎样

- 删/缺 `/data/service/el1/public/themes` → A/B 缺失、`theme_cfg` 缺失 →
  `wallpaperDefaultDir fail=24` → **黑壁纸/黑屏**；
- 缺 `/sys_prod/resource`（或挂载点）→ 同上（`GetCfgFiles` 找不到 `resource/themes/theme/`）；
- 把 `theme_cfg.json` 键写成 `theme`/`icon_id` 或删掉 `ohos.application.themeId` →
  主题应用 ID 读不到、ThemeManager 判定异常；
- 把 `/sys_prod/media/themes/Boundless.hwt` 当成壁纸来源来“修” → 没有用，
  wallpaper_service 不读它（它没有自动消费者；如要激活 HWT 需另找 IPC 入口）。

### 正确做法

- 保留 `/data/service/el1/public/themes` 的 A/B 槽、`theme_cfg.json`；
  不要清 `/data`、不要删 themes；
- `theme_cfg.json` 正确内容（示例）：
  ```json
  {
    "const.product.software.version": "<当前系统版本>",
    "ohos.application.themeId": "2"
  }
  ```
  `themeId` 的值用 `ohos.application.themeId`，不是 `themeId`/`theme`/`icon_id`；
- 镜像里 **`/sys_prod/resource` 必须存在**（挂载点要先在只读镜像里建好），并在启动时
  把 `/sys_prod/variant/region_comm/china/resource` bind（或直接 copy）过来；
  只读根上运行时 `mkdir` 会失败，所以**挂载点必须构建期预建**；
- 不要把 `/system/etc/wallpaper*.jpeg`（donor 默认图）当成“主题默认”来删；
- 核对：`ls /sys_prod/resource/themes/theme/default`、`grep -a "wallpaperDefaultDir get failed"`
  = 0、`theme_cfg.json` 含 `ohos.application.themeId`。

---

## 6. 环境缺失（不是 bug，但别误判）

- **`/system/bin/tr` 不存在**（本镜像/donor 都没有；toybox 未编 tr）→
  `... | tr '\n' ' '` 的输出恒为空；用 `sed ':a;N;$!ba;s/\n/ /g'` 代替。
- **`/system/bin/getprop` 不存在** → `getprop ...` 恒为空；用
  `/system/bin/param get <key>` 或读 `/system/etc/param/*.para`。
- 因为这两个缺失，日志里的 `themeId=`、`theme_dirs=`、`asound cards`、`/dev/snd`、
  camera/sensor 列表等**可能是假空**；不要据此判断“数据为空/缺文件”。

---

## 7. 一句话记住

> **不要修 OOBE，不要修真 DataShare，不要恢复锁屏，不要把默认改成 1.5K/3K，
> 不要清 themes / 改 theme_cfg 键 / 删 /sys_prod/resource。**
> 这些“bug”是当前能亮屏的承重墙；改动前请先读本文件与 `docs/STATUS.md` §0。
