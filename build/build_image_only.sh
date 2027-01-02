#!/usr/bin/env bash
# Stage A: build the filesystem image only, uncompressed (low memory),
# with cache drops so the OOM killer leaves us alone.
set -euo pipefail
# b418: never pipe large `strings` output into `grep -q` here.  `grep -q` exits
# at the first match, strings gets SIGPIPE, and `pipefail` turns that into a
# random build failure (seen twice in b418 stage A).  Use `grep -c` (reads all
# input; same exit status, prints a count) on strings pipelines.
cd /root/kpad_work/kpad-port
sync; echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true
for t in vendor sys_prod chip_prod cust; do
  if [ -d "stage_new/$t/etc" ] && [ -d "stage_new/system/hm_roots/$t/etc" ]; then
    cp -a "stage_new/$t/etc/." "stage_new/system/hm_roots/$t/etc/" 2>/dev/null || true
  fi
done
# b393: the donor fstab mounts five partitions at paths that do not exist in
# this DSU root (/version /preload /patch_hw /log /misc).  An unmountable target
# leaves the Harmony boot in its "after boot" strong-auth state, which the lock
# screen renders as a 6-digit PIN request ("重启后需要输入密码") even though no
# credential is enrolled and no input device exists.  Move exactly those five
# mount points under /data; /usr /vendor /sys_prod /chip_prod /cust /data keep
# their current entries.  Idempotent, and both vendor copies are kept identical
# (the etc sync above only runs vendor -> hm_roots once per build).
python3 - <<'PYFSTAB393'
import pathlib, sys
FSTABS = ['stage_new/vendor/etc/fstab.kirin9000s',
          'stage_new/system/hm_roots/vendor/etc/fstab.kirin9000s']
MOVE = {'/version': '/data/version', '/preload': '/data/preload',
        '/patch_hw': '/data/patch_hw', '/log': '/data/log',
        '/misc': '/data/misc'}
BACK = {v: k for k, v in MOVE.items()}
KEEP = ['/usr', '/vendor', '/sys_prod', '/chip_prod', '/cust', '/data']
src = pathlib.Path(FSTABS[0])
lines = src.read_text().splitlines()
seen = set()
out = []
for line in lines:
    if line.startswith('#') or not line.strip():
        out.append(line)
        continue
    cols = line.split()
    if len(cols) < 3:
        out.append(line)
        continue
    if cols[1] in MOVE:
        seen.add(cols[1])
        old = ' ' + cols[1] + ' '
        if line.count(old) != 1:
            sys.exit('b393: fstab row is not clean: %r' % line)
        out.append(line.replace(old, ' ' + MOVE[cols[1]] + ' '))
    elif cols[1] in BACK:
        seen.add(BACK[cols[1]])
        out.append(line)
    else:
        out.append(line)
missing = sorted(set(MOVE) - seen)
if missing:
    sys.exit('b393: fstab has no mount row for %r' % missing)
text = '\n'.join(out) + '\n'
for f in FSTABS:
    pathlib.Path(f).write_text(text)
for line in text.splitlines():
    if line.startswith('#') or not line.strip():
        continue
    cols = line.split()
    if cols[1] in MOVE:
        sys.exit('b393: %s still points at %s' % (line, cols[1]))
    if cols[1] in KEEP:
        if not line.startswith('/dev/block/') or len(cols) < 5:
            sys.exit('b393: unexpected kept row: %r' % line)
for target in MOVE.values():
    if target not in text:
        sys.exit('b393: fstab lacks %s' % target)
for keep in KEEP:
    if ' ' + keep + ' ' not in text:
        sys.exit('b393: fstab lost the kept mount point %s' % keep)
print('b393: fstab mounts %s under /data; %s unchanged' % (sorted(MOVE), KEEP))
PYFSTAB393
# b394/b422: unified display resolution.  HISTORICAL: b422 made native (3K,
# 1880x3008, dpi 450) the default; the composer VDI then rendered at the panel
# size with no CPU upscale.  1080p (1080x1728, dpi 259) and 1.5K (1440x2304,
# dpi 345) stayed available as bind-mounted variants chosen by
# /data/service/el1/public/kpad/display_mode.
#
# 2027-01-01 OSS default change (DEFAULT ONLY; the rest of this script is still
# the b425 snapshot): the image default is now 1080p (1080x1728, 259 dpi,
# bilinear upscale to the 1880x3008 panel).  1.5K and 3K native remain optional
# via /data/service/el1/public/kpad/display_mode + reboot.  Reason: 3K/1.5K are
# slow or black on the current stack; 1080p is the stable combination.  See
# docs/FIVE_BUGS.md #4 -- DO NOT change the default back to native/1.5k.
#
# The base configs carry the 1080p 259 dpi; the variants (1080/15k/native) keep
# the logical vp size 668x1069.  PID1 (display_mode_bind) binds the matching
# variant over both copies when a non-1080p mode is selected; the composer VDI
# reads the same file.
python3 - <<'PYDISP394'
import pathlib, re, sys
base_files = [
    pathlib.Path('stage_new/system/etc/window/resources/display_manager_config.xml'),
    pathlib.Path('stage_new/sys_prod/etc/window/resources/display_manager_config.xml'),
    pathlib.Path('stage_new/system/hm_roots/sys_prod/etc/window/resources/display_manager_config.xml'),
]
sys_src = base_files[1].read_text()
if '<dpi>' not in sys_src or '<dpi>' not in base_files[0].read_text():
    sys.exit('b394: display_manager_config has no <dpi>')
variants = {'1080': 259, '15k': 345, 'native': 450}
outdir = base_files[0].parent
# 1.5k (1440x2304) and native (1880x3008) variant files live next to the system
# base and are derived from the sys_prod (superset) config so the K Pad cutout /
# rotation-policy / cast settings survive a bind over either copy.
for name, dpi in variants.items():
    text = re.sub(r'<dpi>\d+</dpi>', '<dpi>%d</dpi>' % dpi, sys_src)
    if 'buildInDefaultOrientation' in text:
        text = re.sub(r'<buildInDefaultOrientation>\d+</buildInDefaultOrientation>',
                      '<buildInDefaultOrientation>2</buildInDefaultOrientation>', text)
    else:
        text = text.replace('</dpi>', '</dpi>\n    <buildInDefaultOrientation>2</buildInDefaultOrientation>', 1)
    p = outdir / ('display_manager_config.%s.xml' % name)
    p.write_text(text)
    p.chmod(0o644)
# Base (default) = 1080p (259 dpi), each file keeps its own content
for f in base_files:
    own = f.read_text()
    if '<dpi>' not in own:
        sys.exit('b394: %s has no <dpi>' % f)
    own = re.sub(r'<dpi>\d+</dpi>', '<dpi>259</dpi>', own)
    if 'buildInDefaultOrientation' in own:
        own = re.sub(r'<buildInDefaultOrientation>\d+</buildInDefaultOrientation>',
                     '<buildInDefaultOrientation>2</buildInDefaultOrientation>', own)
    else:
        own = own.replace('</dpi>', '</dpi>\n    <buildInDefaultOrientation>2</buildInDefaultOrientation>', 1)
    f.write_text(own)
    f.chmod(0o644)
mode = pathlib.Path('stage_new/system/etc/kpad_display_mode')
mode.write_text('1080p\n')
mode.chmod(0o644)
# assertions
for name, dpi in variants.items():
    t = (outdir / ('display_manager_config.%s.xml' % name)).read_text()
    if '<dpi>%d</dpi>' % dpi not in t:
        sys.exit('b394: variant %s has wrong dpi' % name)
for f in base_files:
    if '<dpi>259</dpi>' not in f.read_text():
        sys.exit('b422/oss1080: base %s is not the 1080p 259 density' % f)
if mode.read_text().strip() != '1080p':
    sys.exit('oss1080: kpad_display_mode is not 1080p')
print('oss1080: display modes 1080p (259 dpi, default) / 1.5k (345 dpi) / native 3K (450 dpi); base files 259')
PYDISP394
# sync_partition_etc
# Controlled HDF display stack: init must not start or reset composer_host /
# allocator_host any more; paramd supervises both (tools/paramd/paramd.c).
# Idempotent, runs after the etc sync so both partition copies are covered.
python3 tools/strip_hdf_hosts.py
# Audit the sandbox bind lists against the staged /system, add the missing
# read-only system dirs (variant, framework, resource) idempotently, and keep
# /system/variant readable by the non-root renderer.  Runs after the etc sync.
python3 tools/patch_sandbox.py
# b368: SceneBoard's AppSpawn message carries zero permission bits in this
# DSU boot (all apps do), so the permission-gated theme/wallpaper mounts in
# appdata-sandbox.json are skipped and /data/themes never appears in its
# sandbox.  The bundle-specific "individual" entry always applies; give it the
# same read-only theme/wallpaper mounts the phone sandbox grants through
# ohos.permission.ACTIVATE_THEME_PACKAGE / THEME_SKIN / GET_WALLPAPER.
python3 - <<'PYS'
import json, pathlib, sys
p = pathlib.Path('stage_new/system/etc/sandbox/appdata-sandbox.json')
d = json.loads(p.read_text())
entry = None
for e in d.get('individual', []):
    if 'com.ohos.sceneboard' in e:
        entry = e['com.ohos.sceneboard'][0]
        break
if entry is None:
    sys.exit('appdata-sandbox.json has no com.ohos.sceneboard individual entry')
need = [
    ('/data/service/el1/public/themes/<currentUserId>/a/app', '/data/themes/a/app'),
    ('/data/service/el1/public/themes/<currentUserId>/b/app', '/data/themes/b/app'),
    ('/data/service/el1/public/themes/<currentUserId>/a/system', '/data/themes/a/system'),
    ('/data/service/el1/public/themes/<currentUserId>/b/system', '/data/themes/b/system'),
    ('/data/service/el1/public/themes/<currentUserId>/fa', '/data/themes/f'),
    ('/data/service/el1/public/themes/<currentUserId>/share', '/data/themes/s'),
    ('/data/service/el1/public/themes/<currentUserId>/a/skin', '/data/themes/a/skin'),
    ('/data/service/el1/public/themes/<currentUserId>/b/skin', '/data/themes/b/skin'),
    ('/data/service/el1/public/wallpaper/<currentUserId>', '/data/wallpaper'),
]
have = {(m.get('src-path'), m.get('sandbox-path')) for m in entry['mount-paths']}
missing = [x for x in need if x not in have]
if missing:
    sys.exit('SceneBoard individual sandbox lacks: %r' % (missing,))
print('sceneboard sandbox: theme/wallpaper individual mounts present (%d)' % len(need))
PYS
# b355: BMS reads its preinstall files as <root>/etc/app for each root returned
# by GetCfgDirList().  On this ROM const.cust.config_dir_layer is not set, so
# those roots are only /system:/chipset:/sys_prod:/chip_prod and the tablet
# variant directory is never scanned.  install_list_capability.json (and the
# default-permission list) exist only under platform/variant/tablet/base/etc/app,
# so BMS's installListCapabilities_ was empty: com.ohos.sceneboard's
# allowAppUsePrivilegeExtension could not be found, ProcessBundleInfoByPrivilege-
# Capability() logged "not allow use privilege extension" for its service and
# dataShare extensions and bm install returned 9568344
# (ERR_APPEXECFWK_PARSE_PROFILE_PROP_CHECK_ERROR).  The signature values in the
# list already match the HAP (cert fp 3B3B93... and app id 5765880207853062833),
# so the missing file lookup is the whole failure.  Put the two BMS files in
# the base layer that is always scanned.  Idempotent.
python3 - <<'PYC'
import pathlib, shutil, sys
base = pathlib.Path('stage_new/system/etc/app')
variant = pathlib.Path('stage_new/system/variant/tablet/base/etc/app')
for name in ('install_list_capability.json', 'install_list_permissions.json'):
    src, dst = variant / name, base / name
    if not src.is_file():
        print('missing tablet app config:', src); sys.exit(1)
    if not dst.is_file() or dst.read_bytes() != src.read_bytes():
        shutil.copyfile(src, dst); dst.chmod(0o644)
        print('app config: copied', src, '->', dst)
    else:
        print('app config: base copy already current:', dst)
PYC
python3 - <<'PYC'
import json, pathlib, sys
p = pathlib.Path('stage_new/system/etc/app/install_list_capability.json')
d = json.loads(p.read_text())
item = next((x for x in d.get('install_list', []) if x.get('bundleName') == 'com.ohos.sceneboard'), None)
if not item or not item.get('allowAppUsePrivilegeExtension') or \
        '5765880207853062833' not in item.get('app_signature', []) or \
        '3B3B93DAFBF8FAC3446F90DB8B75BA09FEDE28B0408564AB786B52B7B304D78E' not in item.get('app_signature', []):
    print('base install_list_capability.json lacks the sceneboard privilege entry:', item)
    sys.exit(1)
print('app config: base install_list_capability.json has sceneboard '
      'allowAppUsePrivilegeExtension=true with both matching signatures')
PYC
# Renderer screen type: the donor checks RSScreenCapability::type before
# ScreenCapabilityInit() replaces the 1/1921x1081 default with the HDI type=10
# and 1880x3008, so the built-in panel is classified EXTERNAL.  The reference
# private-mounted a rebuilt librender_service for this; our VDI always reports
# type 10, so forcing the internal branch is equivalent.  Verified, idempotent.
python3 tools/patch_renderer_screen_type.py
# Renderer ownership: init must not start its own sandboxed render_service next
# to paramd's direct /system/bin/render_service.real (rendsup in paramd.c).
# The definition stays in graphic.cfg with every other field untouched.  This
# init ignores "disabled": 1 on boot services (hiview, render_service), so the
# stop must come from "start-mode": "condition"; assert both are present.
python3 - <<'PYR'
import json, sys
d = json.load(open('stage_new/system/etc/init/graphic.cfg'))
st = [s for s in d.get('services', []) if s.get('name') == 'render_service']
if (len(st) != 1 or st[0].get('disabled') != 1 or
        st[0].get('start-mode') != 'condition'):
    print('graphic.cfg: render_service stop fields wrong:',
          [(s.get('name'), s.get('disabled'), s.get('start-mode')) for s in st])
    sys.exit(1)
print('graphic.cfg: render_service disabled=1 start-mode=condition '
      '(paramd rendsup owns the renderer)')
PYR
# The composer VDI is the only display component we own; keep the staged .so
# byte-identical to its source (40 flat VDI exports, reference parity).
bash tools/composer/build_vdi.sh
# refresh the splash binary used for the boot screen
aarch64-linux-gnu-gcc -O2 -static -o tools/splash tools/splash.c
install -m 0755 tools/splash stage_new/system/bin/splash
strings -a stage_new/system/bin/splash | grep -cF 'bootevent.bootanimation.ready' || { echo "splash lost the b406 bootanimation.ready param"; exit 1; }
strings -a stage_new/system/bin/splash | grep -cF 'bootevent.bootanimation.finished' || { echo "splash lost the b406 bootanimation.finished param"; exit 1; }
strings -a stage_new/system/bin/splash | grep -cF 'splash: param %s=%s' || { echo "splash lost the b406 param setter"; exit 1; }
# LCD evidence probe: one-shot read-only KMS enumeration + backlight/leds
# sysfs dump, launched by paramd (see lcd_probe/drm_probe_tick).  The logical
# brightness range file is the same contract as the OnePlus 13 reference.
aarch64-linux-gnu-gcc -O2 -static -o tools/drm_probe tools/drm_probe.c
install -m 0755 tools/drm_probe stage_new/system/bin/drm_probe
mkdir -p stage_new/system/etc/harmony-dsu
printf '65535\n' > stage_new/system/etc/harmony-dsu/backlight-logical-max
chmod 0644 stage_new/system/etc/harmony-dsu/backlight-logical-max
# b422: PID1's start_usb_adb() exec'd /system/etc/harmony-dsu/usb-adb.sh which
# has never existed in this image (the child only exited 127).  Ship a safe
# stub that refuses to start anything, and keep PID1's existence test + the
# /data/service/el1/public/kpad/enable_usb_adb opt-in gate.  No ADB exposure.
cat > stage_new/system/etc/harmony-dsu/usb-adb.sh <<'KPAD_USB_ADB'
#!/system/bin/sh
# b422: placeholder for the never-shipped USB/ADB setup script.  This image
# does not expose ADB: the helper only records that it was invoked and exits.
# A real script (FunctionFS + static adbd) must be added together with the
# /data/service/el1/public/kpad/enable_usb_adb opt-in marker.
echo "kpad usb-adb: no usb-adb script in this image (b422); ADB stays disabled"
exit 0
KPAD_USB_ADB
chmod 0755 stage_new/system/etc/harmony-dsu/usb-adb.sh
[ -x stage_new/system/etc/harmony-dsu/usb-adb.sh ] || { echo "b422: usb-adb.sh stub is not executable"; exit 1; }
# renderer: the wrapper only execs the real donor binary. The previous
# render_service.real was wrap_stdout whose REAL_BIN was itself, so the
# service exec'd in a loop and the donor renderer was never in the image.
musl-gcc -O2 -static -o tools/renderwrap/render_wrap tools/renderwrap/render_wrap.c
install -m 0755 tools/renderwrap/render_wrap stage_new/system/bin/render_service
install -m 0755 tools/renderwrap/render_service.real stage_new/system/bin/render_service.real
# hilogd: keep stderr so exit 21 is diagnosable. The wrapper only execs the
# real donor binary with the same argv/env/fds init gave it.
musl-gcc -O2 -static -o tools/hilogdwrap/hilog_wrap tools/hilogdwrap/hilog_wrap.c
install -m 0755 tools/hilogdwrap/hilog_wrap stage_new/system/bin/hilogd
install -m 0755 tools/hilogdwrap/hilogd.real stage_new/system/bin/hilogd.real
# keep the init wrapper + token-device shim in sync
if [ ! -f stage_new/system/bin/init.ohos.real ]; then
    cp -a stage_new/system/bin/init.ohos stage_new/system/bin/init.ohos.real
fi
musl-gcc -O2 -fPIC -shared -o tools/tokeninit/libtokendev.so tools/tokeninit/tokendev.c -ldl
install -m 0755 tools/tokeninit/libtokendev.so stage_new/system/lib64/libtokendev.so
musl-gcc -O2 -static -o tools/tokeninit/initwrap tools/tokeninit/initwrap.c
musl-gcc -O2 -static -o tools/tokenfix/tokenfix tools/tokenfix/tokenfix.c
install -m 0755 tools/tokenfix/tokenfix stage_new/system/bin/init.ohos
# PID1 bridge: build_image_only.sh does not run tools/build.sh, so rebuild it
# here; otherwise the image keeps the old init with the satrace/hilogtap probes.
aarch64-linux-gnu-gcc -O2 -static -o tools/dsu_init_kpad tools/dsu_init_kpad.c
install -m 0755 tools/dsu_init_kpad stage_new/system/bin/init
# appspawn: init starts /system/bin/appspawn, a static wrapper that injects
# the DSU preload chain (op13compat : desktop bridge : libappspawn_helper) and
# captures stdout/stderr, then execs the donor /system/bin/appspawn.real.
# The old build copied the real binary over the service path and the service
# never had a preload (and its cfg "env" array used the wrong object shape,
# so init logged "Failed to get env name failed!" and never started it).
if [ ! -f stage_new/system/bin/appspawn.real ]; then
    echo "appspawn.real (donor executable) is missing"; exit 1
fi
musl-gcc -O2 -static -o tools/appspawn/app_wrap tools/appspawn/app_wrap.c
install -m 0755 tools/appspawn/app_wrap stage_new/system/bin/appspawn
for needle in libop13compat.so libsamgr_desktop_bridge.so libappspawn_helper.z.so \
              /system/bin/appspawn.real /data/local/tmp/kpad-crash; do
    strings -a stage_new/system/bin/appspawn | grep -cF -- "$needle" || {
        echo "appspawn wrapper is stale (missing: $needle)"; exit 1; }
done
if cmp -s stage_new/system/bin/appspawn stage_new/system/bin/appspawn.real; then
    echo "appspawn wrapper is still the donor binary"; exit 1
fi
# Donor AppSpawn must skip SetSelinuxCon (no OHOS SELinux type on Android),
# its two appdata sandbox configs must have top-sandbox-switch OFF, and the
# Foundation activation call must be synchronous.  Each script asserts the
# donor build-id/symbol/instruction bytes and aborts the build on a mismatch.
python3 tools/appspawn/patch_appspawn_common.py
python3 tools/appspawn/patch_sandbox.py
python3 tools/appspawn/patch_sceneboard_activation.py
# b366: SceneBoard's MainAbility AttachAbilityThread failed with 2097177
# (CHECK_PERMISSION_FAILED) because the app process carried a synthetic
# per-pid token while AMS compared the bundle's recorded accessTokenId in
# JudgeSelfCalled/IsAppSelfCalled. Android Binder provides the real peer UID;
# patch those two self-call gates to compare UID instead of token.
python3 tools/patch_ams_self_called.py
# b361: BMS has no user 100 because accountmgr's BMS CreateNewUser was built
# out in b359 and BMS's own user creation waits behind its boot preinstall.
# BundleDataMgr::GetUserId then rejects user 100 ("user is not existed"),
# which breaks both the AMS StartHighestPriorityAbility home query
# (ImplicitQueryInfoByPriority -> "invalid userId: 100") and the bm dump used
# to derive SceneBoard's uid/access token.  Skip only that HasUserId branch.
python3 tools/bms/patch_bms_getuserid.py
python3 - <<'PYB'
import json
r = json.load(open('out/bms-patches.json'))
if r.get('state') not in ('patched', 'already patched') or \
        r.get('patch_address') != '0x214ae4' or r.get('after') != '0xd503201f':
    raise SystemExit('bms GetUserId patch report is wrong: %r' % (r,))
