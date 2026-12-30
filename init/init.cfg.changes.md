# init.cfg 相对 donor 的改动（语义比较）

基准：用户自备 HarmonyOS 7 donor 固件中的 `/system/etc/init.cfg`（OpenHarmony `init` 的 JSON 配置格式）。

本仓库的 `init/init.cfg` = 基准 + 下列改动。除此之外还有 JSON 排版整理（空格/换行），不改变语义。

## 1. import

- 基准：`['/etc/init.usb.cfg', '/etc/init.usb.configfs.cfg', '/vendor/etc/init.${ohos.boot.hardware}.cfg']`
- 本项目：`['/etc/init.usb.cfg', '/etc/init.usb.configfs.cfg', '/vendor/etc/init.kirin9000s.cfg']`

原因：DSU 根中没有 `ohos.boot.hardware` 参数，固定为 `kirin9000s` 才能挂载 donor 的 fstab。

## 2. jobs

### pre-init

- 新增：`mount_fstab_sp /vendor/etc/fstab.kirin9000s`
- 删除：`start watchdog_service`
- 删除：`mount_fstab_sp /vendor/etc/fstab.${ohos.boot.hardware}`

### boot

- 新增：`start kpad_boot_events`

## 3. services

### kpad_boot_events（新增）

```json
{
  "name": "kpad_boot_events",
  "path": [
    "/system/bin/kpad_boot_events.sh"
  ],
  "disabled": 1,
  "once": 1,
  "bootevents": [
    "bootevent.hdf_devmgr.ready",
    "bootevent.appspawn.started",
    "bootevent.renderservice.ready",
    "bootevent.bms.main.bundles.ready",
    "bootevent.appfwk.ready",
    "bootevent.account.ready",
    "bootevent.wms.ready",
    "bootevent.lockscreen.ready",
    "bootevent.launcher.ready",
    "bootevent.bootanimation.ready"
  ]
}
```

`disabled: 1` + `once: 1`：由 `boot` job 的 `start kpad_boot_events` 显式拉起；`bootevents` 为当前注册的 10 个系统启动事件。脚本本体见 `init/scripts/kpad_boot_events.sh`。

## 4. 为什么

- `start watchdog_service` 被删除：DSU 下没有该服务，保留会让 init 反复报错。
- 新增 `kpad_boot_events`：让 paramd/安装器能看到 HDF、AppSpawn、render_service、BMS、AppFwk、账号、WMS、锁屏、launcher、开机动画 10 个启动事件，并据此推进 OOBE/桌面。