print('bms: GetUserId HasUserId branch is nop (%s)' % r['state'])
PYB
# SceneBoard identity reader (bm dump -> uid/token) and its per-user sandbox
# roots; kpad_install_desktop.sh calls both after a successful install.
musl-gcc -O2 -static -o tools/appspawn/kpad_scene_uid tools/appspawn/kpad_scene_uid.c
install -m 0755 tools/appspawn/kpad_scene_uid stage_new/system/bin/kpad_scene_uid
strings -a stage_new/system/bin/kpad_scene_uid | grep -c "accessTokenId" || {
    echo "kpad_scene_uid is stale (no accessTokenId fallback)"; exit 1; }
strings -a stage_new/system/bin/kpad_scene_uid | grep -c "expected-bundle" || {
    echo "kpad_scene_uid is stale (no optional expected-bundle argument)"; exit 1; }
# b381: optional expected-user makes the per-user uid range (uid/200000==user)
# the acceptance test; this is what exposes BMS's DEFAULT_USERID fallback.
strings -a stage_new/system/bin/kpad_scene_uid | grep -c "expected-user" || {
    echo "kpad_scene_uid is stale (no optional expected-user argument)"; exit 1; }
chmod 0755 stage_new/system/bin/kpad_prepare_scene_data.sh
sh -n stage_new/system/bin/kpad_prepare_scene_data.sh || {
    echo "prepare-scene-data syntax error"; exit 1; }
chmod 0755 stage_new/system/bin/kpad_after_activation.sh
sh -n stage_new/system/bin/kpad_after_activation.sh || {
    echo "after-activation watcher syntax error"; exit 1; }
# bootanimation wrapper: same binary with the desktop token bridge first
musl-gcc -O2 -static -o tools/wrap2/wrap3 tools/wrap2/wrap3.c
if [ -f stage_new/system/bin/bootanimation.real ]; then
    install -m 0755 tools/wrap2/wrap3 stage_new/system/bin/bootanimation
fi
# b425: (1) the donor sys_prod/media/themes assets were never staged, so
# ThemeManager had no theme (OpenHarmony default icons, no Huawei wallpaper);
# (2) bootanimation must not be auto-started by init at t=22, before the
# composer VDI exists (b424: started t=22, finished t=43, VDI loaded t=43.139);
# paramd's bootanim_tick starts it once the display is up.
python3 tools/patch_b425_bootanim_theme.py
for f in stage_new/sys_prod/media/themes/Boundless.hwt:8a3fee6abeb994693b0402dcda9fd9df09bb7c6626be56d6bb7434980bfe7af2 \
         stage_new/sys_prod/media/themes/wallpaperdefault.jpeg:6dc02f861ec586cc986890102ec1316715939064ebb22f514f84777658f85681 \
         stage_new/sys_prod/media/themes/wallpaperlockdefault.jpeg:6dc02f861ec586cc986890102ec1316715939064ebb22f514f84777658f85681; do
    path=${f%%:*}; want=${f##*:}
    got=$(sha256sum "$path" 2>/dev/null | cut -d' ' -f1)
    [ "$got" = "$want" ] || { echo "b425: theme asset $path missing or wrong sha ($got)"; exit 1; }
done
[ "$(stat -c %a stage_new/sys_prod/media)" = "755" ] || { echo "b425: /sys_prod/media mode is not 0755"; exit 1; }
[ "$(stat -c %a stage_new/sys_prod/media/themes)" = "755" ] || { echo "b425: /sys_prod/media/themes mode is not 0755"; exit 1; }
grep -qF '"start-mode": "condition"' stage_new/system/etc/init/bootanimation.cfg || {
    echo "b425: bootanimation is still auto-started by init"; exit 1; }
# logcatcher no longer taps hilogInput; rebuild so the image carries that.
# b355: it must also no longer run the fixed-colour drm_scanout self-test that
# painted the whole panel green ~81 s into every boot.
musl-gcc -O2 -static -o tools/logcatcher tools/logcatcher.c
install -m 0755 tools/logcatcher stage_new/system/bin/logcatcher
if strings -a stage_new/system/bin/logcatcher | grep -c "drm_scanout"; then
    echo "logcatcher still carries the green drm_scanout self-test"; exit 1
fi
# hdfprobe used to launch a second hilogd without init's OHOS_SOCKET_* fds,
# which unlinked/rebound the four hilog sockets and left stale files behind
# after the 6 s probe (HiLog errno 111).  Rebuild it with the probe removed;
# build_image_only.sh did not rebuild hdfprobe before, so the image carried
# the old binary.
musl-gcc -O2 -static -o tools/hdfprobe tools/hdfprobe.c
install -m 0755 tools/hdfprobe stage_new/system/bin/hdfprobe
# b368: the probe also used to start a second hdf_devmgr (re-publishing SA
# 5100) and a second hdf_devhost -i 8 (foreign composer_host), then kill
# them.  When the probe's hdf_devmgr died SAMGR removed SA 5100, so
# HDI::ServiceManager::Get() failed for SceneBoard's display-buffer
# allocator; its main thread spun, AppDfr froze it and AMS issued signal 9.
# The probe is now read-only.  Refuse to build if a host launcher creeps back.
if strings -a stage_new/system/bin/hdfprobe | grep -cE 'hdf_devmgr|/vendor/bin/hdf_devhost'; then
    echo "hdfprobe still launches an HDF host (SA 5100 / composer steal)"; exit 1
fi
for theme_file in description.json home/manifest.json lock/manifest.json; do
    if [ ! -f "stage_new/system/hm_roots/sys_prod/variant/region_comm/china/resource/themes/theme/default/$theme_file" ]; then
        echo "default theme resource missing in runtime sys_prod: $theme_file"; exit 1
    fi
done
# b374: the default theme's icon_id is 33300003 (Icon_00) and the launcher
# reads hw_launcher_default_workspace.json; anco_spec carries the product
# configuration.  These are the minimal sys_prod additions for the desktop.
for p in \
    "stage_new/system/hm_roots/sys_prod/variant/region_comm/china/resource/themes/theme/manifest.json" \
    "stage_new/system/hm_roots/sys_prod/variant/region_comm/china/resource/themes/icon/Icon_00/manifest.json" \
    "stage_new/system/hm_roots/sys_prod/variant/region_comm/china/resource/themes/icon/Icon_00/icons/com.huawei.hmos.calculator" \
    "stage_new/system/hm_roots/sys_prod/variant/region_comm/china/etc/hw_launcher_default_workspace.json" \
    "stage_new/system/hm_roots/sys_prod/anco_spec/hw_product/etc/component_version.txt"; do
    if [ ! -e "$p" ]; then
        echo "b374 minimal sys_prod resource missing: $p"; exit 1
    fi
done
# These paths were created with the extraction umask 077 in some worktrees.
# The theme manager (uid 3817) and launcher must traverse them; normalize the
# mode every build so a copy can never reintroduce 0700 directories.
chmod -R a+rX \
    stage_new/system/hm_roots/sys_prod/anco_spec \
    stage_new/system/hm_roots/sys_prod/variant/region_comm/china/etc \
    stage_new/system/hm_roots/sys_prod/variant/region_comm/china/resource/themes/icon
python3 - <<'PYR'
import json
a = json.load(open('stage_new/system/hm_roots/sys_prod/variant/region_comm/china/resource/themes/theme/manifest.json'))
default = None
for cat in a:
    for item in cat.get('dir', []):
        if item.get('theme') == 'default':
            default = item
if not default or default.get('icon_id') != '33300003':
    raise SystemExit('theme manifest does not map default to icon_id 33300003: %r' % default)
print('b374: default theme maps to Icon_00 (33300003); minimal sys_prod resources present')
PYR
# hilogtap is retired: hilogd owns /dev/unix/socket/hilogInput
rm -f stage_new/system/bin/hilogtap
# regenerate the service data-directory list shipped in the image
python3 - <<'PYP'
import json, pathlib
src = pathlib.Path('/root/kpad_work/kpad_port_dirs.json')
if src.exists():
    d = json.loads(src.d_text() if hasattr(src,'d_text') else src.read_text())
PYP
# patch_samgr: make the token-type query always answer TOKEN_NATIVE, so service
# registration no longer depends on the absent accesstoken kernel module.
python3 - <<'PYP'
import struct, pathlib
p = pathlib.Path('stage_new/system/bin/samgr')
d = bytearray(p.read_bytes())
foff = 0xac8b0 + (0xae600 - 0xad8b0)
want = struct.pack('<II', 0x52800020, 0xd65f03c0)   # mov w0,#1 ; ret
if d[foff:foff+8] != want:
    d[foff:foff+8] = want
    p.write_bytes(d)
    print('samgr token-type stub patched')
else:
    print('samgr already patched')
PYP
# refresh the access-token interposer (the kernel token module does not exist here)
# b362: InitHapToken must fill its AccessTokenIDEx output (atoken_synth.S);
# returning 0 with a zero token made BMS store accessTokenIdEx=0 for every
# bundle, so AppSpawn's SetAppAccessToken rejected every spawn with 0xd00000e
# ("token type -1 is invalid").  Without this, all spawns fail even with a
# perfect token interposer.
musl-gcc -O2 -fPIC -c -o tools/atoken/atoken_self.o tools/atoken/atoken_self.c
musl-gcc -O2 -fPIC -shared -nostdlib -o tools/atoken/libatokenhook.so \
    tools/atoken/atoken.S tools/atoken/atoken_wide.S tools/atoken/atoken_synth.S \
    tools/atoken/atoken_self.o
install -m 0755 tools/atoken/libatokenhook.so stage_new/system/lib64/libatokenhook.so
for sym in _ZN4OHOS8Security11AccessToken14AccessTokenKit12InitHapTokenERKNS1_13HapInfoParamsERNS1_15HapPolicyParamsERNS1_15AccessTokenIDExERNS1_18HapInfoCheckResultE \
           _ZN4OHOS8Security11AccessToken14AccessTokenKit12InitHapTokenERKNS1_13HapInfoParamsERNS1_15HapPolicyParamsERNS1_15AccessTokenIDExE \
           _ZN4OHOS8Security11AccessToken14AccessTokenKit14UpdateHapTokenERNS1_15AccessTokenIDExERKNS1_19UpdateHapInfoParamsERKNS1_15HapPolicyParamsERNS1_18HapInfoCheckResultE; do
    nm --defined-only stage_new/system/lib64/libatokenhook.so | grep -q " $sym\$" || {
        echo "atokenhook missing InitHapToken stub $sym"; exit 1; }
done
nm stage_new/system/lib64/libatokenhook.so | grep -q " __kpad_fill_hap_token\$" || {
    echo "atokenhook is stale: synthetic HAP token filler missing"; exit 1; }
# refresh the Huawei-ioctl interposer and its consumer
musl-gcc -O2 -fPIC -shared -o tools/iohook/libiohook.so tools/iohook/iohook.c
install -m 0755 tools/iohook/libiohook.so stage_new/system/lib64/libiohook.so
# b357: the ported OnePlus 13 codesign/install permissive layer, appended to
# sa_main's LD_PRELOAD chain (tools/sawrap/sa_wrap.c).  installs/foundation are
# init services with uid installs(3060)/foundation(5523), so the reference
# root-only dsu_registered_service() gate cannot match; the libraries identify
# the exact sa_main profile from /proc/self/cmdline instead.  They make the
# donor CodeSignUtils EnforceCodeSignForApp* calls return 0 (the Android
# kernel has no fs-verity/code-sign ioctls: ret -770 -> "verify code signature
# failed" 9568393) and make HapFileRestorecon a no-op (no OHOS SELinux labels).
musl-gcc -O2 -fPIC -shared -o tools/codesign/libdsu_codesign_permissive.so \
    tools/codesign/dsu_codesign_permissive.c -ldl
install -m 0755 tools/codesign/libdsu_codesign_permissive.so \
    stage_new/system/lib64/libdsu_codesign_permissive.so
musl-gcc -O2 -fPIC -shared -o tools/codesign/libdsu_install_permissive.so \
    tools/codesign/dsu_install_permissive.c -ldl
install -m 0755 tools/codesign/libdsu_install_permissive.so \
    stage_new/system/lib64/libdsu_install_permissive.so
for sym in InPermissiveMode EnableKeyInProfile EnforceCodeSignForAppWithPluginId \
           EnforceCodeSignForAppWithOwnerId EnforceCodeSignForFile; do
    nm -D --defined-only tools/codesign/libdsu_codesign_permissive.so | \
        grep -q "$sym" || { echo "codesign permissive missing $sym"; exit 1; }
done
nm -D --defined-only tools/codesign/libdsu_install_permissive.so | \
    grep -q HapFileRestorecon || { echo "install permissive missing HapFileRestorecon"; exit 1; }
# b376: first-boot user-100 preinstall must not block on the el5 file-key SA.
for sym in El5FilekeyManagerKit14GenerateAppKey El5FilekeyManagerKit18GenerateGroupIDKey \
           El5FilekeyManagerKit12DeleteAppKey El5FilekeyManagerKit16DeleteGroupIDKey; do
    nm -D --defined-only tools/codesign/libdsu_install_permissive.so | grep -q "$sym" || {
        echo "install permissive missing el5 shim $sym"; exit 1; }
done
strings -a tools/codesign/libdsu_install_permissive.so | grep -c "el5 %s unsupported" || {
    echo "install permissive is stale (no el5 fail-fast log)"; exit 1; }
musl-gcc -O2 -static -o tools/sawrap/sa_wrap tools/sawrap/sa_wrap.c
install -m 0755 tools/sawrap/sa_wrap stage_new/system/bin/sa_main
grep -qF 'libkpad_input_compat.so' tools/sawrap/sa_wrap.c || {
    echo "sa_wrap does not preload libkpad_input_compat.so"; exit 1; }
strings -a stage_new/system/bin/sa_main | grep -cF 'libkpad_input_compat.so' || {
    echo "sa_main (sa_wrap) lost the b404 input compat preload"; exit 1; }
# op13compat: the PJZ110 bring-up service scope/registry, bm foreground interpose
# and AppSpawn token/keepcaps passthrough, ported into this image. The library is
# appended to the sa_main LD_PRELOAD chain above; the registry tool is the
# reference dsu_native_registry with the paths moved under /metadata/gsi/dsu.
musl-gcc -O2 -fPIC -shared -fno-omit-frame-pointer -o tools/op13compat/libop13compat.so tools/op13compat/op13compat.c -ldl
install -m 0755 tools/op13compat/libop13compat.so stage_new/system/lib64/libop13compat.so
for sym in SetSelfTokenID GetSelfTokenID getprocpid setresuid prctl abort \
           __assert_fail __stack_chk_fail dup2 \
           _ZNSt3__h22__libcpp_verbose_abortEPKcz \
           _ZN4OHOS8Security11AccessToken14AccessTokenKit16GetTokenTypeFlagEj \
           _ZN4OHOS8PowerMgr14PowerMgrClient10IsScreenOnEb \
           _ZN4OHOS7Sensors16SensorAgentProxy8SetBatchERK17SensorDescriptionPK10SensorUserll; do
    nm -D --defined-only stage_new/system/lib64/libop13compat.so | grep -q " $sym\$" || {
        echo "op13compat missing $sym"; exit 1; }
done
strings -a stage_new/system/lib64/libop13compat.so | grep -c "IsScreenOn -> true" || {
    echo "op13compat is stale (no panel-on compatibility hook)"; exit 1; }
strings -a stage_new/system/lib64/libop13compat.so | grep -c "app token synthesized for zero spawn token" || {
    echo "op13compat is stale (no zero spawn-token fallback)"; exit 1; }
strings -a stage_new/system/lib64/libop13compat.so | grep -c "app token from recorded bundle identity" || {
    echo "op13compat is stale (no recorded bundle identity)"; exit 1; }
# b404: kpad input compatibility preload for multimodalinput (MMI).
# Donor libinput rejects the touch device when an optional ABS axis has
# minimum == maximum (reference OnePlus 13 fix: pjz110_input_compat.c); MMI's
# LibinputAdapter reports OnDeviceAdded for event2 but never opens it, so there
# is no /dev/input fd and touch is dead.  libkpad_input_compat.so interposes
# libevdev_new_from_fd (resolved through dlopen("libevdev.z.so") because MMI
# loads libevdev RTLD_LOCAL) and, only in the multimodalinput process, disables
# the NVTCapacitive* axes that report min==max==0 while keeping the position /
# slot / tracking / tool-type axes.  It is appended to sa_main's LD_PRELOAD
# chain in tools/sawrap/sa_wrap.c.
musl-gcc -O2 -fPIC -shared -I tools/composer/inc -o tools/input_compat/libkpad_input_compat.so \
    tools/input_compat/input_compat.c -ldl
install -m 0755 tools/input_compat/libkpad_input_compat.so \
    stage_new/system/lib64/libkpad_input_compat.so
nm -D --defined-only stage_new/system/lib64/libkpad_input_compat.so | grep -q ' T libevdev_new_from_fd$' || {
    echo "input compat missing libevdev_new_from_fd interposer"; exit 1; }
for needle in "kpad-input-compat b404" "NVTCapacitiveTouchScreen" "libevdev.z.so" \
              "DISABLED" "no_input_compat" "input_compat.log" "libevdev_enable_property" "INPUT_PROP_DIRECT" \
              "call pid=%d comm=%s fd=%d" "mmi=%d optout=%d" "direct_prop=%d(bit1)" "enable ABS_X=%d ABS_Y=%d BTN_TOUCH=%d"; do
    strings -a stage_new/system/lib64/libkpad_input_compat.so | grep -cF -- "$needle" || {
        echo "input compat is stale (missing: $needle)"; exit 1; }
done
# b416: libiohook must preserve errno.  The old interposer wrote
# errno = -syscall_return (= EPERM) for every failed ioctl, which is why
# libevdev_new_from_fd returned -1 in MMI and hid the real error.
grep -qF 'return (int)syscall(SYS_ioctl, fd, req, arg);' tools/iohook/iohook.c || {
    echo "b416: libiohook still clobbers ioctl errno"; exit 1; }
# b416: the input compat library recovers when libevdev_new_from_fd fails in
# MMI (reopen the node / synthesise the device from sysfs) instead of leaving
# the touch panel dead; raw ioctl diagnostics keep the true errno.
for needle in "b416 FAIL" "b416 REOPEN" "b416 SYNTH" "raw_ver=%d/%d" \
              "attach_fd failed" "capabilities/key" "properties"; do
    strings -a stage_new/system/lib64/libkpad_input_compat.so | grep -cF -- "$needle" || {
        echo "input compat b416 recovery is stale (missing: $needle)"; exit 1; }
done
# b422: the MMI udev shim's tag pass reads EV/ABS/KEY/REL/PROP from the event
# node's uevent, which never carries them, so libinput drops every device as
# "not tagged as supported input device".  input_compat now answers the
# ID_INPUT* queries from the real evdev capabilities and logs whether
# libinput_path_add_device accepted the node.
nm -D --defined-only stage_new/system/lib64/libkpad_input_compat.so | grep -q ' T libinput_path_add_device$' || {
    echo "b422: input compat has no libinput_path_add_device interposer"; exit 1; }
nm -D --defined-only stage_new/system/lib64/libkpad_input_compat.so | grep -q ' T udev_device_get_property_value$' || {
    echo "b422: input compat has no udev_device_get_property_value interposer"; exit 1; }
for needle in "b422 udev-tags dev=" "b422 udev-prop %s=1 (synthesized" "b422 libinput_path_add_device path=" \
              "b422 dev=%s libevdev abs ABS_X=" "ID_INPUT_TOUCHSCREEN" "ID_INPUT_SWITCH"; do
    strings -a stage_new/system/lib64/libkpad_input_compat.so | grep -cF -- "$needle" || {
        echo "b422: input compat tag/acceptance diagnostics are stale (missing: $needle)"; exit 1; }
done
# b363/b364: app crash capture, honest abort caller attribution, PAC-aware
# frame decoding, getprocpid fallback and post-exec app-token recovery must be
# in the library.
for needle in "KpadCrash: signal=" "KpadCrash: ctx pid=" "KpadCrash: pc_site=" \
              "KpadCrash: fp[" "ret_raw=" "app token restored after exec" \
              "GetTokenTypeFlag(0) in app" "app env: pid=" \
              "getprocpid: real=" "source=" "dev_perms[" "uidgid=%u:%u"; do
    strings -a stage_new/system/lib64/libop13compat.so | grep -cF -- "$needle" || {
        echo "op13compat is stale (missing: $needle)"; exit 1; }
done
musl-gcc -O2 -static -o tools/op13compat/op13compat_registry tools/op13compat/op13compat_registry.c
install -m 0755 tools/op13compat/op13compat_registry stage_new/system/bin/op13compat_registry
# DSU account bring-up (0 + 100).  The preloaded DSO is listed in sa_main's
# LD_PRELOAD chain (tools/sawrap/sa_wrap.c); it self-gates on the accountmgr
# profile and supplies the software SHA-512 digest + credentialless unlock.
# The donor libaccountmgr is patched from the pristine copy, never in place.
musl-gcc -O2 -fPIC -shared -o tools/account_bootstrap/libdsu_account_bootstrap.so \
    tools/account_bootstrap/account_bootstrap.c -ldl
install -m 0755 tools/account_bootstrap/libdsu_account_bootstrap.so \
    stage_new/system/lib64/libdsu_account_bootstrap.so
# b360: uid 3058 cannot traverse /metadata, so the activation gate is also
# released in the account directory and the bootstrap must poll it.
strings -a stage_new/system/lib64/libdsu_account_bootstrap.so | grep -c "b375-account-gate-retry" || { echo "account bootstrap is stale (build id)"; exit 1; }
strings -a stage_new/system/lib64/libdsu_account_bootstrap.so | grep -c "\.dsu-activate-gate" || { echo "account bootstrap is stale (no account-dir gate)"; exit 1; }
strings -a stage_new/system/lib64/libdsu_account_bootstrap.so | grep -c "DSU native peer identity" || { echo "account bootstrap is stale (no peer identity probe)"; exit 1; }
python3 tools/account_bootstrap/patch_accountmgr.py
python3 - <<'PYN'
import json
report = json.load(open('out/account-bootstrap-patches.json'))
bms = report.get('bms_create') or {}
if bms.get('trampoline') != '0x19d2b0' or bms.get('target') != '0xc6524' or \
        bms.get('after') != '00008052c0035fd6':
    raise SystemExit('accountmgr BMS CreateNewUser stub missing: %r' % (bms,))
PYN
# OnePlus 13 token bridge for bm (libsamgr_desktop_bridge.so).  The donor source
# is C++ but only forwards donor libc++ std::string by reference; this image has
# no aarch64-musl libc++ toolchain, so <string>/<vector> are satisfied by the
# minimal declarations in tools/op13compat/include.  Exported names are the
# donor's explicit itanium asm labels and the result links only musl libc.
musl-gcc -x c++ -std=c++17 -O2 -fPIC -shared -fno-exceptions -fno-rtti \
    -fno-threadsafe-statics -nostdinc++ -I tools/op13compat/include \
    -o tools/op13compat/libsamgr_desktop_bridge.so \
    tools/op13compat/samgr_dsu_token_bridge.cpp -ldl
install -m 0755 tools/op13compat/libsamgr_desktop_bridge.so stage_new/system/lib64/libsamgr_desktop_bridge.so
# b360: accountmgr (uid 3058) sees the account-directory boot proof, not the
# metadata markers; the bridge must use it when certifying accountmgr's token.
strings -a stage_new/system/lib64/libsamgr_desktop_bridge.so | grep -c "account/\.dsu-boot-proof" || { echo "token bridge is stale (no account boot proof)"; exit 1; }
# b372: application caller UIDs resolve to their same-boot BMS token even when
# the binder carries 0, the UID, or an inherited/synthetic token, and every
# decision is recorded in the world-writable log directory for the next boot.
for needle in "token-bridge.log" "app-priority" "app-token" "no-identity" "hmos7-display"; do
    strings -a stage_new/system/lib64/libsamgr_desktop_bridge.so | grep -cF -- "$needle" || {
        echo "token bridge is stale (missing: $needle)"; exit 1; }
done
nm -D --defined-only stage_new/system/lib64/libsamgr_desktop_bridge.so | \
    grep -q " _ZN4OHOS11IPCSkeleton13GetCallingUidEv\$" || { echo "token bridge lost CallingUid"; exit 1; }
# desktop_client drives bm/aa in the launcher namespace; its defaults are the
# bridge first and libop13compat second, matching the OnePlus 13 installers.
musl-gcc -O2 -static -o tools/op13compat/desktop_client tools/op13compat/desktop_client.c
install -m 0755 tools/op13compat/desktop_client stage_new/system/bin/desktop_client
# crash capture: first preload for the renderer paramd launches directly.
# A fatal signal writes PC/LR/SP/FP, the pc/lr/sp/fp maps lines and an FP
# backtrace to /dev/render-crash.log and exits 195 instead of letting OHOS
# musl's sigchain rethrow.  SIGSEGV/SIGBUS/SIGABRT are installed directly at
# kernel level; SIGILL is only put in the sigchain user slot, because
# libcrypto's OPENSSL_cpuid_setup() owns a temporary SIGILL probe handler and
# the b344 kernel override made it exit 195 one second into startup.
musl-gcc -O2 -fPIC -shared -fno-omit-frame-pointer -o tools/segv/libsegvguard.so tools/segv/segv_guard.c -ldl
install -m 0755 tools/segv/libsegvguard.so stage_new/system/lib64/libsegvguard.so
# b387: the renderer's kms_swrast imports donor dma-bufs into mediatek-drm and
# then CPU-maps the imported GEM object.  mediatek-drm leaves the imported
# object's CPU cookie NULL, so that mmap faults with SIGBUS at the first write
# (the b386 crash).  The preload remembers each imported dma-buf fd and makes
# kms_swrast's MAP_DUMB+mmap use a direct mmap of the dma-buf fd instead.
musl-gcc -O2 -fPIC -shared -s -Wall -Wextra -mno-outline-atomics \
    -o tools/gpumapfix/libgpumapfix.so tools/gpumapfix/gpumapfix.c
install -m 0755 tools/gpumapfix/libgpumapfix.so stage_new/system/lib64/libgpumapfix.so
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "mmap redirect handle=" || { echo "gpumapfix preload has no mmap redirect"; exit 1; }
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "import drm_fd=" || { echo "gpumapfix preload has no import trace"; exit 1; }
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "b394-fhd" || { echo "gpumapfix preload has no build id"; exit 1; }
readelf -d stage_new/system/lib64/libgpumapfix.so | grep -q 'NEEDED.*libc.so' || { echo "gpumapfix preload is not musl"; exit 1; }
aarch64-linux-gnu-nm -D --defined-only stage_new/system/lib64/libgpumapfix.so | grep -q ' mmap$' || { echo "gpumapfix preload does not interpose mmap"; exit 1; }
aarch64-linux-gnu-nm -D --defined-only stage_new/system/lib64/libgpumapfix.so | grep -q ' drmPrimeFDToHandle$' || { echo "gpumapfix preload does not interpose drmPrimeFDToHandle"; exit 1; }
aarch64-linux-gnu-nm -D --defined-only stage_new/system/lib64/libgpumapfix.so | grep -q ' drmIoctl$' || { echo "gpumapfix preload does not interpose drmIoctl"; exit 1; }
# b389: passive native-window trace (FrameBuffer producer request/flush path).
for sym in CreateNativeWindowFromSurface NativeWindowRequestBuffer NativeWindowFlushBuffer NativeWindowCancelBuffer eglSwapBuffers eglQuerySurface eglCreateWindowSurface; do
    aarch64-linux-gnu-nm -D --defined-only stage_new/system/lib64/libgpumapfix.so | grep -q " $sym\$" || {
        echo "gpumapfix preload lacks the native-window trace symbol $sym"; exit 1; }
done
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "nw trace ready" || { echo "gpumapfix preload lacks the nw trace"; exit 1; }
# b391: the trace must report the resolved egl pointers and fail open (no hard
# error when a dlsym was missed), and Region must be logged as rects+count.
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "nw trace real req=" || { echo "gpumapfix preload lacks the resolved-pointer trace line"; exit 1; }
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "REAL MISSING" || { echo "gpumapfix preload lacks the missing-real log"; exit 1; }
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "nw flush region rects=" || { echo "gpumapfix preload still logs the Region as four ints"; exit 1; }
strings -a stage_new/system/lib64/libgpumapfix.so | grep -cF "egl create win n=" || { echo "gpumapfix preload lacks the EGL window-surface trace"; exit 1; }
# paramd carries the 60 s registry + nativetoken.json tick, so rebuild it here
( cd tools/paramd && musl-gcc -O2 -static -I ../composer/inc -o paramd paramd.c )
install -m 0755 tools/paramd/paramd stage_new/system/bin/paramd
strings -a stage_new/system/bin/paramd | grep -c "b425" || { echo "paramd is stale (build id)"; exit 1; }
# b422: the raw touchscreen event stream, the brightness change sampler and
# the auto-brightness default-off write must all be in the staged paramd.
for needle in "touch-raw: reading %s (%s) raw input_event stream" \
              "touch-raw: events=%llu (abs=%llu syn=%llu key=%llu btn_touch=%llu)" \
              "touch-raw: FIRST event t=%ld type=%d code=%d value=%d" \
              "no_touch_raw" \
              "bright: backlight %d -> %d (delta %+d, change #%d) t=%ld" \
              "settings.display.auto_screen_brightness=0 written to %s" \
              "settings.display.auto_screen_brightness" "auto_brightness_on" \
              "guide: disabling com.huawei.hmos.hwstartupguide via bm" \
              "oobe: SceneBoard/guide decision line:" \
              "disable_startupguide" "keep_startupguide" \
              "bootanim: waiting for display (vdi_loaded=" "bootanim: skipped (no_bootanim)" \
              "bootanim: exited code=%d signal=%d after %lds" "no_bootanim" \
              "composer-stats.log"; do
    strings -a stage_new/system/bin/paramd | grep -cF -- "$needle" || {
        echo "b422: paramd lost a touch-raw/brightness diagnostic ($needle)"; exit 1; }
done
# b424: Wi-Fi/Bluetooth nodes + net/key diagnostics and the volume-key evidence.
for needle in "net: wlan0 present address=%s" \
              "net: hci0 present address=%s" \
              "net: rfkill unblock wlan rc=%d out=%s" \
              "net: ip link set wlan0 up rc=%d out=%s" \
              "net: wlan0=%d phy0=%d /dev/rfkill=%d /dev/wmtWifi=%d /dev/stpbt=%d /dev/hwbt=%d hci0=%d" \
              "periph-node: /dev/hwbt -> /dev/stpbt symlink" \
              "/dev/wmtWifi" "/dev/stpbt" "/dev/rfkill" \
              "key-raw: KEY code=%d (%s) value=%d node=%s" \
              "key-raw: reading %d key node(s)" \
              "key-sub: volume key subscribe attempts=%d ok=%d fail=%d" \
              "init.log" "net-kmsg.log"; do
    strings -a stage_new/system/bin/paramd | grep -cF -- "$needle" || {
        echo "b424: paramd lacks a wifi/bt/key diagnostic ($needle)"; exit 1; }
done
strings -a stage_new/system/bin/paramd | grep -cF "watcher notify pid=%d id=%u %s=%s" || { echo "b418: paramd lost watcher change notifications"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "bootevent: all %u init.cfg bootevents true -> set bootevent.boot.completed=true (b418)" || { echo "b418: paramd lost bootevent completion"; exit 1; }
# b417: the kbase handshake probe runs once from paramd, after PID1 has loaded
# the GPU closure.  It is a static musl binary; the renderer is still softpipe.
musl-gcc -O2 -static -Wall -Wextra -o tools/gpuprobe/kbase_probe tools/gpuprobe/kbase_probe.c
install -m 0755 tools/gpuprobe/kbase_probe stage_new/system/bin/kbase_probe
strings -a stage_new/system/bin/kbase_probe | grep -cF "RESULT kbase=" || { echo "b417: kbase_probe lacks RESULT"; exit 1; }
strings -a stage_new/system/bin/kbase_probe | grep -cF "kbase: version=%u.%u flavour=%s (UAPI)" || { echo "b417: kbase_probe lacks UAPI version log"; exit 1; }
strings -a stage_new/system/bin/kbase_probe | grep -cF "cpu write/read back" || { echo "b417: kbase_probe lacks mmap CPU test"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu-probe.log" || { echo "b417: paramd has no gpu probe log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu-probe: exit=%d log=%s" || { echo "b417: paramd has no gpu probe runner log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu-egl-probe.log" || { echo "b419: paramd has no EGL probe log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu-egl-probe: exit=%d ok=%d panfrost=%d pass=%d log=%s" || { echo "b420: paramd has no EGL probe runner"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu-egl-probe: skipped (no_gpu)" || { echo "b419: paramd has no EGL probe no_gpu gate"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "PAN_KMOD_RESTRICT_TO_BACKENDS" || { echo "b419: paramd does not force kbase Panfrost"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "OHOS_MESA_PANFROST" || { echo "b419: paramd does not set the Panfrost switch"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "mesa_soft" || { echo "b419: paramd has no softpipe fallback flag"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "rendsup: started render_service pid=%d direct %s gpu=%s" || { echo "b419: paramd has no renderer gpu mode log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu fallback -> mesa26.1 softpipe reason=%s" || { echo "b420: paramd has no dual-Mesa fallback log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "/system/lib64/kpad-mesa-26.3" || { echo "b420: paramd does not know the 26.3 dir"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "(Panfrost)" || { echo "b420: paramd does not verify Panfrost in the probe log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "gpu-egl-probe: exit=%d ok=%d panfrost=%d pass=%d log=%s" || { echo "b420: paramd lacks Panfrost probe acceptance"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "mali0: node %u:%u matches %s" || { echo "b420: paramd has no mali0 sysfs check"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "mali0: node %u:%u created/rebuilt from %s" || { echo "b420: paramd has no mali0 rebuild log"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "mmi: t=%ld pid=%ld uid=%ld gid=%ld ld_preload_has_input_compat=%d maps_has_input_compat=%d input_fds=%d" || { echo "b420: paramd has no periodic MMI maps/fd check"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "input_compat.log" || { echo "b420: paramd has no input_compat.log mirror item"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "mmi: pid=%ld uid=%ld input_fds=%d" || { echo "paramd lost the b400 MMI restart watchdog"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "input-cap: %s node=%s name=%s" || { echo "paramd lost the b405 ioctl input caps dump"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "ld_preload_has_input_compat=%d maps_has_input_compat=%d" || { echo "paramd lost the b405 MMI preload proof"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "bootevent: completed=%d bootanimation.started=%d" || { echo "paramd lost the b406 bootevent summary"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "modules: loaded=%d modules.load=%d" || { echo "paramd lost the b406 module summary"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "battery: %s type=%s present=%s" || { echo "paramd lost the b406 read-only power_supply dump"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "keys=%d vol_down(114)=%d" || { echo "paramd lost the b406 key-code dump"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "input_compat: log pre-created 0666" || { echo "paramd lost the b407 input_compat log pre-create"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "periph-node: %s created %u:%u 0666" || { echo "paramd lost the b408 peripheral node creation"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "audio: asound_cards=%d dev_snd=%d audio_server=%d audio_host=%d" || { echo "paramd lost the b409 audio diagnostics"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "/dev/sensorhub -> /dev/hf_manager symlink" || { echo "paramd lost the b411 sensorhub bridge symlink"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "params: rotation-related entries=%d" || { echo "paramd lost the b412 rotation param diagnostics"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "created %u:%u 0666 (video4linux)" || { echo "paramd lost the b412 /dev/video node creation"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "created %u:%u 0666 (sound)" || { echo "paramd lost the b409 /dev/snd node creation"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "modules: proc_modules=%d vibrator=%d" || { echo "paramd lost the b408 /proc/modules presence ledger"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "repaired %04o %u:%u -> 0666 0:6696" || { echo "paramd still repairs input nodes to 0660"; exit 1; }
grep -qF 'input_caps_tick();' tools/paramd/paramd.c || { echo "paramd does not call input_caps_tick"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "datashare: 1050 (BMS not ready) still present" || { echo "paramd lost the b401 DataShare 1050 fallback"; exit 1; }
grep -qF 'datashare_tick();' tools/paramd/paramd.c || { echo "paramd does not call datashare_tick"; exit 1; }
# b401: SA 1301 must be held until BMS is ready (reference boot order)
grep -qF 'bms_open_sa1301_gate' stage_new/system/bin/kpad_install_desktop.sh || { echo "installer lost the b401 BMS-ready SA 1301 gate marker"; exit 1; }
grep -qF 'mmi_tick();' tools/paramd/paramd.c || { echo "paramd does not call mmi_tick"; exit 1; }
# b397: the OOBE write and the thermal-type fallback must ship in paramd.
for m in 'oobe: settingsdata.db not found yet' \
         'oobe: user_setup_complete/device_provisioned/basic_statement_agreed/is_ota_finished=1' \
         'oobe: skipped (allow_startupguide present; watchdog also opt-out)' \
         'user_setup_complete' 'SETTINGSDATA_SECURE_100' \
         'cpu: thermal scan zones=' 'using max of all zones'; do
    strings -a stage_new/system/bin/paramd | grep -cF -- "$m" || {
        echo "paramd has no b397 OOBE/thermal evidence: $m"; exit 1; }
done
grep -qF 'oobe_tick(now)' tools/paramd/paramd.c || { echo "paramd lost the b397 OOBE tick"; exit 1; }
grep -qF '/data/app/el1/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db' tools/paramd/paramd.c || { echo "paramd lost the SettingsData b397 DB path"; exit 1; }
# b398: the JS_ERROR text and the SA presence timeline are mirrored out of the
# 4 MiB desktop_install.log mirror.
strings -a stage_new/system/bin/paramd | grep -cF "b398-evidence.log" || { echo "paramd has no b398 evidence mirror"; exit 1; }
grep -qF '4 * 1024 * 1024, now);' tools/paramd/paramd.c || { echo "paramd lost the b398 4 MiB install-log mirror"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "/sys/class/input/%s/device/name" || { echo "paramd has no b395 input device-name fallback"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "guide: watchdog armed" || { echo "paramd has no b394 startup-guide watchdog"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "guide: killed pid=" || { echo "paramd has no b394 startup-guide kill log"; exit 1; }
grep -qF 'allow_startupguide' tools/paramd/paramd.c || { echo "paramd lost the b394 guide opt-out"; exit 1; }
# b396: parameter-tuned CPU top frequency for the softpipe renderer.  The
# tick keeps policy4 (cpu4-6) and policy7 (cpu7) at cpuinfo_max/performance,
# pauses above 90 C, follows a kernel-clamped scaling_max, restores on write
# failure and honours /data/service/el1/public/kpad/no_bigcore_perf.
for m in 'cpu: big-core perf applied' 'cpu: big-core perf restored' \
         'cpu: big-core perf disabled' 'big-core perf paused' \
         'cpu: thermal %ld mC <= %d mC; big-core perf resumes' \
         'cpu: policy%s scaling_max clamped' 'cpu: write policy%s scaling_max_freq failed' \
         'cpu: beat temp=' '/data/service/el1/public/kpad/no_bigcore_perf'; do
    strings -a stage_new/system/bin/paramd | grep -cF -- "$m" || {
        echo "paramd has no b396 CPU perf evidence: $m"; exit 1; }
done
grep -qF 'cpu_perf_tick(now)' tools/paramd/paramd.c || { echo "paramd lost the b396 CPU perf tick"; exit 1; }
grep -qF 'cpu_perf_restore("thermal")' tools/paramd/paramd.c || { echo "paramd lost the b396 thermal fallback"; exit 1; }
grep -qF 'KPAD_CPU_PERF_TEMP_HIGH 90000' tools/paramd/paramd.c || { echo "paramd b396 thermal threshold changed"; exit 1; }
# b393: MMI never saw the touchscreen because /dev/input/eventN was never
# created (ueventd crashes).  paramd now rebuilds every input node from
# /sys/class/input/eventN.  b405 changed the mode to 0666 (the reference
# input-dsu.sh also chmods 0666 so MMI's uid/gid can always open it; b393-b404
# used the ueventd.config 0660 0:input).
strings -a stage_new/system/bin/paramd | grep -cF "dev/input: %s=%d:%d name=%s created 0666 0:6696" || { echo "paramd has no b405 /dev/input node creation (0666)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "dev/input: %d nodes ready" || { echo "paramd has no b393 /dev/input summary"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "name=%s repaired" || { echo "paramd has no b393 /dev/input repair log"; exit 1; }
grep -q 'mknod(node, S_IFCHR | 0666, makedev(maj, min))' tools/paramd/paramd.c || { echo "paramd lost the b393 input mknod"; exit 1; }
grep -q 'chown(node, 0, 6696)' tools/paramd/paramd.c || { echo "paramd lost the b393 input 0:6696 owner"; exit 1; }
# b380: Settings/DataShare/DAE tag mirrors and the b380 boot collectors.
for m in hilog-boot-datashare.log hilog-boot-datasharedb.log hilog-boot-dataprovider.log \
         hilog-boot-appconnect.log hilog-boot-extconnect.log hilog-boot-dhdm.log \
         hilog-boot-devicemanager.log hilog-boot-amsconnect.log \
         hilog-boot-serviceext.log hilog-boot-saclient.log \
         hilog-boot-bmsquery.log; do
    strings -a stage_new/system/bin/paramd | grep -cF "$m" || { echo "paramd is stale ($m mirror)"; exit 1; }
done
strings -a stage_new/system/bin/paramd | grep -cF "huks_soft.log" || { echo "paramd has no b379 software-HUKS audit mirror"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "composer-frame-1-small.ppm" || { echo "paramd has no b386 composer frame mirror"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "composer-frame-last-small.ppm" || { echo "paramd has no b394 last-frame mirror"; exit 1; }
if strings -a stage_new/system/bin/paramd | grep -cF "composer-frames.txt"; then echo "paramd still mirrors composer-frames.txt (b394 writes it directly)"; exit 1; fi
strings -a stage_new/system/bin/paramd | grep -cF "libgpumapfix.so" || { echo "paramd does not preload libgpumapfix.so"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "mmap selftest:" || { echo "paramd has no b387 mmap selftest"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "wake_lock: acquired name=" || { echo "paramd has no b377 no-suspend wake lock"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "last-boot-cause.txt" || { echo "paramd has no b378 cross-boot heartbeats"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "kmsg_tail=" || { echo "paramd heartbeat has no kmsg tail"; exit 1; }
grep -q "sleep(30)" tools/paramd/paramd.c || { echo "paramd lost the b374 early installer launch (sleep(30))"; exit 1; }
if grep -q "sleep(150)" tools/paramd/paramd.c; then echo "paramd still has the 150 s installer delay"; exit 1; fi
strings -a stage_new/system/bin/paramd | grep -c "hmos7-display" || { echo "paramd is stale (no /data compat mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "/data/harmony-logs" || { echo "paramd is stale (log dir)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "/data/paramd.log" || { echo "paramd is stale (klog fallback)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "drmown:" || { echo "paramd is stale (no DRM owner probe)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "owner=%u:%u" || { echo "paramd is stale (no nativetoken owner log)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "owner/mode repaired" || { echo "paramd is stale (no nativetoken owner watchdog)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "kpad_sa_keepalive" || { echo "paramd is stale (no SA keepalive launcher)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "kpad_boot_logs.sh" || { echo "paramd is stale (no boot hilog collector launcher)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "hilog-distributeddata-all.log" || { echo "paramd is stale (no distributeddata hilog mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "kpad-boot-pids.log" || { echo "paramd is stale (no boot pid lifecycle mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "hilog-boot-xcollie.log" || { echo "paramd is stale (no XCollie mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "hilog-boot-installd.log" || { echo "paramd is stale (no BMSInstalld mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "hilog-installs-all.log" || { echo "paramd is stale (no installs per-pid mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "hilog-el5_filekey_manager-all.log" || { echo "paramd is stale (no el5 per-pid mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "hilog-el5_filekey_man-all.log" || { echo "paramd is stale (no truncated-comm el5 per-pid mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "bms-install-hilog.log" || { echo "paramd is stale (no BMS install hilog mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "bms-boot-hilog.log" || { echo "paramd is stale (no BMS boot hilog mirror)"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -c "bms-timeout-fault.log" || { echo "paramd is stale (no BMS timeout fault mirror)"; exit 1; }
# b369/b370: root SA keepalive/loader.  Drives SAMGR's LoadSystemAbility for
# distributeddata (1301), locationhub (2802), wifi_manager_service (1120/1121)
# and wallpaper/theme_manager (3705/65846); see tools/kpad_sa_keepalive.cpp.
#
# b370: MUST be dynamically linked.  b369 used -static, and musl's static
# libc has no dynamic loader: the daemon logged "dlopen libsamgr_proxy:
# Dynamic loading not supported" and never drove a single SA, so SA 1301 was
# idle-unloaded 41 s after its 132 s OnStart and SceneBoard's DataShare path
# failed for the whole boot.  The image has /lib -> /system/lib, so the default
# /lib/ld-musl-aarch64.so.1 interpreter works and the loader's path file finds
# libc++.so/libutils.so for libsamgr_proxy.
musl-gcc -x c++ -std=c++17 -O2 -fno-exceptions -fno-rtti -static-libgcc \
    -o tools/kpad_sa_keepalive tools/kpad_sa_keepalive.cpp -ldl
install -m 0755 tools/kpad_sa_keepalive stage_new/system/bin/kpad_sa_keepalive
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "kpad-sa-keepalive" || { echo "SA keepalive is stale (no log prefix)"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "LoadSystemAbilityEii" || { echo "SA keepalive is stale (no LoadSystemAbility)"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "start b401" || { echo "SA keepalive is stale (build id)"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "SA 1301 held: bms marker absent" || { echo "SA keepalive lost the b401 SA 1301 BMS gate"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "SA 1301 gate open: BMS ready + SA 401 present" || { echo "SA keepalive lost the b401 gate-open log"; exit 1; }
grep -qF 'sa1301_gate_state()' tools/kpad_sa_keepalive.cpp || { echo "SA keepalive does not call sa1301_gate_state"; exit 1; }
# b398: CommonEventService is driven as well, and the loop asks SAMGR every
# second (b397: MMI logged GetSaWrap SA:180/3299 not start for ~30 s).
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "common_event" || { echo "SA keepalive lost the b398 SA 3299 drive"; exit 1; }
# b399: 10 s cadence restored, on-demand probe available to explain why the
# clients' GetSystemAbility(180) says "not start" while Check works.
grep -qF 'sleep(10);' tools/kpad_sa_keepalive.cpp || { echo "SA keepalive lost the b399 10 s loop"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "probe SA %d check=%d get=%d ondemand=%d" || { echo "SA keepalive has no b399 on-demand probe"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "IsOnDemandSystemAbilityEi" || { echo "SA keepalive lost the b399 IsOnDemandSystemAbility symbol"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "abilityms" || { echo "SA keepalive is stale (no SI 180/AMS hold)"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "device_manager" || { echo "SA keepalive is stale (no 4802 body)"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c "screenlock" || { echo "SA keepalive is stale (no 3704 driver)"; exit 1; }
strings -a stage_new/system/bin/kpad_sa_keepalive | grep -c -- "--check" || { echo "SA keepalive is stale (no --check helper mode)"; exit 1; }
readelf -l tools/kpad_sa_keepalive | grep -q 'Requesting program interpreter' || {
    echo "SA keepalive must be dynamically linked for dlopen(libsamgr_proxy)"; exit 1; }
readelf -l tools/kpad_sa_keepalive | grep -q 'ld-musl-aarch64.so.1' || {
    echo "SA keepalive interpreter is not the image's musl loader"; exit 1; }
readelf -d tools/kpad_sa_keepalive | grep -q 'NEEDED.*libc.so' || {
    echo "SA keepalive has no libc.so dependency"; exit 1; }
# b382: SceneBoard crash-reboot escalation.  AMS KeepAbilityAlive() counts
# SceneBoard exits in a 240 s window and, once the count reaches 3, calls
# DoRebootExt("reboot,panic:SceneBoard exits Ntimes in ...") - but only when
# AmsConfigurationParameter::IsSupportSCBCrashReboot() is true.  b381's
# paramd.log shows foundation setting ohos.startup.powerctrl=reboot,panic and
# init.ohos answering with startup.device.ctl=stop from t=208 s on (2123
# times); after that SA 180 (AMS) could not be (re)loaded, which is exactly
# the moment bm install -u 100 started hanging and ConnectSA began failing.
# The DSU must not reboot or tear down its framework because SceneBoard is
# being restarted; keep supportSCBCrashReboot=false.  SA 180 is also made
# non-unloadable (b371's SA 1301 lesson) and driven by keepalive.
python3 - <<'PYB382'
import json
cfg = json.load(open('stage_new/system/etc/ams_service_config.json'))
if cfg.get('supportSCBCrashReboot') is not False:
    raise SystemExit('b382: ams_service_config.json supportSCBCrashReboot must be false')
found = json.load(open('stage_new/system/profile/foundation.json'))
sas = [s for s in found.get('systemability', []) if s.get('name') == 180]
if len(sas) != 1:
    raise SystemExit('b382: SA 180 not uniquely defined in foundation.json')
stop = sas[0].get('stop-on-demand', {})
if stop.get('unreferenced-unload') is not False or 'recycle-delaytime' not in stop:
    raise SystemExit('b382: SA 180 stop-on-demand.unreferenced-unload must be false')
print('b382: supportSCBCrashReboot=false; SA 180 unreferenced-unload=false')
PYB382
# b379: SA 1301 is killed 51 s after its successful publish by the DataShare
# GetSilentProxyStatus / Rdb BeforeOpen XCollie RECOVERY timers (BMS calls block
# 25-33 s in this port).  The XCollie flags are patched in the three
# distributeddata libraries below.  SA 3510 (HUKS) is still absent, so
# libdistributeddatasvcfwk.z.so's DT_NEEDED is redirected to this local,
# software-only HUKS fallback: real AES-GCM via the image's OpenSSL, real
# getrandom keys in a 0600 ddms-owned file, no TEE/attestation claim.
# See tools/hukssoft/SOURCE.md and tools/patch_b379_xcollie_huks.py.
musl-gcc -O2 -fPIC -shared -fuse-ld=lld \
    -Wl,--version-script=tools/hukssoft/huks_soft.map \
    -Wl,-soname,libkpadhks.z.so \
    -o tools/hukssoft/libkpadhks.z.so tools/hukssoft/kpad_huks_soft.c \
    -Lstage_new/system/lib64 -l:libcrypto_openssl.z.so
install -m 0755 tools/hukssoft/libkpadhks.z.so stage_new/system/lib64/libkpadhks.z.so
readelf -V tools/hukssoft/libkpadhks.z.so 2>/dev/null | grep -q 'Name: 1.0' || {
    echo "software HUKS shim has no 1.0 version node"; exit 1; }
for hksym in HksInitParamSet HksAddParams HksBuildParamSet HksFreeParamSet HksGetParam \
             HksGenerateKey HksKeyExist HksImportKey HksDeleteKey HksGenerateRandom \
             HksEncrypt HksDecrypt; do
    nm -D --defined-only tools/hukssoft/libkpadhks.z.so | grep -q " T ${hksym}@@1.0" || {
        echo "software HUKS shim does not export ${hksym}@@1.0"; exit 1; }
done
readelf -d tools/hukssoft/libkpadhks.z.so | grep -q 'NEEDED.*libcrypto_openssl.z.so' || {
    echo "software HUKS shim is not linked to libcrypto_openssl"; exit 1; }
strings -a tools/hukssoft/libkpadhks.z.so | grep -c "software AES key file, not TEE" || {
    echo "software HUKS shim is stale (missing software-key marker)"; exit 1; }
strings -a tools/hukssoft/libkpadhks.z.so | grep -c "/data/service/el1/public/database/distributeddata/huks_soft" || {
    echo "software HUKS shim is stale (wrong key directory)"; exit 1; }
# b376: SA 511 (installs) must be driven after SAMGR is ready.
# b378: SA 8250 (el5_filekey_manager) must NOT be driven: b376's el5 shim
# makes the key operations fail fast and installs no longer waits on it.  The
# b377 boot showed the load loop only produced failed init starts every 10 s.
grep -qF '{ 511,  "installs"' tools/kpad_sa_keepalive.cpp || {
    echo "SA keepalive does not drive installs (511)"; exit 1; }
if grep -qF '{ 8250, "el5_filekey_manager"' tools/kpad_sa_keepalive.cpp; then
    echo "SA keepalive still drives el5_filekey_manager (8250)"; exit 1
fi
# b371: boot hilog collector.  It must be launched by paramd before the 132 s
# distributeddata OnStart and must keep the full stream plus the per-pid
# distributeddata/huks_service streams.  Without it the collected log only had
# the "activation hilog stream: distributeddata" header (the main installer was
# cut off before printing act-data.log), so the OnStart/exit evidence was lost.
sh -n stage_new/system/bin/kpad_boot_logs.sh || { echo "boot log collector syntax error"; exit 1; }
grep -qF "cut -d' ' -f22" stage_new/system/bin/kpad_boot_logs.sh || {
    echo "boot log collector still uses awk; the DSU image has no awk, so per-pid streams would never start"; exit 1; }
chmod 0755 stage_new/system/bin/kpad_boot_logs.sh
for needle in 'hilog-boot-all.log' 'KvStoreDataService' 'KvStoreMetaManager' \
              'CryptoManager' 'distributeddata|huks_service' 'hilog -P' \
              'hilog-distributeddata-all.log' '--stream-pid' 'kpad-boot-pids.log' \
              'starttime' 'RefCountCollect' 'AddProc:device_manager' \
              'SA:1301' 'AfterOpen' 'hilog-boot-huks.log' 'hilog-boot-xcollie.log' \
              'hilog-boot-installd.log' 'BMSInstalld' 'installs|el5_filekey_man' \
              'hilog-installs-all.log' 'hilog-el5_filekey_manager-all.log' \
              'hilog-el5_filekey_man-all.log' \
              'Publish SA:8250' 'SubscribeSA:8250' 'AddProc:el5_filekey_manager' \
              'hilog-boot-datashare.log' 'hilog-boot-datasharedb.log' \
              'hilog-boot-dataprovider.log' 'hilog-boot-appconnect.log' \
              'hilog-boot-extconnect.log' 'hilog-boot-dhdm.log' \
              'hilog-boot-devicemanager.log' 'DataShareServiceImpl' \
              'AppConnectManager' 'ExtensionAbilityManager' 'DFX_BlockMonitor' \
              'hilog-boot-amsconnect.log' 'hilog-boot-serviceext.log' \
              'hilog-boot-saclient.log' 'AMS_CONNECT_FILTER' 'SA:180' \
              'hilog-boot-bmsquery.log' 'BMSQuery' 'SceneBoard exits' \
              'hilog-boot-appkit.log' 'AppKit'; do
    grep -qF -- "$needle" stage_new/system/bin/kpad_boot_logs.sh || {
        echo "boot log collector is stale (missing: $needle)"; exit 1; }
done
# b371: the b370 kmsg shows the 41 s exit is SAMGR's RefCountCollect 60 s tick
# (SAMGR starts t=36.8 s, third tick t=216.8 s) plus the default ~10 s recycle
# delay -> t=227.0 s.  SA 1301's server-side stub refcount is 1 and a client
# sptr cannot change it, so the profile must opt out of unreferenced-unload.
python3 - <<'PYJ'
import json
p = json.load(open('stage_new/system/profile/distributeddata.json'))
sa = p['systemability'][0]
sod = sa.get('stop-on-demand') or {}
if sa.get('name') != 1301 or sa.get('run-on-create') is not True:
    raise SystemExit('distributeddata profile lost 1301/run-on-create: %r' % (sa,))
if sod.get('unreferenced-unload') is not False:
    raise SystemExit('distributeddata profile must set unreferenced-unload=false: %r' % (sod,))
if int(sod.get('recycle-delaytime', 0)) < 300000:
    raise SystemExit('distributeddata recycle-delaytime must be the 5 min maximum: %r' % (sod,))
if int(sod.get('longtimeunused-unload', 0)) < 7200:
    raise SystemExit('distributeddata longtimeunused-unload must be 7200 s: %r' % (sod,))
print('b371: distributeddata profile unreferenced-unload=false, recycle-delaytime=300000, longtimeunused-unload=7200')
PYJ
# b367: fix the access-token service crash loop (nativetoken.json ownership is
# fixed in op13compat_ops.h; the service VerifyAccessToken is made permissive
# as a second line of defence) and make the donor renderer client calls
# synchronous so Android Binder preserves the caller identity (reference
# session's async=1 -> sync=0 patch).  b383 adds RegisterApplicationAgent and
# extends all three renderer watchdogs from 5 s to 60 s for software rendering.
# Idempotent, byte-verified.
python3 tools/patch_b367_services.py > /tmp/b367-service-patches.log
python3 - <<'PYB'
import json
r = json.load(open('out/b367-service-patches.json'))
for atk in r['accesstoken_service']:
    if atk.get('state') not in ('patched', 'already patched') or \
            atk.get('after') != '0x52800000 0xd65f03c0':
        raise SystemExit('b367 AT VerifyAccessToken patch report is wrong: %r' % (r,))
if len(r['render_service_base']) != 3:
    raise SystemExit('b383 render_service_base patch list is incomplete: %r' % (r,))
for site in r['render_service_base']:
    if site.get('state') not in ('patched', 'already patched') or \
            site.get('after') != '0x2a1f03e1':
        raise SystemExit('b367 render_service_base patch report is wrong: %r' % (r,))
for site in r['render_service']:
    if site.get('state') not in ('patched', 'already patched') or \
            site.get('after') != '0x529d4c03':
        raise SystemExit('b383 render_service watchdog patch report is wrong: %r' % (r,))
print('b383: AT VerifyAccessToken permissive; SetScreenChangeCallback/CommitTransaction/RegisterApplicationAgent sync; renderer watchdog 60 s')
PYB
# b383: paramd creates the DMA-heap aliases the donor gralloc opens.
strings -a stage_new/system/bin/paramd | grep -cF "/dev/system_heap2" || { echo "paramd has no b383 dma-heap aliases"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "dma_heap: system=" || { echo "paramd has no b383 dma-heap log"; exit 1; }
# b384: the node alone did not prove allocation.  Boot the heap self-test
# (open + DMA_HEAP_IOCTL_ALLOC with heap_flags 0 vs the donor's 0x41) in
# paramd.log, force heap_flags 0 in the donor gralloc, and trace the
# allocator_host's real opens/ioctls to a collected file.
strings -a stage_new/system/bin/paramd | grep -cF "dma_heap: selftest" || { echo "paramd has no b384 heap self-test"; exit 1; }
strings -a stage_new/system/bin/paramd | grep -cF "heap-trace.log" || { echo "paramd does not collect heap-trace.log"; exit 1; }
python3 tools/patch_display_buffer_heap.py > /tmp/display-buffer-heap-patch.log
cat /tmp/display-buffer-heap-patch.log
# b386: the donor RGB usage 0x708 selects HEBC compression; the port needs
# linear buffers (Mesa softpipe + linear KMS).  Force DisableCompress() true
# and DetermineCompressType() 0 in both vendor copies.
python3 tools/patch_display_buffer_compress.py > /tmp/display-buffer-compress-patch.log
cat /tmp/display-buffer-compress-patch.log
musl-gcc -O2 -fPIC -shared -s -Wall -Wextra -mno-outline-atomics \
    -o tools/heaptrace/libheaptrace.so tools/heaptrace/heaptrace.c
install -m 0644 tools/heaptrace/libheaptrace.so stage_new/system/lib64/libheaptrace.so
strings -a stage_new/system/lib64/libheaptrace.so | grep -cF "heap-trace.log" || { echo "heaptrace preload has no log path"; exit 1; }
readelf -d stage_new/system/lib64/libheaptrace.so | grep -q 'NEEDED.*libc.so' || { echo "heaptrace preload is not musl"; exit 1; }
aarch64-linux-gnu-nm -D --defined-only stage_new/system/lib64/libheaptrace.so | grep -qw open || { echo "heaptrace preload does not interpose open"; exit 1; }
aarch64-linux-gnu-nm -D --defined-only stage_new/system/lib64/libheaptrace.so | grep -qw ioctl || { echo "heaptrace preload does not interpose ioctl"; exit 1; }
python3 - <<'PYH'
import struct
for p in ('stage_new/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so',
          'stage_new/system/hm_roots/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so'):
    d = open(p, 'rb').read()
    w = struct.unpack_from('<I', d, 0x26fe8 - 0x1000)[0]
    if w != 0xa90a7fea:
        raise SystemExit('%s: heap_flags store not patched: 0x%08x' % (p, w))
    w = struct.unpack_from('<I', d, 0x276dc - 0x1000)[0]
    if w != 0xd2800000:
        raise SystemExit('%s: SelectHeapFlags not patched: 0x%08x' % (p, w))
    if struct.unpack_from('<I', d, 0x2e490 - 0x1000)[0] != 0x52800020 or \
       struct.unpack_from('<I', d, 0x2e494 - 0x1000)[0] != 0xd65f03c0:
        raise SystemExit('%s: DisableCompress is not forced true' % p)
    if struct.unpack_from('<I', d, 0x23cf8 - 0x1000)[0] != 0x52800000 or \
       struct.unpack_from('<I', d, 0x23cfc - 0x1000)[0] != 0xd65f03c0:
        raise SystemExit('%s: DetermineCompressType is not forced 0' % p)
print('b384/b386: heap_flags=0 and linear-only (compression off) in both vendor copies')
PYH
# b369: stop the per-30 s SIGKILL restart loop without disabling the real
# lifecycle-error path.  SceneBoard's main process was killed by AppDfr
# THREAD_BLOCK_6S/3S (its main thread was busy for >6 s in startup); that is
# reported by the in-process AppExecFwk::Watchdog.  Its CheckReportEvent()
# decides whether to report (b368's 24506 hit the in-function "In Background,
# thread may be blocked in, not report time" return path and survived; 18398
# reported and was force-exited).  Force CheckReportEvent() to return false so
# the busy startup cannot trigger the force-exit loop; the EngineServiceAbility
# LIFECYCLE_TIMEOUT is a separate foundation/Ext -> AppDfr -> AppMS path and
# still returns an error and retries.
# Also start locationhub and wifi_manager_service at boot: their ondemand init
# services never started, which is what stalled SceneBoard on SA 2802/1120.
python3 tools/patch_b369_sa_and_freeze.py > /tmp/b369-sa-freeze.log
python3 - <<'PYB'
import json, pathlib, struct
r = json.load(open('out/b369-sa-freeze-patches.json'))
wg = r['watchdog_report_gate']
if wg.get('state') not in ('patched', 'already patched') or \
        wg.get('after') != '0x52800000 0xd65f03c0':
    raise SystemExit('b369 watchdog report-gate patch report is wrong: %r' % (r,))
data = pathlib.Path('stage_new/system/lib64/platformsdk/libappkit_native.z.so').read_bytes()
off = 0x13d780 - 0x9b0ac + 0x9a0ac
if struct.unpack_from('<2I', data, off) != (0x52800000, 0xd65f03c0):
    raise SystemExit('b369 libappkit_native bytes not patched at 0x%x' % off)
for svc in r['init_services']:
    if svc.get('after_ondemand') is not False:
        raise SystemExit('b369 init cfg not ondemand=false: %r' % (svc,))
print('b369: Watchdog::CheckReportEvent false; locationhub + wifi_manager_service ondemand=false')
PYB
# b373: SA 1301 was being killed by its own RdbServiceImpl::AfterOpen XCollie
# (XCOLLIE_RECOVERY) while DmAdapter waited for the on-demand device_manager
# SA 4802.  Clear XCOLLIE_RECOVERY for AfterOpen in libdistributeddatasvc and
# start device_manager at boot (ondemand=false, no start-on-demand trigger).
python3 tools/patch_b373_sa1301_afteropen.py > /tmp/b373-sa1301.log
python3 - <<'PYB'
import json, pathlib, struct
r = json.load(open('out/b373-sa1301-afteropen-patches.json'))
x = r['afteropen_xcollie']
if x.get('state') not in ('patched', 'already patched') or x.get('after') != '0x52800022':
    raise SystemExit('b373 AfterOpen XCollie patch report is wrong: %r' % (x,))
data = pathlib.Path('stage_new/system/lib64/libdistributeddatasvc.z.so').read_bytes()
off = 0x219d90 - 0xe8000 + 0xe7000
if struct.unpack_from('<I', data, off)[0] != 0x52800022:
    raise SystemExit('b373 libdistributeddatasvc AfterOpen flags not cleared at 0x%x' % off)
if struct.unpack_from('<I', data, 0x219d94 - 0xe8000 + 0xe7000)[0] != 0x528003c3:
    raise SystemExit('b373 AfterOpen timeout immediate changed')
cfg = json.load(open('stage_new/system/etc/init/device_manager.cfg'))
svc = next((s for s in cfg.get('services', []) if s.get('name') == 'device_manager'), None)
if svc is None or svc.get('ondemand') is not False or 'start-on-demand' in svc:
    raise SystemExit('b373 device_manager cfg is not boot-start: %r' % (svc,))
early = next((j for j in cfg.get('jobs', []) if j.get('name') == 'early-boot'), None)
if early is None or 'start device_manager' not in early.get('cmds', []):
    raise SystemExit('b373 device_manager has no early-boot start job: %r' % (cfg.get('jobs'),))
print('b373: AfterOpen XCollie recovery cleared; device_manager started at early-boot')
PYB
# b379: the b378 SA 1301 death was its own XCollie RECOVERY (DataShare
# GetSilentProxyStatus / Rdb BeforeOpen, both blocked 30 s behind a 25-33 s BMS
# GetBundleInfo), not HUKS and not a SAMGR unload.  Clear RECOVERY in every
# DistributedData::XCollie call site of the three libraries the distributeddata
# process loads (svc / service / fwk), and redirect the framework's HUKS
# dependency to the software fallback built above.  The 30 s LOG timer stays;
# only "process will exit" is removed.
python3 tools/patch_b379_xcollie_huks.py > /tmp/b379-xcollie.log
# b399: SceneBoard's ServiceExtension onCreate blocked in
# settings.getValueSync -> libsettings getDataShareHelper ->
# DataShareHelper::CreateServiceHelper -> DataShareManagerImpl::
# GetDataShareServiceProxy -> DataShareKvServiceProxy::GetFeatureInterface
# (the b398 LIFECYCLE_TIMEOUT freeze stack).  Make getDataShareHelper return a
# null helper immediately: getValueSync then returns the caller's default with
# status -1 and ThrowError(-1) does not throw (only -2 does), i.e. no block and
# no JS exception.  This restores the b397 post-crash behaviour that rendered
# the desktop.  Only libsettings.z.so is touched (see the script docstring).
python3 tools/patch_b399_settings_fastfail.py
python3 - <<'PYB399'
import hashlib, pathlib, struct
p = pathlib.Path('stage_new/system/lib64/module/libsettings.z.so')
stub = bytes.fromhex('1f0100f91f0500f9e00308aac0035fd6')
# .text file offset of vaddr 0xefa4 was 0xdfa4 in this image; recompute from
# the section table so the check does not depend on the constant.
import subprocess, re
out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
off = None
for line in out.splitlines():
    m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
    if m:
        off = int(m.group(2), 16) + (0xefa4 - int(m.group(1), 16))
        break
if off is None:
    raise SystemExit('b399: no .text in libsettings')
data = p.read_bytes()
if data[off:off + len(stub)] != stub:
    raise SystemExit('b399: libsettings getDataShareHelper stub missing at %#x' % off)
# The original pacibsp prologue must not be at the entry any more.  b422
# replaces the never-called helper body at 0xefb4 with its OOBE key-check cave
# entry (b 0xefc0's sibling), so accept that instruction too.
_w = struct.unpack_from('<I', data, off + 16)[0]
if _w not in (0xd503237f, 0x1400003b):
    raise SystemExit('b399: libsettings entry prologue layout changed (%s)' % data[off + 16:off + 20].hex())
print('b399: libsettings getDataShareHelper fast-fail stub verified at %#x' % off)
PYB399
# b400: (1) @ohos.settings getValueSync returns "1" for the four OOBE keys
# (device_provisioned / user_setup_complete / basic_statement_agreed /
# is_ota_finished) instead of the JS default, so SCBOobeManager stops treating
# OOBE as unfinished and stops relaunching com.huawei.hmos.hwstartupguide
# (b399: SCBDesktop9 drawn once, guides relaunched, desktop hidden after that).
# (2) SAMGR's ServiceChecker permission check is neutered (returns 0 = allow),
# matching SELinux enforce=0; b399 still logged 25 "GetSaWrap SA:180 selinux
# denied" from display_engine_service / ui_service / multimodalinput.
python3 tools/patch_b400_oobe_settings.py
python3 - <<'PYB400'
import pathlib, re, subprocess
stub = bytes.fromhex('1f0100f91f0500f9e00308aac0035fd6')
cave = bytes.fromhex('69224239490500372a7d01535f490071000100545f4d0071800100545f590071000200545f3d007180020054200000146b9248b88cac8c52cc2ead727f010c6b800200541a0000146b9248b8ac6e8e52ac4cae727f010c6bc0010054140000146b9248b84c2c8c526c2ead727f010c6b000100540e0000146b9248b82c6d8e52ecebad727f010c6b4000005408000014480080526842013928068052684601397f4a01397fa200b9de0200140800801268a200b9db020014')
def text_off(p, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            return int(m.group(2), 16) + vaddr - int(m.group(1), 16)
    raise SystemExit('b400: no .text in ' + str(p))
p = pathlib.Path('stage_new/system/lib64/module/libsettings.z.so')
d = p.read_bytes()
if d[text_off(p, 0xefa4):text_off(p, 0xefa4) + 16] != stub:
    raise SystemExit('b400: b399 getDataShareHelper stub lost')
if d[text_off(p, 0xf818):text_off(p, 0xf818) + 4] != bytes.fromhex('eafdff17'):
    raise SystemExit('b400: OOBE cave branch missing at 0xf818')
# b422 replaces the b400 cave body at 0xefc0 with its two-entry version
# (mid entry kept for this branch, plus the new early entry at 0xefb4), so
# accept either body here.  The b422 block below asserts the new bytes.
import struct as _struct
_at_cave = _struct.unpack_from('<I', d, text_off(p, 0xefc0))[0]
if bytes(d[text_off(p, 0xefc0):text_off(p, 0xefc0) + len(cave)]) != cave and _at_cave != 0xaa1f03f0:
    raise SystemExit('b400: OOBE cave body missing at 0xefc0')
print('b400: libsettings OOBE cave verified (4 OOBE keys -> "1")')
c = pathlib.Path('stage_new/system/lib64/chipset-sdk/libservice_checker.z.so')
cd = c.read_bytes()
for va in (0x5538, 0x57ec, 0x5a98, 0x6998, 0x6ab4):
    o = text_off(c, va)
    if cd[o:o + 8] != bytes.fromhex('e0031f2ac0035fd6'):
        raise SystemExit('b400: ServiceChecker allow-stub missing at ' + hex(va))
print('b400: ServiceChecker 5 entry points return allow (0)')
PYB400
# b405: SceneBoard's SCBOobeManager.registerSettings calls @ohos.data.dataShare
# createDataShareHelper() -> DataShareHelper::Creator("…?Proxy=true", extUri="")
# which returned null under b402's CreateServiceHelper stub and made the JS
# throw {"code":15700010,...} once a second (b404: 156x, no root scene).
# Undo the two b402 stubs, make GetSilentProxyStatus accept the persistent
# "Get metaData fail" of this port (returns E_OK, so Creator's helper is
# returned and observers go through DataObsMgr without metadata), and make
# libsettings' observer registration return true instead of JS false when no
# helper exists.  b399's getDataShareHelper stub and b400's OOBE cave stay.
python3 tools/patch_b405_settings_datashare.py
python3 - <<'PYB405'
import pathlib, re, subprocess
def text_off(p, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            return int(m.group(2), 16) + vaddr - int(m.group(1), 16)
    raise SystemExit('b405: no .text in ' + str(p))
c = pathlib.Path('stage_new/system/lib64/platformsdk/libdatashare_consumer.z.so')
cd = c.read_bytes()
# b402 stubs must be gone (original prologues back)
if cd[text_off(c, 0x42c34):text_off(c, 0x42c34) + 8] == bytes.fromhex('e00308aa1f0100f9'):
    raise SystemExit('b405: CreateServiceHelper is still stubbed')
if cd[text_off(c, 0x42c34):text_off(c, 0x42c34) + 4] != bytes.fromhex('8f0200f0'):
    raise SystemExit('b405: CreateServiceHelper prologue unexpected')
if cd[text_off(c, 0x64c54):text_off(c, 0x64c54) + 4] != bytes.fromhex('8f0100b0'):
    raise SystemExit('b405: GetDataShareServiceProxy prologue unexpected')
if cd[text_off(c, 0x42dec):text_off(c, 0x42dec) + 8] != bytes.fromhex('e0031f2ac0035fd6'):
    raise SystemExit('b405: GetSilentProxyStatus E_OK stub missing')
s = pathlib.Path('stage_new/system/lib64/module/libsettings.z.so')
sd = s.read_bytes()
if sd[text_off(s, 0xefa4):text_off(s, 0xefa4) + 16] != bytes.fromhex('1f0100f91f0500f9e00308aac0035fd6'):
    raise SystemExit('b405: b399 getDataShareHelper stub lost')
if sd[text_off(s, 0xf818):text_off(s, 0xf818) + 4] != bytes.fromhex('eafdff17'):
    raise SystemExit('b405: b400 OOBE cave branch lost')
if sd[text_off(s, 0x257f4):text_off(s, 0x257f4) + 4] != bytes.fromhex('21008052'):
    raise SystemExit('b405: register_observer true patch missing')
print('b405: DataShare helper path restored (b402 stubs reverted), GetSilentProxyStatus E_OK, register_observer true')
PYB405
# b407: (1) DataShareKvServiceProxy::GetFeatureInterface (libdatashare_common
# 0x553f4) returns an empty sptr instead of entering the blocked binder call
# (b406 freeze: createDataShareHelper -> CreateServiceHelper -> GetFeatureInterface
# -> WaitForCompletion); (2) libsettings QueryValue's datashareErrorCode==-2
# path (0xf7c0) branches to the b400 OOBE cave instead of ThrowError(201), so
# queries return defaults without a JS error and the 4 OOBE keys still give "1".
python3 tools/patch_b407_datashare.py
python3 tools/patch_b410_revert_getfeature.py
python3 tools/patch_b414_fake_helper.py
# b418: DataShareHelper::Creator must not return null when the proxy is null:
# CreateServiceHelper's remaining proxy-null branch (0x42cbc) becomes a nop so
# the real helper object (0x43e70 -> DataShareHelperImpl(string,bool)) is built.
python3 tools/patch_b418_datashare.py
# b416: the SceneBoard lock-screen NAPI getters.  libscreenlock.z.so's hidden
# NAPI_IsScreenLockDisabled (0x11c00) always returns true on its real-proxy
# success path and the NAPI_IsSecureMode async completion (0x150d8) stores
# false, so the official UI selects the no-password disabled-lock page.
# Nothing else in the credential / strong-auth / unlock paths is touched;
# b415's screenlock_state.xml=false and the screenlock_disabled switch stay.
python3 tools/patch_b416_screenlock.py
# b422: the four OOBE keys must read "1" no matter whether the DataShare helper
# exists.  b421's helper works (b418) so the b400 "helper is null" branch and
# the b407 "-2" branch are never taken; SceneBoard's OobeService kept seeing
# device_provisioned/user_setup_complete as false and relaunched
# com.huawei.hmos.hwstartupguide (61 crashes + 20 watchdog kills in b421).
# The new cave adds an unconditional early key check at the query function
# entry (detour 0xf538 -> 0xefb4) while keeping the old 0xefc0 entry working.
python3 tools/patch_b422_oobe_settings.py
python3 - <<'PYB422'
import pathlib, re, struct, subprocess
p = pathlib.Path('stage_new/system/lib64/module/libsettings.z.so')
d = p.read_bytes()
def text_off(path, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(path)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            a, o, sz = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if a <= vaddr < a + sz:
                return o + vaddr - a
    raise SystemExit('b422: %#x not in .text' % vaddr)
if struct.unpack_from('<I', d, text_off(p, 0xf538))[0] != 0x17fffe9f:
    raise SystemExit('b422: libsettings has no early OOBE detour at 0xf538')
if struct.unpack_from('<I', d, text_off(p, 0xefb4))[0] != 0x1400003b:
    raise SystemExit('b422: libsettings OOBE cave entry missing at 0xefb4')
if struct.unpack_from('<I', d, text_off(p, 0xefc0))[0] != 0xaa1f03f0:
    raise SystemExit('b422: libsettings OOBE cave mid entry changed at 0xefc0')
# the b400 (0xf818) and b407 (0xf7c0) helper-null / errorCode==-2 branches
# must still enter the cave at 0xefc0
for site, want in ((0xf7c0, 0x17fffe00), (0xf818, 0x17fffdea)):
    got = struct.unpack_from('<I', d, text_off(p, site))[0]
    if got != want:
        raise SystemExit('b422: libsettings branch at %#x is %#x, not the OOBE cave' % (site, got))
# the code right after the cave (0xf0b0) must be untouched
if struct.unpack_from('<I', d, text_off(p, 0xf0b0))[0] != 0x94008404:
    raise SystemExit('b422: the code after the OOBE cave moved')
print('b422: libsettings OOBE early key check verified (detour 0xf538 -> cave 0xefb4; mid 0xefc0 kept)')
PYB422
# b423: b422's cave exits were `movz x17,#imm ; br x17` (an absolute jump): in
# the PIE every non-OOBE getValueSync took the no-match path into `br 0xf540`
# and SceneBoard/location died with si_addr=0xf540 (black screen).  The exits
# are PC-relative `b` now; this step repairs a b422 image and asserts that no
# BR instruction is left in the cave and that every exit lands on its target.
python3 tools/patch_b423_oobe_cave_branch.py
python3 - <<'PYB423'
import pathlib, re, struct, subprocess
p = pathlib.Path('stage_new/system/lib64/module/libsettings.z.so')
d = p.read_bytes()
def text_off(vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            a, o, sz = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
            if a <= vaddr < a + sz:
                return o + vaddr - a
    raise SystemExit('b423: %#x not in .text' % vaddr)
for site, target, want in ((0xf07c, 0xfbe0, 0x140002d9), (0xf088, 0xf540, 0x1400012e),
                           (0xf098, 0xfbe0, 0x140002d2)):
    got = struct.unpack_from('<I', d, text_off(site))[0]
    if got != want:
        raise SystemExit('b423: cave exit at %#x is %#x, expected relative b %#x' % (site, got, want))
    imm = got & 0x03ffffff
    if imm & 0x02000000:
        imm -= 0x04000000
    if site + (imm << 2) != target:
        raise SystemExit('b423: cave exit at %#x does not land on %#x' % (site, target))
for slot in (0xf080, 0xf08c, 0xf09c):
    if struct.unpack_from('<I', d, text_off(slot))[0] != 0xd503201f:
        raise SystemExit('b423: cave exit slot %#x is not a nop' % slot)
o0 = text_off(0xefb4)
for k in range(0, 0xf0b0 - 0xefb4, 4):
    w = struct.unpack_from('<I', d, o0 + k)[0]
    if (w & 0xfffffc1f) == 0xd61f0000:
        raise SystemExit('b423: absolute br remains in the OOBE cave at %#x' % (0xefb4 + k))
print('b423: OOBE cave exits are PC-relative (0x140002d9/0x1400012e/0x140002d2), no br left in the cave')
PYB423
python3 - <<'PYB407'
import pathlib, re, subprocess
def text_off(p, vaddr):
    out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
    for line in out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            return int(m.group(2), 16) + vaddr - int(m.group(1), 16)
    raise SystemExit('b407: no .text in ' + str(p))
c = pathlib.Path('stage_new/system/lib64/platformsdk/libdatashare_common.z.so')
cd = c.read_bytes()
# b414: the createDataShareHelper chain must never block or return null:
# GetFeatureInterface fails fast (empty sptr) and CreateServiceHelper's
# proxy-null branch is skipped so a real helper object is still built.
if cd[text_off(c, 0x553f4):text_off(c, 0x553f4) + 12] != bytes.fromhex('e00308aa1f0100f9c0035fd6'):
    raise SystemExit('b414: GetFeatureInterface fast-fail stub missing')
con = pathlib.Path('stage_new/system/lib64/platformsdk/libdatashare_consumer.z.so')
cond = con.read_bytes()
if cond[text_off(con, 0x42c74):text_off(con, 0x42c74) + 4] != bytes.fromhex('06000014'):
    raise SystemExit('b414: CreateServiceHelper proxy-null check is not bypassed')
if cond[text_off(con, 0x42dec):text_off(con, 0x42dec) + 8] != bytes.fromhex('e0031f2ac0035fd6'):
    raise SystemExit('b414: GetSilentProxyStatus E_OK stub lost')
if cond[text_off(con, 0x42cbc):text_off(con, 0x42cbc) + 4] != bytes.fromhex('1f2003d5'):
    raise SystemExit('b418: CreateServiceHelper proxy-null branch at 0x42cbc is not nop')
print('b414/b418: helper path verified (fast-fail feature interface + helper built without proxy, b418 null branch nop)')
sl = pathlib.Path('stage_new/system/lib64/module/libscreenlock.z.so')
sld = sl.read_bytes()
if sld[text_off(sl, 0x11c00):text_off(sl, 0x11c00) + 4] != bytes.fromhex('21008052'):
    raise SystemExit('b416: NAPI_IsScreenLockDisabled true patch missing')
if sld[text_off(sl, 0x150d8):text_off(sl, 0x150d8) + 4] != bytes.fromhex('7f220339'):
    raise SystemExit('b416: NAPI_IsSecureMode false patch missing')
print('b416: screenlock NAPI verified (isScreenLockDisabled=true, isSecureMode=false)')
s = pathlib.Path('stage_new/system/lib64/module/libsettings.z.so')
sd = s.read_bytes()
if sd[text_off(s, 0xf7c0):text_off(s, 0xf7c0) + 4] != bytes.fromhex('00feff17'):
    raise SystemExit('b407: QueryValue -2 branch -> cave missing')
if sd[text_off(s, 0xf818):text_off(s, 0xf818) + 4] != bytes.fromhex('eafdff17'):
    raise SystemExit('b407: b400 OOBE cave branch lost')
if sd[text_off(s, 0xefa4):text_off(s, 0xefa4) + 16] != bytes.fromhex('1f0100f91f0500f9e00308aac0035fd6'):
    raise SystemExit('b407: b399 getDataShareHelper stub lost')
print('b407: GetFeatureInterface fast-fail + QueryValue -2 -> OOBE cave verified')
PYB407
python3 - <<'PYB'
import json, pathlib, re, struct, subprocess
r = json.load(open('out/b379-xcollie-huks-patches.json'))
total = 0
for lib in r['xcollie']['libs']:
    p = pathlib.Path(lib['file'])
    sec_out = subprocess.check_output(['readelf', '-SW', str(p)], text=True)
    text = None
    for line in sec_out.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+\.text\s+\S+\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)', line)
        if m:
            text = (int(m.group(1), 16), int(m.group(2), 16))
            break
    if text is None:
        raise SystemExit('b379: %s has no .text section' % p)
    data = p.read_bytes()
    for d in lib['details']:
        off = int(d['flags_vaddr'], 16) - text[0] + text[1]
        word = struct.unpack_from('<I', data, off)[0]
        if (word & 0xFF80001F) != 0x52800002:
            raise SystemExit('b379: %s flags at %s are not MOVZ w2' % (p, d['flags_vaddr']))
        if (((word >> 5) & 0xFFFF) & 0x2) != 0:
            raise SystemExit('b379: %s still has XCOLLIE_RECOVERY at %s' % (p, d['flags_vaddr']))
        total += 1
    if lib['remaining_recovery'] != 0:
        raise SystemExit('b379: %s report says RECOVERY remains' % p)
if total < 30:
    raise SystemExit('b379: only %d XCollie call sites checked' % total)
fw = 'stage_new/system/lib64/libdistributeddatasvcfwk.z.so'
dyn = subprocess.check_output(['readelf', '-d', fw], text=True)
if 'libkpadhks.z.so' not in dyn or 'libhukssdk.z.so' in dyn:
    raise SystemExit('b379: HUKS DT_NEEDED was not redirected to libkpadhks.z.so')
ver = subprocess.check_output(['readelf', '-V', fw], text=True, stderr=subprocess.DEVNULL)
if 'File: libkpadhks.z.so' not in ver or 'File: libhukssdk.z.so' in ver:
    raise SystemExit('b379: .gnu.version_r File entry still names libhukssdk.z.so')
if not pathlib.Path('stage_new/system/lib64/libkpadhks.z.so').is_file():
    raise SystemExit('b379: software HUKS shim is not installed in the image')
print('b379: XCollie RECOVERY cleared at %d call sites in 3 libs; HUKS -> libkpadhks.z.so' % total)
PYB
# b356: 9568392 is bm's own 180 s client wait expiring while BMS was still
# installing (or queued behind its boot preinstall).  The staged installer must
# ask for the 600 s maximum, verify through bm dump, keep the user-100 -> user-0
# fallback for non-timeout failures, and capture the real BMS/install hilog
# instead of only the 9568344 capability phrases.  b375 restored the BMS
# readiness gate after the b374 regression: with wiped /data, BMS is still in
# its first-boot preinstall at t≈65 and every bm call fails with
# "error: failed to execute your command." (BMSHelper: "Bms not ready").
# The wait is event-driven (bootevent.bms.main.bundles.ready=true,
# "BmsStartEvent end", SA 401 + a working bm dump -a), never a fixed sleep.
# The account gate stays early/parallel; the install order is BMS usable ->
# account 100 -> user 100, with the SettingsData probe only when user 100
# does not already have it.
for needle in '/data/service/el1/public/themes/100/a/system' \
              '/data/service/el1/public/themes/100/b/system' \
              '/data/service/el1/public/wallpaper/100' \
              '/data/service/el1/public/screenlock' \
              '/data/service/el1/public/database/distributed_device_manager_service' \
              '/data/samgr' \
              '/data/service/el0/render_service' \
              '/data/service/el1/public/shader_cache/local/render_service' \
              '/data/app/el2/0/sharefiles' \
              '/data/app/el2/100/sharefiles' \
              '/data/service/el1/public/el5_filekey_manager' \
              '/data/chipset' '/data/chipset/el1/public' \
              '/data/chipset/el1/public/userauth' \
              '/data/chipset/el1/public/pinauth' \
              '/data/service/el1/public/pinauth'; do
    grep -qF -- "$needle" stage_new/system/etc/kpad-dirs.tsv || {
        echo "kpad-dirs.tsv is stale (missing: $needle)"; exit 1; }
done
# b376: the b375 first boot started el5_filekey_manager (SA 8250) in init's
# early "init" job, 15 s before SAMGR's boot phase; SAFWK gave up after 10 s
# and exited without publishing.  The service must be on-demand only and be
# driven by keepalive after SAMGR.  The /data dir creation stays.
python3 - <<'PYB376'
import json
cfg = json.load(open('stage_new/system/etc/init/el5_filekey_manager.cfg'))
jobs = cfg.get('jobs', [])
if any('start el5_filekey_manager' in c for j in jobs for c in j.get('cmds', [])):
    raise SystemExit('el5_filekey_manager is still started in an early init job')
if not any(c.startswith('mkdir /data/service/el1/public/el5_filekey_manager')
           for j in jobs for c in j.get('cmds', [])):
    raise SystemExit('el5_filekey_manager data dir creation missing')
svc = cfg.get('services', [{}])[0]
if not svc.get('ondemand'):
    raise SystemExit('el5_filekey_manager must stay ondemand')
PYB376
sh -n stage_new/system/bin/kpad_prepare_scene_data.sh || {
    echo "prepare scene data syntax error"; exit 1; }
sh -n stage_new/system/bin/kpad_install_desktop.sh || { echo "install script syntax error"; exit 1; }
if grep -qF "awk '" stage_new/system/bin/kpad_install_desktop.sh; then
    echo "install script still calls awk; the DSU image has no awk, so the daemon-log/uid diagnostics silently return empty"; exit 1
fi
# b380: the lifecycle-timeout freeze stack must be dumped in full; the b379
# 4 KB/12 KB head cut the SceneBoard main thread at DATA_SHARE's
# GetFeatureInterface and hid the other threads.
grep -qF 'cat "/data/log/eventlog/freeze/$f"' stage_new/system/bin/kpad_install_desktop.sh || {
    echo "install script truncates the newest freeze stacks"; exit 1; }
grep -qF 'cat "$main_stack"' stage_new/system/bin/kpad_install_desktop.sh || {
    echo "install script truncates the main pid freeze stack"; exit 1; }
if grep -qF 'head -c 12000 "$main_stack"' stage_new/system/bin/kpad_install_desktop.sh; then
    echo "install script still head-cuts the main pid freeze stack"; exit 1; fi
chmod 0755 stage_new/system/bin/kpad_install_desktop.sh
for needle in 'BM_WAIT=600' 'BMS_READY_TIMEOUT=900' 'bootevent.bms.main.bundles.ready' 'code:9568392' \
              'b375 early gate' 'release_activation_gate_early' \
              'wait_appfwk_ready' 'preseed_desktop_roots' \
              'bms_wait_ready' 'bms_wait_usable' 'bms_sa_present' 'bms_client_probe' \
              '--check "$BMS_SA_ID"' 'BmsStartEvent end' 'bm dump -a' \
              'b375 BMS wait: start' 'b375 BMS usable' 'b375 BMS ready' 'b375 BMS usable wait' \
              'b375 BMS wait TIMEOUT' 'SUCCESS-EARLY' \
              'dump_bms_timeout_diag' 'bms-timeout-fault.log' 'b376 BMS wait: foundation pid=' \
              'SetEncryptionPolicy' 'GenerateAppKey' 'el5_filekey_manager' '8250' \
              'account 100 absent after' 'default theme and desktop data roots pre-seeded' \
              'b375 early activation hilog stream' 'act-early-foundation.log' \
              'hilog -x -P' 'hilog -P "$BMS_FOUNDATION_PID"' \
              'applicationInfo' 'sceneboard_installed' 'bm install -p "$probe_hap"' \
              '-w "$BM_WAIT"' 'user 0 is NOT installed' \
              'wait_account100' 'bm_failure_reason' 'client-timeout' 'bms-not-ready' \
              'install retry budget exhausted' 'retrying bm install user' \
              'b375 final: bms=' 'b375 account side:' 'account activation gate NOT written' \
              'gate_state' 'already present' 'b375: bm install skipped' \
              'kpad_scene_uid' 'kpad_prepare_scene_data.sh' 'app-tokens.tsv' \
              'SceneBoard data roots prepared' 'appspawn probe: process=' \
              'boot completion: store=' 'account activation: marker=yes' \
              'account activation gate paths' 'dsu-activate-gate' \
              'account service registry row' \
              'sceneboard after activation' 'sceneboard fallback: aa start' \
              'appspawn sceneboard lines' 'sceneboard fallback2' \
              'kpad_after_activation.sh' 'desktop_post_activation_done' \
              'activation hilog stream' 'boot hilog probe' \
              'appspawn hilog lines' 'SceneBoard identity probe' \
              'SceneBoard identity dump head' 'app crash diagnostics' \
              'app crash files in app data' 'renderer and composer evidence' \
              'DRM clients (master column)' 'app-token registry' \
              'JudgeSelfCalled|IsAppSelfCalled|not self|AddWindow' \
              'Attach err|AttachAbilityThread' \
              'access token service state (post activation)' \
              'sceneboard milestone' 'composer milestone' \
              'composer kmsg evidence' 'access token / theme service hilog' \
              'theme manager service hilog' 'activation hilog stream: tag=SCB' \
              'WMS / SceneSession / window hilog' 'tag=WMS' \
              'sceneboard child hilog stream' 'sceneboard SCB log lines' \
              'AppDfr / freeeze / kill evidence' 'tag=AppDfr' \
              'SAMGR / HDF SA evidence' 'tag=SAMGR' \
              'HDI servmgr / allocator errors' 'tag=SCB collector=' \
              'SA 1301 distributeddata present after' \
              'waiting for SA 1301 distributeddata' \
              'SA 1301 load at' 'check_rc=' \
              'SA presence (b371)' 'distributeddata / huks processes (b371)' \
              'sa1301_daemon_state' 'keepalive daemon log' \
              'kpad-boot-pids.log' 'hilog-boot-xcollie.log' \
              'DataShare / desktop data state (b371)' \
              'DataShare tag hilog (b371)' \
              'boot full hilog distributeddata/refcount lines' \
              'boot SAMGR tag tail' 'boot SAFWK tag tail' \
              'main pid freeze stack' 'DataShare service hilog (b371)' \
              'SettingsData app-token row recorded' 'record_settingsdata_app_token' \
              'mirror_app_token_rows' '/data/local/tmp mirror' \
              'token-bridge.log (tail 60)' 'screenlock/FSM lines (b372)' \
              'SlServerHelper|ScreenLockFsm' \
              'Settings / DataShare / DAE evidence (b380)' 'act-settings.log' \
              'metadata/gsi/dsu/logs/freeze' 'SceneBoard kill reasons' \
              'SettingsData provider connect failures' \
              'b381 per-user uid' 'SettingsData per-user identity' \
              'bm-installed-' 'single-package probe attempt' \
              'settingsdata_singleton' 'SettingsData capability: singleton=true' \
              'SettingsData singleton verdict' 'BMS lines during SettingsData probe attempt' \
              'SA 180 (AMS) before SettingsData probe' \
              'SCB crash-reboot / shutdown evidence' 'supportSCBCrashReboot' \
              'probe_single_hap "$INSTALL_USER" || true' \
              'start_pid_watcher' 'start_guide_streams' 'guide hilog stream' \
              'startupguide child log' 'AppKit JS error message/stack (b394)' \
              'display mode / density (b394/b422)' 'startup-guide watchdog / OOBE (b394/b422)' \
              '=== b425 composer-stats (file, not kmsg) ===' \
              '--- b425 /sys_prod/media/themes ---' '--- b425 theme services (ThemeDataService / ThemeServiceAbility) ---' \
              '--- b425 bootanimation (deferred by paramd) ---' \
              'touch raw / libinput tags / NVT driver (b422)' \
              'brightness / auto brightness (b422)' \
              'oobe keys in SettingsData (b422 must all be 1)' \
              'guide kills=' 'guide disable=' \
              'renderer effects / CPU big-core perf (b396)' \
              'single-package probe skipped (b397)' 'install_skipped=yes' \
              'SettingsData upgrade / SceneBoard storm counters (b397)' \
              'partial render truth (b397)' 'OOBE flags (b397)' 'MMI touch (b397)' \
              'param rosen.uni.partialrender.enabled' 'oobe: ' \
              'composer frame scans / PPM (b397)' \
              'MergeDirtyHistory invalid-age lines=' \
              'b398 evidence: JS error text' \
              'b398 evidence watcher started' \
              'hisysevent (AAFWK/JS_ERROR etc. via hisysevent -l)' \
              'faultlog files (faultloggerd temp)' \
              'SA on-demand / scheduler evidence (SAMGR, b399)' \
              'DataShare BMS / BMS-proxy evidence (b399)' \
              'b399 SA keepalive log (tail 120)' \
              'b399 SAMGR timeline' \
              'JS throw chain in the boot hilog (counts)' \
              'SettingsData DB rows (what SceneBoard reads)' \
              'SA 180 / 1301 / 3299 timeline (SAMGR + SAFWK)' \
              'hisysevent JS_ERROR' \
              'b400 SELinux state (enforce/getenforce/domains/avc)' \
              'b400 OOBE / desktop window nodes' \
              'b401 SA 1301 gate / DataShare BMS order' \
              'ConnectDataShareExtAbility ret=-1' \
              'b403 black-frame guard' \
              'b404 touch / input caps' \
              'b416 touch / screenlock' \
              'b417 gpu' \
              'b418 desktop / bootevent / touch' \
              'b419 mesa panfrost' \
              'b420 gpu fallback'; do
    grep -qF -- "$needle" stage_new/system/bin/kpad_install_desktop.sh || {
        echo "install script is stale (missing: $needle)"; exit 1; }
done
# b397: SettingsData is a singleton.  When its user-0 entry already exists the
# probe MUST skip the install (the old unconditional `bm install -r -u 100`
# every boot is what BMS turned into UpgradeApp -> SceneBoard JS_ERROR storm).
python3 - <<'PYB397'
import pathlib, sys
t = pathlib.Path('stage_new/system/bin/kpad_install_desktop.sh').read_text()
start = t.index('if settingsdata_singleton; then')
pre = t.index('if bundle_installed 0 com.ohos.settingsdata; then', start)
skip = t.index('single-package probe skipped (b397)', pre)
install = t.index('bm install -p "$probe_hap"', pre)
if not (pre < skip < install):
    sys.exit('b397: SettingsData skip is not before the install call')
if 'return 0' not in t[skip:install]:
    sys.exit('b397: SettingsData already-installed branch does not return before install')
# The user-0 identity and app-token observation must still run on the skip path.
if 'kpad_scene_uid' not in t[pre:install]:
    sys.exit('b397: skip path lost the user-0 identity observation')
if 'record_settingsdata_app_token' not in t[skip:install]:
    sys.exit('b397: skip path lost the app-token observation')
print('b397: SettingsData already-installed path skips install and keeps identity/token observation')
PYB397
for needle in 'after-activation watcher' 'desktop_fallback_started' \
              'desktop_post_activation_done' 'run_aa -a com.ohos.sceneboard.MainAbility' \
              'action.system.home' 'appspawn' 'watcher snapshot' 'SA presence' \
              'hilog-boot-kvdataservice.log' 'display_conn=' \
              'caller token bridge (b372)' 'ScreenLock FSM / system-app permission lines' \
              'kpad-boot-pids.log' 'hilog-boot-xcollie.log' \
              'token-bridge.log' '/data/local/tmp mirror' \
              'b374 early activation foundation' 'act-early-foundation.log'; do
    grep -qF -- "$needle" stage_new/system/bin/kpad_after_activation.sh || {
        echo "after-activation watcher is stale (missing: $needle)"; exit 1; }
done
# ndk_symlinks: the loader only searches /system/lib64, so expose ndk/*.so there
python3 - <<'PYN'
import pathlib
root = pathlib.Path('stage_new/system/lib64')
ndk = root / 'ndk'
made = 0
if ndk.is_dir():
    for f in ndk.iterdir():
        if f.name.endswith('.so'):
            link = root / f.name
            if not link.exists() and not link.is_symlink():
                link.symlink_to(f'ndk/{f.name}')
                made += 1
print('ndk symlinks created:', made)
PYN
# keep the wrapper/reference pair for init.ohos in sync
if [ ! -f stage_new/system/bin/init.ohos.real ]; then
    cp -a stage_new/system/bin/init.ohos stage_new/system/bin/init.ohos.real
fi
if [ -f stage_new/system/bin/init.ohos.real ]; then install -m 0755 stage_new/system/bin/init.ohos.real stage_new/system/bin/init.ohos; fi  # restore init.ohos
# init.ohos writes native tokens to /dev/access_token_id; seed a plain file so
# the write succeeds without the Huawei kernel node.
mkdir -p stage_new/dev
: > stage_new/dev/access_token_id
chmod 666 stage_new/dev/access_token_id
strings -a stage_new/system/bin/init > /tmp/stage_init_strings.txt || true
if ! grep -q "harmony-dsu-init b280-atoken" /tmp/stage_init_strings.txt; then echo "staged init is stale (bridge id)"; exit 1; fi
if ! grep -qF "wake_lock[%s]: acquired name=kpad_boot" /tmp/stage_init_strings.txt; then echo "staged init has no b377 wake lock (PID1 must hold kpad_boot before init.ohos)"; exit 1; fi
if ! grep -q "b395-touch" /tmp/stage_init_strings.txt; then echo "staged init is stale (build id)"; exit 1; fi
if ! grep -qF "display: mode=%s (%s) bound %s over %s" /tmp/stage_init_strings.txt; then echo "staged init has no b394 display-mode bind"; exit 1; fi
if ! grep -qF "display: mode %s variant %s missing; base config stays" /tmp/stage_init_strings.txt; then echo "staged init has no b394 display-mode fallback"; exit 1; fi
# NOTE (oss1080): the runtime default is now 1080p; this string only proves the supplied
# PID1 binary still carries the optional native/3K branch (b422+).  It is NOT the default.
if ! grep -qF "display: mode=%s (%s); base configs are already 450 dpi (native 1880x3008)" /tmp/stage_init_strings.txt; then echo "staged init has no b422 native (optional 3K) log"; exit 1; fi
if ! grep -qF "display: display_rotation_fixed -> portrait config bound over %s (mode=%s)" /tmp/stage_init_strings.txt; then echo "staged init has no b422 rotation fallback in every mode"; exit 1; fi
# b394: RS partial render with buffer age -1 draws only the dirty region into
# an alternating buffer; disable it (see graphic.para).  b397 root cause: the
# two switches are parsed by the strtol-style routine at librender_service_base
# 0x80543c with compiled-in default "4"; "false" is EINVAL -> 4 (enabled), so
# b394/b396 never actually turned it off.  The value has to be the integer 0.
grep -qx "rosen.uni.partialrender.enabled=0" stage_new/system/etc/param/graphic.para || { echo "b397: unified partial render is still enabled (must be integer 0, not false)"; exit 1; }
grep -qx "rosen.partialrender.enabled=0" stage_new/system/etc/param/graphic.para || { echo "b397: partial render is still enabled (must be integer 0, not false)"; exit 1; }
for k in rosen.uni.partialrender.enabled rosen.partialrender.enabled; do
    grep -qF -- "$k = graphics:graphics:" stage_new/system/etc/param/graphic.para.dac || {
        echo "b397: partial render switch has no DAC entry: $k"; exit 1; }
done
if grep -q "^rosen.uni.partialrender.enabled=false" stage_new/system/etc/param/graphic.para; then
    echo "b397: partial render still uses the non-numeric false value"; exit 1
fi
# b396: softpipe pays every full-screen blur/filter pass on one core.  These
# RS switches were resolved from librender_service_base.z.so (GetBlurEnabled,
# GetHpsBlurEnabled, GetMotionBlurEnabled, GetMaskLinearBlurEnabled,
# GetHveFilterEnabled, GetForegroundFilterEnabled) and all default to 1.
# (GetRSScreenRoundCornerEnable / persist.rosen.screenroundcornerrcd.enabled
# is deliberately NOT used: b392 proved RCD fast-fails on a null resource.)
for k in persist.sys.graphic.blurEnabled persist.sys.graphic.HpsBlurEnable \
         persist.sys.graphic.motionBlurEnabled persist.sys.graphic.maskLinearBlurEnabled \
         persist.sys.graphic.HveFilterEnable persist.sys.graphic.foregroundFilterEnabled; do
    grep -qx "$k=0" stage_new/system/etc/param/graphic.para || {
        echo "b396: effect switch missing: $k=0"; exit 1; }
    grep -qF -- "$k = graphics:graphics:" stage_new/system/etc/param/graphic.para.dac || {
        echo "b396: effect switch has no DAC entry: $k"; exit 1; }
done
for f in stage_new/system/etc/window/resources/display_manager_config.15k.xml stage_new/system/etc/window/resources/display_manager_config.native.xml; do
    [ -f "$f" ] || { echo "b394: missing display variant $f"; exit 1; }
done
grep -qF "<dpi>259</dpi>" stage_new/system/etc/window/resources/display_manager_config.xml || { echo "oss1080: base dpi is not 259 (1080p default)"; exit 1; }
grep -qF "<dpi>345</dpi>" stage_new/system/etc/window/resources/display_manager_config.15k.xml || { echo "b394: 1.5k dpi is not 345"; exit 1; }
grep -qF "<dpi>259</dpi>" stage_new/system/etc/window/resources/display_manager_config.1080.xml || { echo "b422: 1080p variant dpi is not 259"; exit 1; }
grep -qF "<dpi>450</dpi>" stage_new/system/etc/window/resources/display_manager_config.native.xml || { echo "b422: native variant dpi is not 450"; exit 1; }
grep -qx "1080p" stage_new/system/etc/kpad_display_mode || { echo "oss1080: kpad_display_mode is not 1080p"; exit 1; }
# b395: the Novatek NT36536E touchscreen is the vendor_dlkm module pair
# xiaomi_touch_turner + nt36536e_touch_turner; the HarmonyOS second-stage init
# never runs Android's libmodprobe, so PID1 loads them with finit_module and
# the NVT firmware must be visible via firmware_class (both vendor trees plus
# the /system/etc/kpad-touch fallback).  These are user-supplied Xiaomi blobs.
python3 - <<'PYB395'
import hashlib, pathlib
def blob(path, size, sha):
    p = pathlib.Path(path)
    if not p.is_file():
        raise SystemExit('b395: missing touch blob %s' % path)
    data = p.read_bytes()
    if len(data) != size:
        raise SystemExit('b395: %s size %d != %d' % (path, len(data), size))
    got = hashlib.sha256(data).hexdigest()
    if got != sha:
        raise SystemExit('b395: %s sha256 %s != %s' % (path, got, sha))
mods = {
    'xiaomi_touch_turner.ko':
        (207696, 'd4fdcc3fba8503a517574308a294697d4c6707fa6bc5196cc76c8364b32026af'),
    'nt36536e_touch_turner.ko':
        (1026728, '151619c748fb836268ab5c652eff92457b15493fe0a617358d75ac40bdecfa5f'),
}
for name, spec in mods.items():
    blob('stage_new/system/etc/kpad-touch/' + name, *spec)
fw = {
    'novatek_nt36536_turner_fw_csot.bin':
        (253952, 'fa5aa6f30c9facfba4298e6e6b8033f6885eef8a58eb2f75776607d83924165f'),
    'novatek_nt36536_turner_mp_csot.bin':
        (253952, 'cc8d75675e33d6893d19250d52c4307e731b1f399b06235eb3d3228eda7a5d5d'),
    'turner_nova_thp_config.ini':
        (29864, '02d55895c2b5210be75ec21f9a81b30ae5f1290db1b1010815388e6833eb6ac7'),
    'MP_Setting_Criteria_59A1.csv':
        (91415, '9a0fdd888e890a788d4ac832f1439c61143867a5e0b5187221fdaafa6fdd3729'),
}
for d in ('stage_new/system/etc/kpad-touch', 'stage_new/vendor/firmware',
          'stage_new/system/hm_roots/vendor/firmware'):
    for name, spec in fw.items():
        blob(d + '/' + name, *spec)
src = pathlib.Path('tools/dsu_init_kpad.c').read_text()
a = src.index('touch_insmod("xiaomi_touch_turner.ko"')
b = src.index('touch_insmod("nt36536e_touch_turner.ko"')
if not a < b:
    raise SystemExit('b395: PID1 loads nt36536e before xiaomi_touch_turner')
if '__NR_finit_module' not in src:
    raise SystemExit('b395: PID1 never calls finit_module')
# b408: the call site is periph_modules_load(), which calls touch_modules_load()
# first and then loads the peripheral closure.
call = src.index('    periph_modules_load();')
unveil = src.index('    unveil_image_dirs();')
bind = src.index('partitions: bind mounted %s", dst')
execv = src.index('    char *args[] = {"/system/bin/init.ohos", "--second-stage", NULL};')
if not unveil < bind < call < execv:
    raise SystemExit('b395: touch_modules_load() is not after the vendor binds and before init.ohos')
print('b395: NVT touch modules and firmware blobs verified (order + finit_module)')
PYB395
if ! grep -qF "touch: insmod %s rc=0" /tmp/stage_init_strings.txt; then echo "b395: staged init has no successful finit_module log"; exit 1; fi
if ! grep -qF "touch: insmod %s rc=%ld errno=%d (%s)" /tmp/stage_init_strings.txt; then echo "b395: staged init has no finit_module error log"; exit 1; fi
if ! grep -qF "touch: NVT touchscreen %s after %dms" /tmp/stage_init_strings.txt; then echo "b395: staged init has no NVT ready/MISSING log"; exit 1; fi
if ! grep -qF "touch: firmware %s size=%lld" /tmp/stage_init_strings.txt; then echo "b395: staged init does not log NVT firmware files"; exit 1; fi
if ! grep -qF "touch: firmware_class path=[%s]" /tmp/stage_init_strings.txt; then echo "b395: staged init does not log the firmware_class path"; exit 1; fi
if ! grep -qF "touch: dep %s %s" /tmp/stage_init_strings.txt; then echo "b395: staged init does not log touch module dependencies"; exit 1; fi
if ! grep -qF "touch: inputs:" /tmp/stage_init_strings.txt; then echo "b395: staged init does not log the input device names"; exit 1; fi
# b393: PID1 binds the five fstab paths that had no mount target (/version
# /preload /patch_hw /log /misc) onto fresh /data directories, and disables the
# screen lock for users 0 and 100 by writing the screenlock service's
# screenlock_state.xml (the only stored "has password" state; there is no
# enrolled credential to delete).
if ! grep -qF "partitions: bind mounted %s -> %s (data-backed)" /tmp/stage_init_strings.txt; then echo "staged init has no b393 /data-backed partition binds"; exit 1; fi
if ! grep -qF "screenlock: disabled screen lock for user 0 and 100" /tmp/stage_init_strings.txt; then echo "staged init does not disable the b393 screen lock"; exit 1; fi
if ! grep -qF "screenlock: previous state" /tmp/stage_init_strings.txt; then echo "staged init has no b393 screenlock forensics"; exit 1; fi
if grep -q 'tmpfs_at("/log"' tools/dsu_init_kpad.c; then echo "b393: /log is still a tmpfs (must be the /data/log bind)"; exit 1; fi
grep -qF 'static const char *parts[] = { "version", "preload", "patch_hw", "log", "misc" };' tools/dsu_init_kpad.c || { echo "b393: PID1 does not create the five data-backed partitions"; exit 1; }
grep -qF 'key=\"100\"' tools/dsu_init_kpad.c || { echo "b393: screenlock_state.xml is not written with user 100"; exit 1; }
for p in /data/chipset /data/chipset/el1 /data/chipset/el1/public; do
    grep -qF "$p" tools/dsu_init_kpad.c || { echo "b393: PID1 does not create the user_auth parent $p"; exit 1; }
done
if ! grep -qF "last-boot-cause.txt" /tmp/stage_init_strings.txt; then echo "staged init has no b378 cross-boot summary"; exit 1; fi
if ! grep -qF "# ---- heartbeats ----" /tmp/stage_init_strings.txt; then echo "staged init has no heartbeat marker"; exit 1; fi
if grep -q "render_service probe scheduled" /tmp/stage_init_strings.txt; then echo "staged init still has the render_service probe"; exit 1; fi
if grep -q "satrace scheduled pid" /tmp/stage_init_strings.txt; then echo "staged init still has satrace probes"; exit 1; fi
if grep -q "sahost probe scheduled" /tmp/stage_init_strings.txt; then echo "staged init still has the sahost probe"; exit 1; fi
if grep -q "hilogtap (permanent)" /tmp/stage_init_strings.txt; then echo "staged init still starts hilogtap"; exit 1; fi
# Renderer GL: the donor Mesa 25.0.1 is zink-only and the guest has no Vulkan
# ICD.  Install the OHOS Mesa 26.1 build with softpipe; system lib64 precedes
# the vendor *_impl symlinks in the default loader namespace.
bash tools/install_mesa26.sh
# b384: a transient dequeue failure must not brick the EGL window surface.
# platform_ohos.c sets base.Lost on the first failed dequeue; the NOP below
# keeps the surface retryable (see tools/patch_mesa_lost.py).
python3 tools/patch_mesa_lost.py > /tmp/mesa-lost-patch.log
cat /tmp/mesa-lost-patch.log
# b419: overlay Mesa 26.3.0-devel (Panfrost/kbase + softpipe) and keep the
# already-patched 26.1 softpipe stack in stage_new/system/lib64/kpad-mesa-26.1.
bash tools/install_mesa_panfrost.sh
[ -x stage_new/system/bin/egl_probe ] || { echo "b419: egl_probe missing"; exit 1; }
strings -a stage_new/system/bin/egl_probe | grep -cF "RESULT egl=" || { echo "b419: egl_probe lacks RESULT"; exit 1; }
strings -a stage_new/system/bin/egl_probe | grep -cF "triangle test" || { echo "b419: egl_probe lacks the triangle test"; exit 1; }
# b384 final-state checks for the donor/VDI/MSA hooks that must ship together.
python3 - <<'PYV'
import hashlib, pathlib, struct
want = {
    'stage_new/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so':
        '094477253a80da249e937a9fb8bf1133a78f0032729ce51e100e426ccc70087e',
    'stage_new/system/hm_roots/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so':
        '094477253a80da249e937a9fb8bf1133a78f0032729ce51e100e426ccc70087e',
    'stage_new/system/lib64/libEGL_impl.so':
        '3b5d649433852934c99458e99979184ce6e77662374382bb9051aa597186aa1f',
    'stage_new/system/lib64/libEGL_mesa.so':
        '3b5d649433852934c99458e99979184ce6e77662374382bb9051aa597186aa1f',
    'stage_new/system/lib64/kpad-mesa-26.3/libEGL_impl.so':
        'be4f4f73ab7465cdfb8611b5fdc67e08c4526f25eac24abddb4c6c00747ea9d2',
    'stage_new/system/lib64/kpad-mesa-26.3/libEGL_mesa.so':
        'be4f4f73ab7465cdfb8611b5fdc67e08c4526f25eac24abddb4c6c00747ea9d2',
}
for p, h in want.items():
    d = pathlib.Path(p).read_bytes()
    got = hashlib.sha256(d).hexdigest()
    if got != h:
        raise SystemExit('b384 artifact %s sha256 %s != %s' % (p, got, h))
# The top-level default 26.1 and the backup must keep the b384 NOP; the new
# 26.3 lib has the fix in source (platform_ohos.c update_buffers).
for oldp in ('stage_new/system/lib64/libEGL_impl.so',
             'stage_new/system/lib64/libEGL_mesa.so',
             'stage_new/system/lib64/kpad-mesa-26.1/libEGL_impl.so',
             'stage_new/system/lib64/kpad-mesa-26.1/libEGL_mesa.so'):
    oldd = pathlib.Path(oldp).read_bytes()
    if hashlib.sha256(oldd).hexdigest() != '3b5d649433852934c99458e99979184ce6e77662374382bb9051aa597186aa1f':
        raise SystemExit('b384 old Mesa backup hash changed: %s' % oldp)
    if struct.unpack_from('<I', oldd, 0x38298)[0] != 0xd503201f:
        raise SystemExit('b384 old Mesa backup Lost store is not NOPed: %s' % oldp)
for p in ('stage_new/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so',):
    d = pathlib.Path(p).read_bytes()
    if struct.unpack_from('<I', d, 0x25fe8)[0] != 0xa90a7fea:
        raise SystemExit('b384 display-buffer heap_flags store not patched')
    if struct.unpack_from('<I', d, 0x2d490)[0] != 0x52800020 or \
       struct.unpack_from('<I', d, 0x2d494)[0] != 0xd65f03c0:
        raise SystemExit('b386 DisplayCompress gate not forced true')
    if struct.unpack_from('<I', d, 0x22cf8)[0] != 0x52800000 or \
       struct.unpack_from('<I', d, 0x22cfc)[0] != 0xd65f03c0:
        raise SystemExit('b386 DetermineCompressType not forced 0')
print('b384/b386: heap_flags=0, compression off, Mesa surface retry, and audit composer VDI checks prepared')
PYV
# b384: the interface audit's three composer VDI fixes must be the staged build
# (vblank thread lazy-start, PowerStatus 0=ON/3=OFF, DisplayCapability.props at
# offset 56).  The audit rebuilt it; assert the exact bytes for this release.
# b408: peripheral modules come from the OTA vendor_dlkm tree (the host
# /vendor_dlkm copies of 4 thermal modules are 0-byte turbo-charge masks);
# every copied .ko must be byte-identical to the OTA tree.
# b409: vibrator firmware (OTA vendor/odm tree, sha256 pinned) in all
# firmware search paths, plus the 30-module audio closure.
for f in aw8697_haptic.bin:90966e6f6ef719fffc8226c8cb65c5e296ddce0a950a4c3b359a844a2d0d4b8e \
         aw8697_rtp_1.bin:9a413b131ecf0ccfb02a837ddb33766d8604cc00da7937b79bd363b53c8d7d86; do
    name=${f%%:*}; want=${f##*:}
    for d in stage_new/vendor/firmware stage_new/system/hm_roots/vendor/firmware stage_new/system/etc/kpad-periph; do
        got=$(sha256sum "$d/$name" 2>/dev/null | cut -d' ' -f1)
        [ "$got" = "$want" ] || { echo "b409: $d/$name missing or wrong sha ($got)"; exit 1; }
    done
done
for m in audio_ipi.ko mtk_ghpm.ko mtk_gpueb.ko mtk_gpu_hal.ko mtk_mdpm.ko mtk_pbm.ko \
         mtk_gpufreq_wrapper.ko mi_schedule.ko metis.ko thermal_interface.ko cpufreq_sugov_ext.ko \
         cpudvfs.ko cpuqos_v3.ko cpuqos_ext.ko mtk_ioctl_powerhal.ko mtk_peak_power_budget.ko mtk_scp_ultra.ko \
         mtk_sp_spk_amp.ko powerhal_cpu_ctrl.ko scheduler.ko snd-soc-audiodsp-common.ko \
         snd-soc-mt6681.ko snd-soc-mtk-scp-ultra.ko snd-soc-mtk-common.ko snd-soc-mt6991-afe.ko \
         mtk_dynamic_loading_throttling.ko; do
    [ -s "stage_new/system/etc/kpad-periph/$m" ] || { echo "b409: missing audio module $m"; exit 1; }
done
grep -q 'audio_modules_load' tools/dsu_init_kpad.c || { echo "b409: PID1 has no audio module loader"; exit 1; }
grep -qF '"cpuqos_ext.ko"' tools/dsu_init_kpad.c || { echo "b421: cpuqos_ext.ko is staged but not in the audio closure"; exit 1; }
grep -q 'kpad-periph' tools/dsu_init_kpad.c || { echo "b409: firmware_class path does not include kpad-periph"; exit 1; }
# b417: GPU P0.  The 12 vendor_dlkm GPU companion modules (plus the Arm kbase
# driver itself) are copied from the OTA tree; all are byte-identical to the
# host /vendor_dlkm copies (sha256 checked outside this script).  The kbase
# firmware goes to every firmware search path.  Renderer/display are untouched.
for m in sspm_v3 mtk_qos slbc_mt6991 mtk_gpu_qos ged mtk_gpu_pdma_mt6991 \
         mtk_gpufreq_mt6991 mtk_gpu_iommu_mt6991 mtk_gpu_power_throttling \
         mali_prot_alloc_mt6991_r49 mali_mgm_mt6991_r49 mali_kbase_mt6991_r49; do
    src="/root/kpad_work/kpad_rom/vendordlkm_tree/lib/modules/$m.ko"
    [ -s "$src" ] || { echo "b417: OTA tree has no $src"; exit 1; }
    install -m 0644 "$src" "stage_new/system/etc/kpad-periph/$m.ko"
done
# b422: the OTA extraction (/root/kpad_work/kpad_rom/out) is not always present
# (the vendor tree is re-extracted on demand); keep the already staged firmware
# when its sha256 is the pinned one instead of failing the build.
KPAD_CSFFW_SHA=334fb67648f2ec43f57b24a8972e97b7d54919783d398a88327d7c136fa7de4a
for d in stage_new/vendor/firmware stage_new/system/hm_roots/vendor/firmware stage_new/system/etc/kpad-periph; do
    if [ -f /root/kpad_work/kpad_rom/out/vendor_fs/firmware/mali_csffw.bin ]; then
        install -m 0644 /root/kpad_work/kpad_rom/out/vendor_fs/firmware/mali_csffw.bin "$d/mali_csffw.bin"
    else
        got=$(sha256sum "$d/mali_csffw.bin" 2>/dev/null | cut -d' ' -f1)
        [ "$got" = "$KPAD_CSFFW_SHA" ] || {
            echo "b422: OTA extraction is gone and $d/mali_csffw.bin is missing/wrong ($got)"; exit 1; }
    fi
done
while read -r want name; do
    [ -n "$name" ] || continue
    got=$(sha256sum "stage_new/system/etc/kpad-periph/$name" 2>/dev/null | cut -d' ' -f1)
    [ "$got" = "$want" ] || { echo "b417: $name missing or wrong sha ($got != $want)"; exit 1; }
done <<'B417_MODS'
4952303ad3e37e5cb27ee38cb9398036df93d36b9abd558ce8604a63a331251c sspm_v3.ko
6f56f0a54bcd436d3b4076533ddc9377987e96f0f35dc8d4de3639332aeed794 mtk_qos.ko
9ad0699a56d4187c53d7a3b7491e916ebf19d8ae2ebfd8a8384511bdf7343adf slbc_mt6991.ko
28b74344d2f4783d8aa5c2378fec7bf147bab41ac0dca133a9a94406e4d3329a mtk_gpu_qos.ko
e4ff2a35e3019a97aa587e7453a62b5bed595b6d9b76a29ab245cf0e515c50b8 ged.ko
d97bfd385f21f7545bf4c7ac5f3c3bbdfdf9a858de9cf2f33ea763fe2a04d2b4 mtk_gpu_pdma_mt6991.ko
2932c02a7e56345ea4a603db4766f8d508ae52ce8f3e024763883fe24fa0f3a5 mtk_gpufreq_mt6991.ko
07e56abe0f466beecd73a070cc9c283d937062d3e7f201773273cad238e77ee7 mtk_gpu_iommu_mt6991.ko
4e351df079c88949f01e4dbbe7fac6538bfc7a0f308cde1bebc65eb17ce86dd7 mtk_gpu_power_throttling.ko
b46cdbc84260f2b2f4369a378e491e9b0f6c1ec9d6ef3f319eb86209e212c8c9 mali_prot_alloc_mt6991_r49.ko
d0545e42f5d8efe265746512fd3b782ee983d8b2c51e88fe923a553f0e748742 mali_mgm_mt6991_r49.ko
ad0e0ff25a2918a2e0820257d415b69db60cf6cd72753114c7dcc42fc85b1fa8 mali_kbase_mt6991_r49.ko
B417_MODS
for d in stage_new/vendor/firmware stage_new/system/hm_roots/vendor/firmware stage_new/system/etc/kpad-periph; do
    got=$(sha256sum "$d/mali_csffw.bin" 2>/dev/null | cut -d' ' -f1)
    [ "$got" = "334fb67648f2ec43f57b24a8972e97b7d54919783d398a88327d7c136fa7de4a" ] || {
        echo "b417: $d/mali_csffw.bin missing or wrong sha ($got)"; exit 1; }
done
# b421: every .ko shipped under the two load directories must appear in a
# PID1 load list (touch_insmod/periph_insmod).  cpuqos_ext was staged by b409
# but silently omitted from audio_modules_load until this check.
python3 - <<'PYB421'
import pathlib, re
src = pathlib.Path('tools/dsu_init_kpad.c').read_text()
referenced = set(re.findall(r'"([A-Za-z0-9_.-]+\.ko)"', src))
missing = []
for d in ('stage_new/system/etc/kpad-periph', 'stage_new/system/etc/kpad-touch'):
    for p in sorted(pathlib.Path(d).glob('*.ko')):
        if p.name not in referenced:
            missing.append(str(p))
if missing:
    raise SystemExit('b421: staged modules not in any PID1 load list: ' + ', '.join(missing))
print('b421: every staged .ko is in a PID1 load list')
PYB421
grep -qF 'periph: gz order=gz_trusty_mod,gz_ipc_mod,gz_tz_system,tmem_ffa,mtk_sec_heap' tools/dsu_init_kpad.c || {
    echo "b417: PID1 gz helper order is not gz_trusty->gz_ipc->gz_tz->tmem_ffa->mtk_sec_heap"; exit 1; }
grep -qF 'periph: gpu order=gz_trusty_mod,gz_ipc_mod,gz_tz_system,tmem_ffa,mtk_sec_heap,' tools/dsu_init_kpad.c || {
    echo "b417: PID1 GPU order does not start with the gz chain"; exit 1; }
grep -q 'gz_modules_load' tools/dsu_init_kpad.c || { echo "b417: PID1 has no gz helper group"; exit 1; }
grep -q 'gpu_modules_load' tools/dsu_init_kpad.c || { echo "b417: PID1 has no GPU module loader"; exit 1; }
grep -q 'no_gpu' tools/dsu_init_kpad.c || { echo "b417: PID1 has no no_gpu switch"; exit 1; }
grep -q 'periph: gpu order=' tools/dsu_init_kpad.c || { echo "b417: PID1 has no GPU order log"; exit 1; }
# b418: read the init strings from the file dumped at line ~1484 instead of
# `strings | grep -q`.  With `set -o pipefail`, grep -q exits at the first
# match and strings dies with SIGPIPE -> the pipeline reports 141 and the build
# aborts at random (observed in b418 stage A on 'mali_kbase_mt6991_r49').
grep -qF 'periph: gpu order=' /tmp/stage_init_strings.txt || { echo "b417: staged init lacks the GPU order log"; exit 1; }
grep -qF 'periph: gz order=' /tmp/stage_init_strings.txt || { echo "b417: staged init lacks the gz order log"; exit 1; }
grep -qF 'mali_kbase_mt6991_r49' /tmp/stage_init_strings.txt || { echo "b417: staged init does not load mali_kbase"; exit 1; }
[ -x stage_new/system/bin/kbase_probe ] || { echo "b417: kbase_probe is not executable"; exit 1; }
[ -s stage_new/system/bin/paramd ] || { echo "b417: paramd missing"; exit 1; }
for m in hf_manager.ko mtk_mbox.ko mtk_rpmsg_mbox.ko mtk_tinysys_ipi.ko scp.ko sensorhub.ko mt6681-accdet.ko et7480.ko aw8693x_vibrator.ko; do
    src=/root/kpad_work/kpad_rom/vendordlkm_tree/lib/modules/${m%_mbox.ko}
    case "$m" in
        mtk_mbox.ko) src=/root/kpad_work/kpad_rom/vendordlkm_tree/lib/modules/mtk-mbox.ko ;;
        *) src=/root/kpad_work/kpad_rom/vendordlkm_tree/lib/modules/$m ;;
    esac
    [ -s "$src" ] || { echo "b408: OTA tree has no $src"; exit 1; }
    a=$(sha256sum "$src" | cut -d' ' -f1)
    c=$(sha256sum "stage_new/system/etc/kpad-periph/$m" | cut -d' ' -f1)
    [ "$a" = "$c" ] || { echo "b408: $m differs from the OTA tree ($a vs $c)"; exit 1; }
done
for m in hf_manager.ko mtk_mbox.ko mtk_rpmsg_mbox.ko mtk_tinysys_ipi.ko scp.ko sensorhub.ko mt6681-accdet.ko et7480.ko aw8693x_vibrator.ko; do
    [ -s "stage_new/system/etc/kpad-periph/$m" ] || { echo "b408: missing peripheral module $m"; exit 1; }
done
for f in stage_new/system/etc/window/resources/display_manager_config.xml \
         stage_new/system/etc/window/resources/display_manager_config.15k.xml \
         stage_new/system/etc/window/resources/display_manager_config.native.xml \
         stage_new/sys_prod/etc/window/resources/display_manager_config.xml; do
    grep -q '<buildInDefaultOrientation>2</buildInDefaultOrientation>' "$f" || { echo "b408: $f lacks buildInDefaultOrientation=2 (fixed landscape)"; exit 1; }
done
grep -q 'periph: insmod' tools/dsu_init_kpad.c || { echo "b408: PID1 has no peripheral module loader"; exit 1; }
grep -q 'display_rotation_fixed' tools/dsu_init_kpad.c || { echo "b408: PID1 has no portrait fallback switch"; exit 1; }
# b422: the portrait fallback must work in every render mode (b408 had it only
# inside the 1080p branch), and usb-adb.sh must be guarded before the exec.
grep -qF 'display: display_rotation_fixed -> portrait config bound over %s (mode=%s)' tools/dsu_init_kpad.c || {
    echo "b422: PID1 portrait fallback is not applied in every display mode"; exit 1; }
grep -qF 'display_rotation_fixup(name);' tools/dsu_init_kpad.c || {
    echo "b422: display_mode_bind does not call the rotation fallback"; exit 1; }
grep -qF 'usb-adb.sh absent; ADB left disabled' tools/dsu_init_kpad.c || {
    echo "b422: PID1 still execs a missing usb-adb.sh unconditionally"; exit 1; }
grep -qF 'enable_usb_adb' tools/dsu_init_kpad.c || {
    echo "b422: usb-adb has no runtime opt-in gate"; exit 1; }
grep -q '"bootevent.hdf_devmgr.ready"' stage_new/system/etc/init.cfg || { echo "b411: bootevents lost the bootevent. prefix"; exit 1; }
for m in mtk_imgsys_isp8.ko mtk_imgsys_v4l2.ko mtk_hcp_isp8.ko imgsensor_isp8.ko gz_tz_system.ko mtk_ccuv.ko; do
    [ -s "stage_new/system/etc/kpad-periph/$m" ] || { echo "b412: missing camera module $m"; exit 1; }
done
grep -q 'cam_modules_load' tools/dsu_init_kpad.c || { echo "b412: PID1 has no camera module group"; exit 1; }
grep -q 'rotation_try_bind' tools/dsu_init_kpad.c || { echo "b412: PID1 has no rotation_try runtime switch"; exit 1; }
for m in cfg80211.ko mac80211.ko conninfra.ko connadp.ko wlan_drv_gen4m_6991_6653_triband.ko btmtk_uart_unify.ko gps_scp.ko; do
    [ -s "stage_new/system/etc/kpad-periph/$m" ] || { echo "b411: missing net module $m"; exit 1; }
done
grep -q 'net_modules_load' tools/dsu_init_kpad.c || { echo "b411: PID1 has no net module group"; exit 1; }
grep -q 'no_bootevents' tools/dsu_init_kpad.c || { echo "b413: PID1 has no no_bootevents switch"; exit 1; }
# b424: Wi-Fi / Bluetooth / camera closure.  b411 loaded cfg80211 before
# rfkill, conninfra before connadp, wlan_drv before mtk_mbraink_bridge and
# btmtk before bluetooth; rfkill/libarc4/bluetooth (GKI) were not in the guest
# at all, so b422's installer showed cfg80211=0 mac80211=0 conninfra=0
# wlan_drv=0 btmtk=0.  The camera group also lacked cmdq-sec-drv (imgsys
# depends=) and mtk_mae (mae_isp8 depends=), and loaded imgsensor_isp8 before
# its glue/eeprom dependencies.  All added files are byte-pinned.
while read -r want name; do
    [ -n "$name" ] || continue
    got=$(sha256sum "stage_new/system/etc/kpad-periph/$name" 2>/dev/null | cut -d' ' -f1)
    [ "$got" = "$want" ] || { echo "b424: $name missing or wrong sha ($got != $want)"; exit 1; }
done <<'B424_MODS'
862f496c68a65dde8d689f66ea0cfd3de022b88a3d9bdc15b37f72ca8ee96b3a rfkill.ko
3f2f666b97d8fcb62a721d52e552455ea79855f95ac0ad57f15ec5689d34c47e libarc4.ko
caf95f63496e8b7d9303c5a791afc78e06fa5cd0853a4685516ae72bc140f345 uarthub_drv.ko
2dd1f40fe36b412c5b96acabb0699ebbda465e3113be8df71ca58d303d633c08 bluetooth.ko
8d70da3b0051de726d38bb0fe02aebbe3cf6baec815f91f80164488565a4f0d1 cmdq-sec-drv.ko
aca7da5379fcc958e363871e5c482b01dbecda8581ab8fff1a799917e4f63bfa mtk_mae.ko
bdf7e8f239a1a7e9e9bc47a680a8116adfe39ad094fa5cbc31403cad83ff3f03 WIFI_MT6653_PATCH_MCU_TESTMODE_1_1_hdr.bin
70e66ada225f05df2ec202faff317da2924a01087fd21ff5f4427ce59d687411 WIFI_RAM_CODE_MT6653_TESTMODE_1_1.bin
0ca29c27b5109b757a5c78186aa607077032f69c18b7954f99361f4f3c29dc0b txpowerctrl.cfg
02c7eeb9592eae3ce31fcc4d6ce61cb13420e786c562ada94c7186ba7c2b17f2 wifi.cfg
B424_MODS
for f in stage_new/vendor/etc/wifi/wpa_supplicant.conf:51ccec28eda1bd90e810557d0ebbc72b89ef38631f690a7c9eb89bfccc3c42fc \
         stage_new/vendor/etc/wifi/wpa_supplicant_overlay.conf:d5cc6c93e3c268d4ea58dc2f841e2bb63b4cdf47786379fcc828b71811706b77 \
         stage_new/vendor/etc/wifi/p2p_supplicant_overlay.conf:1015fb8ad1b181821cfe5b535924dca946e6ab66182050df03307b6234145ca0 \
         stage_new/vendor/etc/wifi/nvram/wfnv_desc_data_6653.bin:e49cb13c42f559c8a4f3fb6fbe59c4937fbe2539ce65ddbc267c77d49640200d \
         stage_new/vendor/etc/wifi/nvram/wfnv_desc_map_6653.bin:dc80fdc636c0bbe52c33fabac65795aa04dec6f1409cc272d82bf59d3a1ca559 \
         stage_new/vendor/etc/wifi/models/mtk_qoe_predict.dla:6d2a08ec02004523cea8c66974709869a3046c8ec887142816aba93c86ee8bb3; do
    path=${f%%:*}; want=${f##*:}
    got=$(sha256sum "$path" 2>/dev/null | cut -d' ' -f1)
    [ "$got" = "$want" ] || { echo "b424: $path missing or wrong sha ($got != $want)"; exit 1; }
done
for f in wpa_supplicant.conf wpa_supplicant_overlay.conf p2p_supplicant_overlay.conf \
         nvram/wfnv_desc_data_6653.bin nvram/wfnv_desc_map_6653.bin models/mtk_qoe_predict.dla; do
    [ -s "stage_new/system/hm_roots/vendor/etc/wifi/$f" ] || {
        echo "b424: hm_roots wifi copy missing $f"; exit 1; }
done
grep -qF 'periph: net order=rfkill,cfg80211,libarc4,mac80211,mtk_mbraink,mtk_mbraink_bridge,connadp,connfem,conninfra,connscp,wmt_chrdev_wifi_connac3,wlan_drv_gen4m_6991_6653_triband,wifi_cooling,uarthub_drv,bluetooth,btmtk_uart_unify,gps_pwr,gps_drv_dl_v062,gps_scp,mi_gps_pwr' tools/dsu_init_kpad.c || {
    echo "b424: PID1 net load order is not the dependency order (rfkill first, connadp before conninfra, bridge before wlan_drv, bluetooth before btmtk)"; exit 1; }
grep -qF 'periph: camera order=gz_trusty_mod,gz_ipc_mod,gz_tz_system,tmem_ffa,mtk_sec_heap,gz_main_mod,gz_irq_mod,gz_log_mod,gz_virtio_mod,mtk_ccuv,mtk_mbraink,mtk_mbraink_bridge,mtk_mbraink_v6991,cmdq-sec-drv,mtk_mae,mtk_img_frm_sync,mtk_imgsys_v4l2,mtk_imgsys_cmdq_isp8,mtk_hcp_isp8,mtk_imgsys_isp8,mtk_mae_isp8,isp_pspm_ioctl,imgsensor-glue_isp8,camera_eeprom_v4l2,imgsensor_isp8,camera_af_media' tools/dsu_init_kpad.c || {
    echo "b424: PID1 camera load order does not load cmdq-sec-drv/mtk_mae or imgsensor_isp8 after glue/eeprom"; exit 1; }
grep -qF '"cmdq-sec-drv.ko", "mtk_mae.ko",' tools/dsu_init_kpad.c || { echo "b424: PID1 camera list lacks cmdq-sec-drv/mtk_mae"; exit 1; }
grep -qF 'net-kmsg: snapshot bytes=%ld kept=%d' tools/dsu_init_kpad.c || { echo "b424: PID1 has no post-load kmsg snapshot"; exit 1; }
grep -qF '/data/harmony-logs/init.log' tools/dsu_init_kpad.c || { echo "b424: PID1 does not persist its log to init.log"; exit 1; }
grep -q 'no_audio' tools/dsu_init_kpad.c || { echo "b413: PID1 has no no_audio switch"; exit 1; }
grep -q 'start kpad_boot_events' stage_new/system/etc/init.cfg || { echo "b410: boot job does not start kpad_boot_events"; exit 1; }
[ -x stage_new/system/bin/kpad_boot_events.sh ] || { echo "b410: kpad_boot_events.sh missing"; exit 1; }
grep -q '"name": "kpad_boot_events"' stage_new/system/etc/init.cfg || { echo "b407: init.cfg lost the kpad_boot_events bootevents service"; exit 1; }
grep -q '"bootevents"' stage_new/system/etc/init.cfg || { echo "b407: init.cfg has no bootevents array"; exit 1; }
for v in stage_new/vendor/lib64/libdisplay_composer_vdi_impl.z.so \
         stage_new/system/hm_roots/vendor/lib64/libdisplay_composer_vdi_impl.z.so; do
    got=$(sha256sum "$v" | cut -d' ' -f1)
    [ "$got" = "686650078739582109fd966cb64c0021301c681a8c8276ec236018adc90d972f" ] || {
        echo "b394 composer VDI is not the expected build: $v $got"; exit 1; }
    strings -a "$v" | grep -cF "vblank thread started (vsync/reg path)" || {
        echo "b386 composer VDI lacks the lazy vblank start: $v"; exit 1; }
    strings -a "$v" | grep -cF "CLAMPED avail=" || {
        echo "b386 composer VDI lacks the stride/size clamp: $v"; exit 1; }
    strings -a "$v" | grep -cF "PRESENT setup: display conn=" || {
        echo "b386 composer VDI lacks the per-present display geometry log: $v"; exit 1; }
    strings -a "$v" | grep -cF "composer-frames.txt" || {
        echo "b386 composer VDI lacks the frame dump: $v"; exit 1; }
    strings -a "$v" | grep -cF "FRAME %d: yellow=" || {
        echo "b386 composer VDI lacks the yellow-bar analysis: $v"; exit 1; }
    strings -a "$v" | grep -cF "PRESENT beat n=" || {
        echo "b386 composer VDI lacks the present heartbeat: $v"; exit 1; }
    # b389: HDI composer v1.4/v1.5 flat VDI exports (service dlsyms them; a
    # missing one makes GetDisplayClientTargetProperty return -2).
    for sym in GetDisplayClientTargetProperty SetClientBufferCacheCount \
               GetPanelPowerStatus GetDisplayConnectionType SetDisplayColorGamut \
               GetDisplayVCPFeature SetDisplayVCPFeature GetLayerColor; do
        nm -D --defined-only "$v" | grep -q " T $sym\$" || {
            echo "b389 composer VDI lacks v1.4/v1.5 export $sym: $v"; exit 1; }
    done
    strings -a "$v" | grep -cF "GetDisplayClientTargetProperty -> fmt=" || {
        echo "b389 composer VDI lacks the target-property log: $v"; exit 1; }
    # b391: per-layer table (unique ids, 32 slots), GetDisplayCompChange now
    # reports every live layer as GRAPHIC_COMPOSITION_CLIENT (0) and
    # GetDisplayReleaseFence answers per layer.  Without this RS keeps every
    # layer DEVICE -> DrawLayers skips them -> black client target.
    strings -a "$v" | grep -cF "GetDisplayCompChange: n=%d type=client(%d)" || {
        echo "b391 composer VDI lacks the all-client comp-change log: $v"; exit 1; }
    strings -a "$v" | grep -cF "CreateLayer %dx%d type=%d -> id=%u (live=%d)" || {
        echo "b391 composer VDI lacks the unique layer-id log: $v"; exit 1; }
    strings -a "$v" | grep -cF "PrepareDisplayLayers layers=%d -> client" || {
        echo "b391 composer VDI lacks the per-prepare layer count: $v"; exit 1; }
    strings -a "$v" | grep -cF "SetLayerBuffer id=%u: stored fd=" || {
        echo "b391 composer VDI lacks the per-id layer buffer log: $v"; exit 1; }
    strings -a "$v" | grep -cF "(kept: null handle from cache)" || {
        echo "b391 composer VDI lacks the null-client-handle keep log: $v"; exit 1; }
    # b392: PAGE_FLIP for every frame after the first geometry (no per-frame
    # SETCRTC/panel blackout), flip-event fb lifetime, per-present content
    # sample, source+fence in the PRESENT log, first-16 + change frame scans.
    strings -a "$v" | grep -cF "b403-blackguard" || {
        echo "b403 composer VDI has no black-guard build id: $v"; exit 1; }
    # b403: black-frame protection (hold last good frame + opt-out)
    strings -a "$v" | grep -cF "PRESENT skip-black (hold last good fb=" || {
        echo "b403 composer VDI has no black-frame guard: $v"; exit 1; }
    strings -a "$v" | grep -cF "PRESENT black-shown n=" || {
        echo "b403 composer VDI has no black-shown log: $v"; exit 1; }
    strings -a "$v" | grep -cF "allow_black_frame" || {
        echo "b403 composer VDI has no black-guard opt-out: $v"; exit 1; }
    strings -a "$v" | grep -cF "black_frame_permille" || {
        echo "b403 composer VDI has no black-guard threshold knob: $v"; exit 1; }
    strings -a "$v" | grep -cF "rendermode: %s render=%dx%d panel=%dx%d scaler=%s source=%s" || {
        echo "b394 composer VDI has no virtual render mode: $v"; exit 1; }
    strings -a "$v" | grep -cF "PRESENT scale: src=%dx%d pitch=%d -> scan=%dx%d pitch=%d %s mode=%s took_us=%lld" || {
        echo "b394 composer VDI has no CPU upscale log: $v"; exit 1; }
    strings -a "$v" | grep -cF "GetDisplayCapability render=%dx%d panel=%dx%d mode=%s" || {
        echo "b394 composer VDI does not report the render size: $v"; exit 1; }
    strings -a "$v" | grep -cF "composer-frame-last-small.ppm" || {
        echo "b394 composer VDI has no last-frame preview: $v"; exit 1; }
    strings -a "$v" | grep -cF "PAGE_FLIP ok fb=" || {
        echo "b394 composer VDI lacks the page-flip path: $v"; exit 1; }
    strings -a "$v" | grep -cF "PAGE_FLIP event timeout" || {
        echo "b394 composer VDI lacks the flip-timeout fallback log: $v"; exit 1; }
    strings -a "$v" | grep -cF "PAGE_FLIP: RMFB old fb=" || {
        echo "b394 composer VDI lacks the deferred old-fb release log: $v"; exit 1; }
    strings -a "$v" | grep -cF "PRESENT first: after_load_ms=" || {
        echo "b394 composer VDI lacks the first-present timing log: $v"; exit 1; }
    strings -a "$v" | grep -cF "path=%s src=%s acq=%d wait_us=%d" || {
        echo "b394 composer VDI lacks source/fence in the PRESENT log: $v"; exit 1; }
    strings -a "$v" | grep -cF "sig=%016llx snb=%d/%d" || {
        echo "b394 composer VDI lacks the per-present content sample: $v"; exit 1; }
    strings -a "$v" | grep -cF "PRESENT first-content n=%d after_load_ms=" || {
        echo "b394 composer VDI lacks the first-content milestone log: $v"; exit 1; }
    strings -a "$v" | grep -cF "files=%s scan=%s" || {
        echo "b394 composer VDI lacks the first16/change frame-scan log: $v"; exit 1; }
    # b425: kmsg-independent present/skip stats + the native-mode guard policy +
    # the display-probe-from-query fix (RS used to get 1080x1728 for a 3K panel)
    for needle in "b425 ev=present n=%d ok=1 fb=%u" "b425 ev=skip n=%d snb=%d/%d" \
                  "composer-stats.log" "display probe (query, b425)" \
                  "PRESENT black-guard native: snb=%d/%d is not zero" \
                  "PRESENT geometry: client %dx%d != panel %dx%d"; do
        strings -a "$v" | grep -cF -- "$needle" || {
            echo "b425 composer VDI is stale (missing: $needle): $v"; exit 1; }
    done
done
echo "b394: composer VDI (PAGE_FLIP + 1080p/1.5K virtual render + CPU upscale) in both vendor trees"
# License/attribution gate: every image build must carry the component list,
# and the Mesa MIT prebuilt that this tree ships must still match the hashes
# recorded in tools/mesa26/SOURCE.md.
[ -s ATTRIBUTION.md ] || { echo "ATTRIBUTION.md is missing"; exit 1; }
for needle in 'Mesa' 'MIT' 'hmos2sweet' 'Apache-2.0' 'OpenHarmony' 'Panfrost' \
              'distributeddatamgr' 'security_huks' 'window_window_manager' \
              'anyhmos_xiaomi_sheng' 'screenlock' 'user-supplied'; do
    grep -qF -- "$needle" ATTRIBUTION.md || {
        echo "ATTRIBUTION.md is missing: $needle"; exit 1; }
done
mesa_gallium_sha=$(sha256sum tools/mesa26/libgallium-26.1.0-devel.so | cut -d' ' -f1)
if [ "$mesa_gallium_sha" != "f840cd6cbe5ecf391adc01c4df624123fa7e76fa3792d3ec65730e4b7bae153e" ]; then
    echo "Mesa gallium prebuilt hash changed: $mesa_gallium_sha"; exit 1;
fi
mesa_panfrost_sha=$(sha256sum stage_new/system/lib64/kpad-mesa-26.3/libgallium-26.3.0-devel.so | cut -d' ' -f1)
if [ "$mesa_panfrost_sha" != "20570f85837ddf4c68980bb8c7245cea4b452cd800b131f2404c6bfd66ae0617" ]; then
    echo "Mesa Panfrost gallium hash changed: $mesa_panfrost_sha"; exit 1;
fi
echo "license gate: ATTRIBUTION.md present, Mesa 26.1 source + 26.3 Panfrost gallium sha256 verified"

# b365: the staged root was born from an umask-0077 extraction and the image
# inherited it as 0700.  When the system image is used as / (system-as-root) or
# bind-mounted into an app sandbox, a 0700 root makes every absolute lookup by
# an app uid fail with EACCES (the b360 hilog showed exactly that for
# /system/lib64/libhidebug.so).  A root filesystem must be 0755.
chmod 0755 stage_new
# b421: these directories were created under the extraction umask (0700) and
# a 0700 /system/etc directory blocks every non-root path lookup below it.
for d in stage_new/system/etc/kpad-gpu stage_new/system/etc/kpad-periph \
         stage_new/system/etc/harmony-dsu stage_new/system/etc/kpad-touch \
         stage_new/vendor/etc stage_new/vendor/etc/wifi \
         stage_new/vendor/etc/wifi/nvram stage_new/vendor/etc/wifi/models; do
    [ -d "$d" ] && chmod 0755 "$d"
done
[ "$(stat -c %a stage_new/vendor/etc)" = "755" ] || { echo "b424: /vendor/etc is not 0755 (non-root services cannot read /vendor/etc/wifi)"; exit 1; }
[ "$(stat -c %a stage_new/vendor/etc/wifi)" = "755" ] || { echo "b424: /vendor/etc/wifi is not 0755"; exit 1; }
[ "$(stat -c %a stage_new/system/etc/kpad-gpu)" = "755" ] || { echo "b421: kpad-gpu dir mode is not 0755"; exit 1; }
[ "$(stat -c %a stage_new/system/etc/kpad-periph)" = "755" ] || { echo "b421: kpad-periph dir mode is not 0755"; exit 1; }
[ "$(stat -c %a stage_new/system/etc/harmony-dsu)" = "755" ] || { echo "b421: harmony-dsu dir mode is not 0755"; exit 1; }
ionice -c3 nice -n 19 mkfs.erofs -b4096 -T1700000000 --preserve-mtime /root/kpad_work/kpad-port/out/system-apps.img stage_new
sync
echo "STAGE_A_DONE $(stat -c%s out/system-apps.img)"
