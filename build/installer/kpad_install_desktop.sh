#!/system/bin/sh
# Install the SceneBoard bundle the same way the working OnePlus 13 port did:
# drive bm inside a compat preload from the launcher's mount namespace.
# b356: code:9568392 is bm's own client-side wait expiry (default 180 s), not
# a BMS verdict.  Wait for BMS boot preinstall to settle, ask bm for the 600 s
# maximum, probe one small hap first, verify the bundle through bm dump, and
# capture the real BMS/install hilog instead of only the 9568344 phrases.
set -e
LAUNCHER_PID="${1:-}"
if [ -z "$LAUNCHER_PID" ]; then
    for p in /proc/[0-9]*; do
        n=$(cat "$p/comm" 2>/dev/null || true)
        [ "$n" = "launcher" ] && LAUNCHER_PID=${p#/proc/} && break
    done
fi
# no launcher yet: fall back to init's namespace so bm still gets the compat layer
[ -n "$LAUNCHER_PID" ] || LAUNCHER_PID=1
# OnePlus 13 parity: the token bridge runs first, the bm/AppSpawn compat layer
# second.  For bm the chain is
#   libsamgr_desktop_bridge.so : libop13compat.so
# The bridge supplies the synthetic native token 0x28000000|pid for the
# registered bm process; libop13compat keeps the user-100 foreground override.
export HMOS7_TOKEN_LIBRARY=/system/lib64/libsamgr_desktop_bridge.so
export HMOS7_CLIENT_COMPAT=/system/lib64/libop13compat.so
# /proc/<pid>/cmdline is NUL-separated; search the whole vector rather than
# trusting grep's binary handling.  accountmgr is sa_main[.real] with the
# accountmgr.json profile as argv[1].  SAFWK later rewrites argv (b359 showed
# procs=0 for a live accountmgr), so also accept the init-assigned uid 3058.
account_procs() {
    n=0
    for p in /proc/[0-9]*; do
        if [ -r "$p/cmdline" ]; then
            case "$(cat "$p/cmdline" 2>/dev/null || true)" in
                *accountmgr.json*) n=$((n+1)); continue ;;
            esac
        fi
        if [ -r "$p/status" ]; then
            set -- $(grep '^Uid:' "$p/status" 2>/dev/null)
            [ "${2:-}" = "3058" ] && n=$((n+1))
        fi
    done
    echo "$n"
}

# The wrapper at /system/bin/appspawn execs appspawn.real; accept either
# comm name.  This is the direct process evidence for the next boot.
appspawn_state() {
    out=""
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        n=$(cat "$p/comm" 2>/dev/null || true)
        case "$n" in
            appspawn|appspawn.real) out="$out ${p#/proc/}:$n" ;;
        esac
    done
    echo "${out:-none}"
}


# b361: AppSpawn's stdout (appspawn.log) only carries the wrapper's own
# messages; the real spawn record is its HiLog.  These helpers resolve the
# AppSpawn pid and dump its retained lines from /data/log/hilog.
appspawn_pid() {
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        n=$(cat "$p/comm" 2>/dev/null || true)
        case "$n" in
            appspawn|appspawn.real) echo "${p#/proc/}"; return 0 ;;
        esac
    done
    echo 0
}

# Any process whose cmdline mentions com.ohos.sceneboard, including the
# short-lived appspawn child; used by the post-activation probes.
# SceneBoard is started by Foundation (AMS home/launcher start) once account
# 100 is activated; AppSpawn receives the spawn request over AppSpawn socket.
# This probe captures the process and the matching AppSpawn log lines.
sceneboard_procs() {
    out=""
    for p in /proc/[0-9]*; do
        [ -r "$p/cmdline" ] || continue
        case "$(cat "$p/cmdline" 2>/dev/null || true)" in
            *com.ohos.sceneboard*)
                n=$(cat "$p/comm" 2>/dev/null || true)
                out="$out ${p#/proc/}:${n:-?}"
                ;;
        esac
    done
    echo "${out:-none}"
}

# b367: the main SceneBoard process (cmdline has no ":EngineServiceAbility").
sceneboard_main_pid() {
    for p in /proc/[0-9]*; do
        [ -r "$p/cmdline" ] || continue
        case "$(cat "$p/cmdline" 2>/dev/null || true)" in
            "com.ohos.sceneboard")
                echo "${p#/proc/}"
                return 0
                ;;
        esac
    done
    echo ""
}

# b368: follow a restarted SceneBoard pid too.  Before this, only the pid that
# existed when the fallback started had a per-pid stream; a SIGKILLed app left
# the collector dead and every later instance was only visible through the
# SCB/WMS tag streams (which miss e.g. hdi_servmgr_client, AppDfr, MUSL-SIGCHAIN).
start_scb_child_streams() {
    for ent in $(sceneboard_procs); do
        sp=${ent%%:*}
        case "$sp" in ''|*[!0-9]*) continue ;; esac
        if [ ! -f "/data/local/tmp/scb-$sp.log" ]; then
            /system/bin/hilog -P "$sp" -v epoch > "/data/local/tmp/scb-$sp.log" 2>&1 &
            ACT_SCB_CHILD_PID="$ACT_SCB_CHILD_PID $!"
            echo "=== sceneboard child hilog stream: pid=$sp collector=$! -> /data/local/tmp/scb-$sp.log ==="
        fi
    done
}

# ---------------------------------------------------------------------------
# b398: the SceneBoard MainAbility JS_ERROR loop is now attributable:
#   * the uncaught exception is thrown from the ServiceExtension onCreate
#     (freeze stack: MainAbility.ts:148 onCreate -> :199 initSceneBoard ->
#     SCBGestureNavSetManager.ts:75 init -> :131 dealWithFloatingNavigation ->
#     :224 checkSearchItems -> libsettings getValueSync -> DataShare), and
#     `[JSE845]Call(onCreate)` / `[JSE849]call js func failed: 10` 3 ms apart
#     is napi_pending_exception, i.e. a real JS throw, not a kill;
#   * AppKit's uncatchable handler (appkit main_thread.cpp) reports the
#     exception through hisysevent AAFWK/JS_ERROR with its SUMMARY/REASON and
#     then _exit()s the process; faultloggerd also writes js-error-* files.
# b397's mirrored logs contained neither (no faultlog/hisysevent collection and
# the 1 MiB desktop_install.log was exhausted by raw dumps before the block),
# so the actual exception text is still unknown.  This block is deliberately
# compact and runs right after the SceneBoard milestone (the storm lands at
# uptime ~209-215, the distributeddata crash at ~241), and a background
# watcher keeps appending the same data to /data/harmony-logs/b398-evidence.log
# and /metadata/gsi/dsu/logs/b398-evidence.log so it survives truncation.
b398_evidence() {
    echo "=== b398 evidence: JS error text / SA 180+1301 timeline / settings read (start) ==="
    # b400: SELinux state as seen by PID 1 / SAMGR / the SAs that logged
    # "GetSaWrap SA:180 selinux denied" (display_engine_service, ui_service,
    # multimodalinput) and the AVC lines for service_manager.
    echo "=== b400 SELinux state (enforce/getenforce/domains/avc) ==="
    echo "  enforce=$(cat /sys/fs/selinux/enforce 2>/dev/null || echo missing)"
    echo "  getenforce=$(/system/bin/getenforce 2>/dev/null || echo n/a)"
    echo "  policy=$(ls -l /sys/fs/selinux/policy 2>/dev/null | head -n 1)"
    for c in init samgr foundation appspawn multimodalinput display_engine_service ui_service powermgr accountmgr; do
        for pid in $(pidof "$c" 2>/dev/null | tr ' ' '\n' | head -n 2 || true); do
            echo "  $c pid=$pid attr=$(cat /proc/$pid/attr/current 2>/dev/null || echo '?') ns_enforce=$(cat /proc/$pid/root/sys/fs/selinux/enforce 2>/dev/null || echo '?')"
        done
    done
    echo "  avc service_manager lines=$(dmesg 2>/dev/null | grep -ac 'avc:.*service_manager' || echo 0)"
    dmesg 2>/dev/null | grep -a 'avc:.*service_manager' | tail -n 6 || true
    echo "  avc denied total=$(dmesg 2>/dev/null | grep -ac 'avc:.*denied' || echo 0) permissive1=$(dmesg 2>/dev/null | grep -ac 'permissive=1' || echo 0)"
    echo "=== b400 OOBE / desktop window nodes ==="
    echo "  guide scene requests (hwstartupguide MainAbility)=$(grep -ac 'sceneInfo:com.huawei.hmos.hwstartupguide' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  guide kills in paramd.log=$(grep -ac 'guide: killed' /data/harmony-logs/paramd.log 2>/dev/null || echo 0)"
    for f in /data/harmony-logs/render-direct.log /data/harmony-logs/hilog-boot-all.log; do
        echo "  $f: SCBDesktop=$(grep -ac 'SCBDesktop' "$f" 2>/dev/null || echo 0) SCBStatusBar=$(grep -ac 'SCBStatusBar' "$f" 2>/dev/null || echo 0) OnDraw_SCBDesktop=$(grep -ac 'OnDraw name:SCBDesktop' "$f" 2>/dev/null || echo 0)"
    done
    echo "  SCBOobeManager lines=$(grep -ac 'SCBOobeManager' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  settings helper fails (SetValueExecuteExt)=$(grep -ac 'getDataShareHelper failed' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    # b401: SA 1301 gate + DataShare/BMS ordering evidence.
    echo "=== b401 SA 1301 gate / DataShare BMS order ==="
    echo "  gate marker: $(ls -l /data/service/el1/public/kpad/sa1301_go 2>/dev/null | head -n 1 || echo absent)"
    grep -a 'b401 SA 1301 gate opened' /data/harmony-logs/hilog-boot-all.log /data/harmony-logs/desktop_install.log 2>/dev/null | head -n 2 || true
    grep -a 'SA 1301 held\|SA 1301 gate open' /data/harmony-logs/sa_keepalive.log 2>/dev/null | head -n 8 || true
    dslog=/data/harmony-logs/hilog-boot-datashare.log
    echo "  1050 lines=$(grep -ac 'ret:1050' "$dslog" 2>/dev/null || echo 0) BMS-not-ready=$(grep -ac 'BMS or metaData not ready' "$dslog" 2>/dev/null || echo 0)"
    echo "  1050 first=$(grep -a 'ret:1050' "$dslog" 2>/dev/null | head -n 1 | cut -c1-90 || true)"
    echo "  1050 last =$(grep -a 'ret:1050' "$dslog" 2>/dev/null | tail -n 1 | cut -c1-90 || true)"
    echo "  LIFECYCLE_TIMEOUT in boot hilog=$(grep -ac 'LIFECYCLE_TIMEOUT' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  freeze stacks mentioning createDataShareHelper=$(grep -al 'createDataShareHelper' /data/log/eventlog/freeze/* 2>/dev/null | wc -l)"
    echo "  freeze stacks mentioning registerNavigationInfoSettingData=$(grep -al 'registerNavigationInfoSettingData' /data/log/eventlog/freeze/* 2>/dev/null | wc -l)"
    echo "  FloatingNavigationInfoMgr=$(grep -ac 'FloatingNavigationInfoMgr' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) sceneSessions(guide)=$(grep -ac 'sceneInfo:com.huawei.hmos.hwstartupguide' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  b402: ConnectDataShareExtAbility ret=-1=$(grep -ac 'ConnectDataShareExtAbility.*ret = -1' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) Get metaData fail=$(grep -ac 'Get metaData fail' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    # b413: audio_server crash + /dev/snd timeline, camera insmod errno, A/B switches.
    echo "=== b413 audio / camera errno / A-B ==="
    echo "  switches: no_audio=$(ls /data/service/el1/public/kpad/no_audio 2>/dev/null || echo -) no_bootevents=$(ls /data/service/el1/public/kpad/no_bootevents 2>/dev/null || echo -) no_periph=$(ls /data/service/el1/public/kpad/no_periph 2>/dev/null || echo -) no_camera=$(ls /data/service/el1/public/kpad/no_camera 2>/dev/null || echo -) no_wifi_bt=$(ls /data/service/el1/public/kpad/no_wifi_bt 2>/dev/null || echo -) rotation_try=$(cat /data/service/el1/public/kpad/rotation_try 2>/dev/null || echo unset)"
    grep -a 'audio: asound_cards=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 6 || true
    ls -l /dev/snd 2>/dev/null | head -n 10 || echo "  /dev/snd empty"
    echo "  audio_server now=$(pidof audio_server 2>/dev/null || echo none) audio_host=$(pidof audio_host 2>/dev/null || echo none)"
    for f in $(ls -t /data/log/faultlog/temp/cppcrash-audio* 2>/dev/null | head -n 1); do echo "  --- $f ---"; head -c 4000 "$f"; echo; done
    grep -a 'audio_ipi\|snd-soc\|asound\|audio_server' /data/harmony-logs/hook.log 2>/dev/null | tail -n 8 || true
    echo "  camera insmod lines:"
    grep -a 'periph: insmod mtk_imgsys_isp8\|periph: insmod imgsensor_isp8\|periph: insmod gz_tz_system\|periph: insmod mtk_imgsys_v4l2\|periph: insmod mtk_hcp_isp8\|periph: insmod mtk_ccuv' /data/harmony-logs/hook.log 2>/dev/null | tail -n 10 || true
    echo "  camera nodes/devices: /dev/video*=$(ls /dev/video* 2>/dev/null | tr '\n' ' ') video_class=$(ls /sys/class/video4linux 2>/dev/null | tr '\n' ' ')"
    echo "  camera firmware: $(ls /vendor/firmware 2>/dev/null | grep -aciE 'cam|sensor|imgsensor' || echo 0) matches"
    ls /system/etc/kpad-periph | grep -ciE 'cam|sensor|gz|isp' || true
    echo "  bootevents AB: $(grep -a 'bootevents_ab:' /data/harmony-logs/hook.log 2>/dev/null | tail -n 2)"
    # b416: touch recovery (libevdev fallback) + screenlock NAPI (disabled-lock UI).
    echo "=== b416 touch / screenlock ==="
    echo "  screenlock_state=$(cat /data/service/el1/public/screenlock/screenlock_state.xml 2>/dev/null | tr '\n' ' ')"
    echo "  screenlock_disabled=$(ls /data/service/el1/public/kpad/screenlock_disabled 2>/dev/null || echo absent)"
    grep -aE 'NAPI_IsScreenLockDisabled|NAPI_IsSecureMode|use disabled-lock UI|use nonsecure|GetStrongAuth|BOUNCER_TO_UNLOCK|ENTER_PWD_CHECK|isScreenLockDisabled' \
        /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 24 || true
    echo "  input_compat.log:"
    ls -l /data/harmony-logs/input_compat.log /data/local/tmp/input_compat.log 2>/dev/null || true
    tail -n 48 /data/harmony-logs/input_compat.log 2>/dev/null || true
    echo "  MMI libevdev/OnDevice lines:"
    grep -aE 'LibinputAdapter.*(OnDeviceAdded|open_restricted|OpenDevice)|libevdev|failed to create device' \
        /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 20 || true
    mmipid416=$(pidof multimodalinput 2>/dev/null | head -n 1 || true)
    echo "  MMI pid=$mmipid416 input_fds=$(ls -l /proc/$mmipid416/fd 2>/dev/null | grep -c 'input/event')"
    grep -a 'mmi: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 4 || true
    # b417: GPU P0 (kbase + MTK GPU closure + kbase_probe; renderer stays softpipe).
    echo "=== b417 gpu ==="
    echo "  switches: no_gpu=$(ls /data/service/el1/public/kpad/no_gpu 2>/dev/null || echo -)"
    echo "  gpu-probe.log: $(ls -l /data/harmony-logs/gpu-probe.log 2>/dev/null | head -n 1 || echo absent)"
    echo "  gpu-probe mirror: $(ls -l /metadata/gsi/dsu/logs/gpu-probe.log 2>/dev/null | head -n 1 || echo absent)"
    tail -n 48 /data/harmony-logs/gpu-probe.log 2>/dev/null || true
    grep -a 'gpu-probe: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 8 || true
    echo "  periph gpu/gz lines:"
    grep -aE 'periph: (gz order=|gpu order=|gpu group skipped|insmod .*(mali_kbase|mali_mgm|mali_prot_alloc|ged|sspm_v3|slbc_mt6991|mtk_gpu_qos|mtk_gpufreq_mt6991|mtk_gpu_pdma|mtk_gpu_iommu))' /data/harmony-logs/hook.log 2>/dev/null | tail -n 30 || true
    dn=$(dmesg 2>/dev/null | grep -aciE 'mali|kbase' || true); dn=${dn:-0}
    echo "  dmesg kbase/mali lines=$dn"
    dmesg 2>/dev/null | grep -aiE 'mali|kbase' | tail -n 30 || true
    echo "  proc_modules gpu:"
    for m in mali_kbase_mt6991_r49 mali_mgm_mt6991_r49 mali_prot_alloc_mt6991_r49 ged sspm_v3 mtk_qos slbc_mt6991 mtk_gpu_qos mtk_gpu_pdma_mt6991 mtk_gpufreq_mt6991 mtk_gpu_iommu_mt6991 mtk_gpu_power_throttling gz_tz_system tmem_ffa mtk_sec_heap; do
        c=$(grep -ac "^$m" /proc/modules 2>/dev/null || true); c=${c:-0}
        echo "  proc_modules $m=$c"
    done
    gpu_total=$(grep -acE '^(mali_|ged |mtk_gpu|sspm_v3|slbc_mt6991)' /proc/modules 2>/dev/null || true); gpu_total=${gpu_total:-0}
    kbase_total=$(grep -ac '^mali_kbase' /proc/modules 2>/dev/null || true); kbase_total=${kbase_total:-0}
    echo "  proc_modules gpu_total=$gpu_total kbase_lines=$kbase_total"
    echo "  /dev/mali0:"
    ls -l /dev/mali0 2>&1 | head -n 3 || true
    echo "  /sys/class/misc/mali0:"
    ls -ld /sys/class/misc/mali0 2>&1 || true
    cat /sys/class/misc/mali0/dev 2>&1 || true
    cat /sys/class/misc/mali0/uevent 2>&1 || true
    echo "  gpuinfo: $(cat /sys/devices/platform/soc/48000000.mali/gpuinfo 2>/dev/null || echo missing)"
    # b420: dual Mesa (26.1 CPU default / 26.3 GPU dir), mali0 node, touch mirror.
    echo "=== b420 gpu fallback ==="
    echo "  flags: no_gpu=$(ls /data/service/el1/public/kpad/no_gpu 2>/dev/null || echo absent) mesa_soft=$(ls /data/service/el1/public/kpad/mesa_soft 2>/dev/null || echo absent)"
    echo "  /dev/mali0: $(ls -l /dev/mali0 2>/dev/null | head -n 1 || echo absent)"
    echo "  /sys/class/misc/mali0/dev: $(cat /sys/class/misc/mali0/dev 2>/dev/null || echo absent)"
    echo "  mali_kbase: $(grep -ac '^mali_kbase' /proc/modules 2>/dev/null || echo 0) gpu-probe: $(grep -a 'gpu-probe: ' /data/harmony-logs/gpu-probe.log 2>/dev/null | tail -n 1)"
    echo "  gpu-egl-probe.log: $(ls -l /data/harmony-logs/gpu-egl-probe.log 2>/dev/null | head -n 1 || echo absent)"
    echo "  gpu-egl-probe mirror: $(ls -l /metadata/gsi/dsu/logs/gpu-egl-probe.log 2>/dev/null | head -n 1 || echo absent)"
    tail -n 48 /data/harmony-logs/gpu-egl-probe.log 2>/dev/null || true
    grep -a 'gpu-egl-probe: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 8 || true
    echo "  renderer/gpu fallback:"
    grep -aE 'rendsup: (gpu mode=|gpu fallback ->|started render_service.*gpu=)' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 12 || true
    echo "  mesa layout:"
    for d in /system/lib64 /system/lib64/kpad-mesa-26.1 /system/lib64/kpad-mesa-26.3; do
        for f in libgallium-26.1.0-devel.so libgallium-26.3.0-devel.so libEGL_impl.so libEGL_mesa.so; do
            if [ -f "$d/$f" ]; then
                echo "    $d/$f $(stat -c%s "$d/$f") $(sha256sum "$d/$f" | cut -d' ' -f1)"
            fi
        done
    done
    echo "    26.3: gal_panfrost=$(grep -ac 'panfrost' /system/lib64/kpad-mesa-26.3/libgallium-26.3.0-devel.so 2>/dev/null || echo 0) gal_softpipe=$(grep -ac 'softpipe' /system/lib64/kpad-mesa-26.3/libgallium-26.3.0-devel.so 2>/dev/null || echo 0) egl_pan=$(grep -ac 'OHOS_MESA_PANFROST' /system/lib64/kpad-mesa-26.3/libEGL_impl.so 2>/dev/null || echo 0)"
    echo "    egl_probe: $(ls -l /system/bin/egl_probe 2>/dev/null | head -n 1 || echo absent)"
    echo "  input_compat.log: $(ls -l /data/harmony-logs/input_compat.log 2>/dev/null | head -n 1 || echo absent)"
    echo "  input_compat mirror: $(ls -l /metadata/gsi/dsu/logs/input_compat.log 2>/dev/null | head -n 1 || echo absent)"
    tail -n 32 /data/harmony-logs/input_compat.log 2>/dev/null || true
    grep -aE 'b416 (FAIL|REOPEN|SYNTH)' /data/harmony-logs/input_compat.log 2>/dev/null | tail -n 6 || true
    grep -a 'mmi: t=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 8 || true
    # b418: desktop helper (DataShare), bootevent completion, black-frame guard,
    # touch, lockscreen, account, rotation, sensor, audio, camera.
    echo "=== b418 desktop / bootevent / touch ==="
    echo "  15700010=$(grep -ac '15700010' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) registerSettings_helper_err=$(grep -ac 'registerSettings init helper error' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  SetRootSceneSessionCreated=$(grep -ac 'SetRootSceneSessionCreated' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) JSE849=$(grep -ac 'JSE849' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) LIFECYCLE_TIMEOUT=$(grep -ac 'LIFECYCLE_TIMEOUT' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  PRESENT total=$(dmesg 2>/dev/null | grep -ac 'PRESENT' || echo 0) skip-black=$(dmesg 2>/dev/null | grep -ac 'PRESENT skip-black' || echo 0) black-shown=$(dmesg 2>/dev/null | grep -ac 'PRESENT black-shown' || echo 0) first-content=$(dmesg 2>/dev/null | grep -ac 'PRESENT first-content' || echo 0) allow_black_frame=$(ls /data/service/el1/public/kpad/allow_black_frame 2>/dev/null || echo absent)"
    echo "  PRESENT snb0=$(dmesg 2>/dev/null | grep -a 'PRESENT' | grep -ac 'snb=0' || echo 0)"
    dmesg 2>/dev/null | grep -a 'PRESENT' | tail -n 4 || true
    echo "  cppcrash-sceneboard=$(ls /data/log/faultlog/temp/cppcrash-sceneboard* 2>/dev/null | wc -l) cppcrash-audio=$(ls /data/log/faultlog/temp/cppcrash-audio* 2>/dev/null | wc -l)"
    echo "  bootevents_started=$(ls -l /data/harmony-logs/bootevents_started 2>/dev/null | head -n 1 || echo absent) completed=$(grep -a 'bootevent.boot.completed=true' /dev/kpadparams.store 2>/dev/null | head -n 1 || true)"
    echo "  bootevent watchers=$(grep -ac 'Add watcher keyPrefix bootevent' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    grep -a 'bootevent: completed=\|bootevent: all ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 6 || true
    echo "  watcher notify lines=$(grep -ac 'watcher notify' /data/harmony-logs/paramd.log 2>/dev/null || echo 0)"
    grep -a 'watcher notify' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 8 || true
    echo "  touch: FAIL=$(grep -ac 'b416 FAIL' /data/harmony-logs/input_compat.log 2>/dev/null || echo 0) REOPEN=$(grep -ac 'b416 REOPEN' /data/harmony-logs/input_compat.log 2>/dev/null || echo 0) SYNTH=$(grep -ac 'b416 SYNTH' /data/harmony-logs/input_compat.log 2>/dev/null || echo 0) call=$(grep -ac 'kpad-input-compat b404: call' /data/harmony-logs/input_compat.log 2>/dev/null || echo 0)"
    grep -aE 'b416 (FAIL|REOPEN|SYNTH)' /data/harmony-logs/input_compat.log 2>/dev/null | tail -n 6 || true
    echo "  touch: input_fds=$(ls -l /proc/$mmipid416/fd 2>/dev/null | grep -c 'input/event') maps_input_compat=$(grep -ac 'input_compat' /proc/$mmipid416/maps 2>/dev/null || echo 0) MMI pid=$mmipid416"
    echo "  screenlock: state=$(cat /data/service/el1/public/screenlock/screenlock_state.xml 2>/dev/null | tr '\n' ' ')"
    echo "  huks_soft: $(ls -l /data/harmony-logs/huks_soft.log 2>/dev/null | head -n 1 || echo absent)"
    grep -aE 'huks|Hks|HUKS' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 6 || true
    echo "  account: $(grep -a 'account:' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2)"
    echo "  rotation: $(grep -a 'params: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2)"
    echo "  sensor nodes: sensorhub=$(ls -l /dev/sensorhub 2>/dev/null) motionhub=$(ls -l /dev/motionhub 2>/dev/null)"
    grep -aiE 'HdfSensorInterfaceDriverBind|sensor.*(fail|error)|hf_manager' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    echo "  audio: $(grep -a 'audio: asound_cards=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2)"
    echo "  /dev/snd: $(ls /dev/snd 2>/dev/null | tr '\n' ' ')"
    echo "  audio mods: $(for m in audio_ipi adsp snd_soc_mt6991_afe snd_soc_mtk_common; do c=$(grep -ac "^$m" /proc/modules 2>/dev/null || true); echo -n "$m=${c:-0} "; done)"
    echo "  dmesg periph errors=$(dmesg 2>/dev/null | grep -acE 'periph: (open|insmod).*(failed|errno=)|Unknown symbol' || echo 0)"
    dmesg 2>/dev/null | grep -aE 'periph: (open|insmod).*(failed|errno=)|Unknown symbol|imgsys_isp8|imgsensor_isp8' | tail -n 10 || true
    echo "  camera: video=$(ls /dev/video* 2>/dev/null | tr '\n' ' ') imgsys_isp8=$(grep -ac '^mtk_imgsys_isp8' /proc/modules 2>/dev/null || echo 0) imgsensor_isp8=$(grep -ac '^imgsensor_isp8' /proc/modules 2>/dev/null || echo 0) gz_tz=$(grep -ac '^gz_tz_system' /proc/modules 2>/dev/null || echo 0)"
    echo "  sensors proc: hf_manager=$(grep -ac '^hf_manager' /proc/modules 2>/dev/null || echo 0) sensorhub=$(grep -ac '^sensorhub' /proc/modules 2>/dev/null || echo 0)"
    # b419: Mesa 26.3.0-devel Panfrost on mali_kbase with softpipe fallback.
    echo "=== b419 mesa panfrost ==="
    echo "  flags: no_gpu=$(ls /data/service/el1/public/kpad/no_gpu 2>/dev/null || echo absent) mesa_soft=$(ls /data/service/el1/public/kpad/mesa_soft 2>/dev/null || echo absent)"
    echo "  gpu-egl-probe.log: $(ls -l /data/harmony-logs/gpu-egl-probe.log 2>/dev/null | head -n 1 || echo absent)"
    echo "  gpu-egl-probe mirror: $(ls -l /metadata/gsi/dsu/logs/gpu-egl-probe.log 2>/dev/null | head -n 1 || echo absent)"
    tail -n 64 /data/harmony-logs/gpu-egl-probe.log 2>/dev/null || true
    grep -a 'gpu-egl-probe: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 12 || true
    echo "  renderer gpu mode:"
    grep -aE 'rendsup: started render_service.*gpu=|Mesa Panfrost self-crash|Mesa Panfrost segvguard|switching to softpipe' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 12 || true
    echo "  mesa driver lines:"
    grep -aE 'ohos: using (Panfrost|software)|MESA-LOADER|RenderFrame|GLES' /data/harmony-logs/render-direct.log 2>/dev/null | tail -n 12 || true
    echo "  mesa libs:"
    for f in libgallium-26.3.0-devel.so libEGL_impl.so libEGL_mesa.so libGLESv2_impl.so; do
        if [ -f "/system/lib64/$f" ]; then
            echo "    $f $(stat -c%s "/system/lib64/$f") $(sha256sum "/system/lib64/$f" | cut -d' ' -f1)"
        fi
    done
    echo "    NEEDED libgallium=$(grep -ac 'libgallium-26.3.0-devel.so' /system/lib64/libEGL_impl.so 2>/dev/null || echo 0) gallium_panfrost=$(grep -ac 'panfrost' /system/lib64/libgallium-26.3.0-devel.so 2>/dev/null || echo 0) gallium_softpipe=$(grep -ac 'softpipe' /system/lib64/libgallium-26.3.0-devel.so 2>/dev/null || echo 0)"
    echo "    egl OHOS_MESA_PANFROST=$(grep -ac 'OHOS_MESA_PANFROST' /system/lib64/libEGL_impl.so 2>/dev/null || echo 0) OHOS_MESA_SOFTWARE=$(grep -ac 'OHOS_MESA_SOFTWARE' /system/lib64/libEGL_impl.so 2>/dev/null || echo 0) kbase_env=$(grep -ac 'PAN_KMOD_RESTRICT_TO_BACKENDS' /system/lib64/libgallium-26.3.0-devel.so 2>/dev/null || echo 0)"
    echo "  old 26.1 backup: $(ls /system/lib64/kpad-mesa-26.1 2>/dev/null | tr '\n' ' ')"
    echo "  egl_probe: $(ls -l /system/bin/egl_probe 2>/dev/null | head -n 1 || echo absent)"
    # b412: rotation runtime switch/params, camera nodes, mic capture, account state.
    echo "=== b412 rotation / camera / mic / account ==="
    echo "  buildInDefaultOrientation(sys)=$(grep -ao '<buildInDefaultOrientation>[0-9]*' /system/etc/window/resources/display_manager_config.xml 2>/dev/null | head -n 1) rotation_try=$(cat /data/service/el1/public/kpad/rotation_try 2>/dev/null || echo unset)"
    grep -a 'rotation_try:\|display: mode=' /data/harmony-logs/hook.log 2>/dev/null | tail -n 6 || true
    grep -a 'params: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 24 || true
    grep -aE 'set default rotation|defaultScreen rotation|DumpConfig: buildInDefaultOrientation|isRotationLocked|ScreenSessionManager processing' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 10 || true
    echo "  camera: video*=$(ls /dev/video* 2>/dev/null | tr '\n' ' ') cams=$(ls /dev/camera* 2>/dev/null | tr '\n' ' ')"
    for m in mtk_imgsys_isp8 mtk_imgsys_v4l2 mtk_hcp_isp8 imgsensor_isp8 gz_tz_system mtk_ccuv; do c=$(grep -ac "^$m" /proc/modules 2>/dev/null || echo 0); echo "  proc_modules $m=$c"; done
    grep -a 'periph: camera order=\|periph: camera group skipped' /data/harmony-logs/hook.log 2>/dev/null | tail -n 3 || true
    echo "  cameradaemon=$(pidof camera_service 2>/dev/null || echo none) camera_host=$(pidof camera_host 2>/dev/null || echo none) HDI cam lines=$(grep -ac 'CameraHdi\|camera_host\|imgsys' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    grep -aiE 'camera|imgsys' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    echo "  --- mic / capture ---"
    grep -a -i 'capture' /proc/asound/pcm 2>/dev/null | head -n 8 || echo "  (no /proc/asound/pcm)"
    head -n 12 /proc/asound/pcm 2>/dev/null || true
    echo "  /dev/snd: $(ls /dev/snd 2>/dev/null | tr '\n' ' ')"
    grep -a 'audio: asound_cards=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2 || true
    echo "  audio input device lines: $(grep -aci 'input device\|AUDIO_DEVICE_IN\|AudioCapturer' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    grep -aiE 'input device|AUDIO_DEVICE_IN|AudioCapturer|capture' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    echo "  --- account ---"
    echo "  account pids: $(pidof accountmgr 2>/dev/null || echo none) account files: $(ls /data/service/el1/public/account 2>/dev/null | tr '\n' ' ')"
    grep -aiE 'account|AccountSA|accountmgr' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    # b411 mega batch: bootevents started marker, net group, sensorhub bridge, audio crash files.
        echo "=== b424 wifi / bt / keys ==="
        echo "  build: $(grep -a 'build b' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 1)"
        echo "--- PID1 init.log (module load results) ---"
        grep -aE 'periph: (net|insmod (rfkill|cfg80211|libarc4|mac80211|mtk_mbraink|connadp|connfem|conninfra|connscp|wmt_chrdev|wlan_drv|bluetooth|btmtk|cmdq|mtk_mae|mtk_imgsys|mtk_img_frm|imgsensor|camera_eeprom)|net-kmsg)|net-kmsg:' \\
            /data/harmony-logs/init.log 2>/dev/null | tail -n 60 || true
        echo "--- net-kmsg snapshot (post-load kernel lines) ---"
        grep -aE 'Unknown symbol|request_firmware|wlan_drv|conninfra|connadp|connfem|btmtk|bluetooth|Bluetooth|rfkill|imgsys_isp8|imgsensor_isp8|mtk_mae' \\
            /data/harmony-logs/net-kmsg.log 2>/dev/null | tail -n 40 || true
        echo "--- module ledger (/proc/modules) ---"
        for m in rfkill cfg80211 libarc4 mac80211 mtk_mbraink mtk_mbraink_bridge connadp connfem conninfra connscp wmt_chrdev_wifi_connac3 wlan_drv_gen4m btmtk_uart_unify bluetooth uarthub_drv cmdq_sec_drv mtk_mae mtk_imgsys_isp8 mtk_imgsys_v4l2 mtk_hcp_isp8 mtk_mae_isp8 imgsensor_isp8 imgsensor_glue_isp8 camera_eeprom_v4l2 camera_af_media; do
            c=$(grep -ac "^${m}" /proc/modules 2>/dev/null)
            echo "  module $m=${c:-0}"
        done
        echo "--- interfaces ---"
        ls -l /sys/class/net/ 2>/dev/null || true
        for n in /sys/class/net/wlan0/address /sys/class/net/wlan0/operstate /sys/class/ieee80211/phy0/index /sys/class/bluetooth/hci0/address /sys/class/bluetooth/hci0/type; do
            [ -r "$n" ] && echo "  $n=$(cat "$n" 2>/dev/null)"
        done
        echo "--- device nodes ---"
        ls -l /dev/rfkill /dev/wmtWifi /dev/stpbt /dev/hwbt /dev/fw_log_bt 2>&1 | head -n 12
        for r in /sys/class/rfkill/rfkill*; do
            [ -d "$r" ] || continue
            echo "  rfkill $(cat "$r/name" 2>/dev/null) type=$(cat "$r/type" 2>/dev/null) state=$(cat "$r/state" 2>/dev/null) soft=$(cat "$r/soft" 2>/dev/null) hard=$(cat "$r/hard" 2>/dev/null)"
        done
        echo "--- wifi/bt services ---"
        for cp in /proc/[0-9]*/comm; do
            c=$(cat "$cp" 2>/dev/null)
            case "$c" in wifi_host|wifi_manager_service|bluetooth_service|bt_host|softbus_server) echo "  pid=${cp#/proc/} comm=$c";; esac
        done
        echo "--- paramd net/key lines ---"
        grep -aE 'net: |key-raw:|key-sub:' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 70 || true
        echo "--- audio_server volume-key subscribe (hilog) ---"
        grep -aE 'SubscribeVolumeKeyEvents|RegisterVolumeKeyInfo keyType: Volume|KeyEventInputSubscribeManager' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 12 || true
        echo "--- MMI key event nodes (hilog) ---"
        grep -aE 'OnDeviceAdded id:0|OnDeviceAdded id:1|KeyEvent|SubscribeKeyEvent' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 12 || true
        echo "--- kmsg net/bt lines (tail) ---"
        grep -aE 'Unknown symbol|conninfra|wlan_drv|wmt|btmtk|Bluetooth: hci|rfkill|imgsys_isp8|imgsensor_isp8' /data/harmony-logs/kmsg.txt 2>/dev/null | tail -n 20 || true
    echo "=== b411 mega ==="
    echo "  bootevents_started=$(ls -l /data/harmony-logs/bootevents_started 2>/dev/null || echo absent) kpad_boot_events_pid=$(pidof kpad_boot_events 2>/dev/null || echo none)"
    grep -a 'Add watcher keyPrefix bootevent' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 14 || true
    grep -a 'started' /data/harmony-logs/bootevents_started 2>/dev/null || true
    echo "  init.cfg kpad_boot_events: $(grep -a -A12 'kpad_boot_events' /system/etc/init.cfg 2>/dev/null | head -n 14)"
    echo "  net group: wlan0=$(ls -d /sys/class/net/wlan0 2>/dev/null || echo none) phy=$(ls -d /sys/class/ieee80211/phy0 2>/dev/null || echo none) rfkill=$(ls -l /dev/rfkill 2>/dev/null || echo none) hci=$(ls -d /sys/class/bluetooth/hci0 2>/dev/null || echo none)"
    for m in cfg80211 mac80211 conninfra connadp wlan_drv_gen4m btmtk gps_drv gps_scp; do c=$(grep -ac "^$m" /proc/modules 2>/dev/null || echo 0); echo "  proc_modules $m=$c"; done
    grep -a 'periph: net order=\|periph: net group skipped' /data/harmony-logs/hook.log 2>/dev/null | tail -n 4 || true
    echo "  sensorhub: $(ls -l /dev/sensorhub /dev/motionhub /dev/hf_manager 2>/dev/null | tr '\n' ' ')"
    echo "  sensor HDF bind lines: $(grep -ac 'HdfSensorInterfaceDriverBind\|sensor_host' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    grep -a 'HdfSensorInterfaceDriverBind\|hdi_sensor' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 6 || true
    echo "  SA 3601: $(grep -ac 'Publish SA:3601' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) SA 3602: $(grep -ac 'Publish SA:3602' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  audio crash files:"
    ls -lt /data/log/faultlog/temp 2>/dev/null | head -n 8 || true
    for f in $(ls -t /data/log/faultlog/temp/cppcrash-audio* 2>/dev/null | head -n 1); do echo "  --- $f ---"; head -c 3000 "$f"; echo; done
    echo "  tfa98xx: $(ls -l /system/etc/kpad-periph/tfa98xx.cnt 2>/dev/null || echo absent)"
    echo "  JS error raw (unfiltered tail):"
    grep -a 'JS_ERROR\|JSE849' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 6 || true
    # b410: capture the JS_ERROR text/stack, hisysevent properly, bootevents service state.
    echo "=== b410 js error text / bootevents service ==="
    echo "  faultlog temp: $(ls /data/log/faultlog/temp 2>/dev/null | tr '\n' ' ')"
    for f in $(ls -t /data/log/faultlog/temp/jsstack-* 2>/dev/null | head -n 1) $(ls -t /data/log/faultlog/temp/cppcrash-* 2>/dev/null | head -n 1); do
        echo "  --- $f bytes=$(wc -c < "$f" 2>/dev/null || echo 0) ---"
        head -c 6000 "$f" 2>/dev/null || true
        echo
    done
    echo "  hisysevent -l -g FAULT -m 20:"
    /system/bin/hisysevent -l -g FAULT -m 20 2>&1 | head -n 40 || true
    echo "  hisysevent -l -s 0 -e 9999999999 -m 40 (first lines):"
    /system/bin/hisysevent -l -s 0 -e 9999999999 -m 40 2>&1 | head -n 20 || true
    echo "  AppKit JS_ERROR / JSE849 raw lines (full):"
    grep -aE 'JS_ERROR|JSE849|JSE845' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 12 || true
    echo "  freeze dir: $(ls /data/log/eventlog/freeze 2>/dev/null | tr '\n' ' ')"
    echo "  bootevents service: pid=$(pidof kpad_boot_events 2>/dev/null || echo none) script=$(ls -l /system/bin/kpad_boot_events.sh 2>/dev/null | head -n 1)"
    echo "  init watchers (bootevent):"
    grep -aE 'Add watcher keyPrefix bootevent' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 14 || true
    echo "  init boot service lines:"
    grep -aE 'kpad_boot_events|bootevent.boot.completed' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 10 || true
    echo "  bootevent store:"
    grep -a 'bootevent' /dev/kpadparams.store 2>/dev/null | tail -n 14 || true
    echo "  --- touch/MMI ---"
    echo "  input_compat logs: harmony=$(ls -l /data/harmony-logs/input_compat.log 2>/dev/null || echo absent) tmp=$(ls -l /data/local/tmp/input_compat.log 2>/dev/null || echo absent) permissions: $(ls -ld /data/harmony-logs 2>/dev/null)"
    tail -n 30 /data/harmony-logs/input_compat.log 2>/dev/null || true
    tail -n 20 /data/local/tmp/input_compat.log 2>/dev/null || true
    mmipid=$(pidof multimodalinput 2>/dev/null | head -n 1 || true)
    echo "  mmi_pid=$mmipid maps lines:"
    [ -n "$mmipid" ] && grep -a 'input_compat\|kpad_input' /proc/$mmipid/maps 2>/dev/null | head -n 6 || true
    [ -n "$mmipid" ] && ls -l /proc/$mmipid/fd 2>/dev/null | grep -a 'input' | head -n 8 || true
    grep -a 'mmi: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 8 || true
    # b409 vibrator firmware + audio batch 2 (read-only diagnostics).
    echo "=== b409 audio / vibrator firmware ==="
    echo "  fw vendor=$(ls -l /vendor/firmware/aw8697_haptic.bin /vendor/firmware/aw8697_rtp_1.bin 2>/dev/null | wc -l)/2 periph=$(ls -l /system/etc/kpad-periph/aw8697_haptic.bin /system/etc/kpad-periph/aw8697_rtp_1.bin 2>/dev/null | wc -l)/2"
    echo "  firmware_class.path=$(cat /sys/module/firmware_class/parameters/path 2>/dev/null)"
    echo "  audio kpad-periph ko=$(ls /system/etc/kpad-periph/*.ko 2>/dev/null | wc -l)"
    for m in audio_ipi mtk_ghpm mtk_gpueb snd_soc_mt6991_afe mtk_scp_ultra mtk_sp_spk_amp snd_soc_mtk_common snd_soc_mt6681; do
        c=$(grep -ac "^$m \|^$(echo $m | tr '_' '_')_\|^${m}" /proc/modules 2>/dev/null || echo 0)
        echo "  proc_modules $m=$c"
    done
    grep -a 'periph: audio order=\|periph: insmod snd-\|periph: insmod audio_ipi' /data/harmony-logs/hook.log 2>/dev/null | tail -n 12 || true
    echo "  asound cards: $(ls /proc/asound 2>/dev/null | tr '\n' ' ')"
    cat /proc/asound/cards 2>/dev/null | head -n 6 || true
    echo "  /dev/snd: $(ls /dev/snd 2>/dev/null | tr '\n' ' ')"
    grep -a 'audio: asound_cards=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2 || true
    echo "  audio_server=$(pidof audio_server 2>/dev/null || echo none) audio_host=$(pidof audio_host 2>/dev/null || echo none) audio_policy=$(pidof audio_policy_service 2>/dev/null || echo none)"
    echo "  audio crash files: $(ls /data/log/faultlog/temp 2>/dev/null | grep -ac 'audio_server' || echo 0)"
    grep -a 'AudioActiveDevice\|AudioCoreServiceEntry\|audiohost\|audio_server' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    echo "  dmesg audio: $(dmesg 2>/dev/null | grep -aci 'audio\|snd\|afe\|adsp' || echo 0) lines"
    dmesg 2>/dev/null | grep -aiE 'mtk-afe|snd|audio_ipi|adsp|audio_dsp' | tail -n 8 || true
    # b408 peripherals batch 1: vibrator aw8693x, sensor closure, accdet, fixed landscape.
    echo "=== b408 peripherals ==="
    echo "  kpad-periph files: $(ls /system/etc/kpad-periph 2>/dev/null | wc -l)"
    ls -l /system/etc/kpad-periph 2>/dev/null | head -n 12 || true
    for m in aw8693x_vibrator hf_manager sensorhub scp mtk_mbox mtk_rpmsg_mbox mtk_tinysys_ipi mt6681_accdet et7480; do
        c=$(grep -ac "^$m \|^${m}_" /proc/modules 2>/dev/null || echo 0)
        echo "  proc_modules $m=$c"
    done
    grep -a 'modules: proc_modules=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2 || true
    echo "  periph nodes: $(ls -l /dev/haptics /dev/ar /dev/hf_manager /dev/sensorhub /dev/motionhub 2>/dev/null | wc -l) of 5"
    ls -l /dev/haptics /dev/ar /dev/hf_manager /dev/sensorhub /dev/motionhub 2>/dev/null || true
    grep -a 'periph-node:' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 6 || true
    echo "  leds: $(ls /sys/class/leds 2>/dev/null | grep -ac vibrator || echo 0) vibrator*; input names: $(cat /sys/class/input/event*/device/name 2>/dev/null | grep -acE 'aw-haptic|vibrator|Headset|NVTCap' || echo 0) matched/haptic"
    echo "  dmesg peripheral probe: haptic=$(dmesg 2>/dev/null | grep -aci 'aw8693\|haptic' || echo 0) hf_manager=$(dmesg 2>/dev/null | grep -aci 'hf_manager' || echo 0) sensorhub=$(dmesg 2>/dev/null | grep -aci 'sensorhub' || echo 0) scp=$(dmesg 2>/dev/null | grep -aci 'tinysys\|scp' || echo 0)"
    dmesg 2>/dev/null | grep -aiE 'aw8693|haptic_hv|hf_manager|sensorhub|tinysys|scp:|accdet' | tail -n 10 || true
    grep -a 'periph: insmod\|periph: order' /data/harmony-logs/hook.log 2>/dev/null | tail -n 12 || true
    echo "  --- rotation ---"
    echo "  buildInDefaultOrientation: system=$(grep -ac 'buildInDefaultOrientation>2' /system/etc/window/resources/display_manager_config.xml 2>/dev/null || echo 0) sys_prod=$(grep -ac 'buildInDefaultOrientation>2' /sys_prod/etc/window/resources/display_manager_config.xml 2>/dev/null || echo 0) 15k=$(grep -ac 'buildInDefaultOrientation>2' /system/etc/window/resources/display_manager_config.15k.xml 2>/dev/null || echo 0) native=$(grep -ac 'buildInDefaultOrientation>2' /system/etc/window/resources/display_manager_config.native.xml 2>/dev/null || echo 0)"
    echo "  rotationPolicy=$(grep -ao '<rotationPolicy>[0-9]*' /system/etc/window/resources/display_manager_config.xml 2>/dev/null | head -n 1) supportRotateWithSensor=$(grep -ao '<supportRotateWithSensor>[a-z]*' /system/etc/window/resources/display_manager_config.xml 2>/dev/null | head -n 1) rotation_fixed_file=$(ls /data/service/el1/public/kpad/display_rotation_fixed 2>/dev/null || echo absent)"
    grep -a 'rotation\|Rotation\|orientation' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | grep -ai 'display_manager\|DMS\|window' | tail -n 6 || true
    # b407: DataShare block fix + touch rejection evidence + boot events.
    echo "=== b407 datashare / touch / bootevents ==="
    echo "  SCBOobeManager 15700010=$(grep -ac '15700010' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) LIFECYCLE_TIMEOUT=$(grep -ac 'LIFECYCLE_TIMEOUT' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) SetRoot=$(grep -ac 'SetRootSceneSessionCreated' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  freeze stacks: total=$(ls /data/log/eventlog/freeze 2>/dev/null | wc -l) createDataShareHelper=$(grep -al 'createDataShareHelper' /data/log/eventlog/freeze/* 2>/dev/null | wc -l) registerNavigationInfo=$(grep -al 'registerNavigationInfoSettingData' /data/log/eventlog/freeze/* 2>/dev/null | wc -l)"
    echo "  PRESENT snb tally: $(dmesg 2>/dev/null | grep -a 'PRESENT ok' | grep -ac 'snb=0/' || echo 0) snb=0 / $(dmesg 2>/dev/null | grep -ac 'PRESENT ok' || echo 0) total; nonblack $(dmesg 2>/dev/null | grep -a 'PRESENT ok' | grep -acE 'snb=[1-9][0-9]*/4352' || echo 0)"
    echo "  input_compat.log (harmony-logs): $(ls -l /data/harmony-logs/input_compat.log 2>/dev/null || echo absent) alt: $(ls -l /data/local/tmp/input_compat.log 2>/dev/null || echo absent)"
    tail -n 40 /data/harmony-logs/input_compat.log 2>/dev/null || true
    tail -n 20 /data/local/tmp/input_compat.log 2>/dev/null || true
    echo "  MMI libinput open lines:"
    dmesg 2>/dev/null | grep -a 'open_restricted' | tail -n 8 || true
    grep -a 'open_restricted' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    echo "  libinput reject strings: $(grep -acE 'min == max|kernel bug: device has min|tagged as supported|Invalid abs' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    grep -aE 'min == max|tagged as supported|device has min|Invalid abs' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    echo "  event2 caps (paramd):"
    grep -a 'input-cap: event2 ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 3 || true
    echo "  init bootevents:"
    grep -a -A4 '"bootevents"' /system/etc/init.cfg 2>/dev/null | head -n 12 || true
    echo "  init bootevent watcher/subscription lines:"
    grep -aE 'bootevent\.boot\.completed|Add watcher|watcher bootevent' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 8 || true
    # b406 starter pack (WP1 boot events, WP2 diagnostics, WP4 keys,
    # WP5 ArkWeb/SA8350/IME, WP13 preinstall counts).  Read-only.
    echo "=== b406 starter pack ==="
    echo "--- WP1 boot events ---"
    grep -a 'bootevent' /dev/kpadparams.store 2>/dev/null | tail -n 20 || echo "  (no /dev/kpadparams.store)"
    echo "  splash param lines: $(dmesg 2>/dev/null | grep -ac 'splash: param' || echo 0) bootanimation.started=$(dmesg 2>/dev/null | grep -ac 'bootanimation.started' || echo 0) ready=$(dmesg 2>/dev/null | grep -ac 'bootanimation.ready' || echo 0)"
    echo "  paramd wait lines: $(grep -ac 'wait bootevent' /data/harmony-logs/paramd.log 2>/dev/null || echo 0) timeouts=$(grep -ac 'wait bootevent.* timed out' /data/harmony-logs/paramd.log 2>/dev/null || echo 0)"
    echo "  init cfgs waiting boot.completed: $(grep -al 'bootevent.boot.completed' /system/etc/init/*.cfg 2>/dev/null | wc -l)"
    grep -a 'bootevent: completed=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 3 || true
    echo "--- WP2 modules / battery / bm counts ---"
    grep -a 'modules: loaded=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 2 || true
    echo "  /proc/modules=$(wc -l < /proc/modules 2>/dev/null || echo 0) modules.load=$(wc -l < /vendor_dlkm/lib/modules/modules.load 2>/dev/null || echo 0) modules.dep=$(wc -l < /vendor_dlkm/lib/modules/modules.dep 2>/dev/null || echo 0)"
    echo "  vendor_dlkm has: $(ls /vendor_dlkm/lib/modules 2>/dev/null | grep -acE 'aw8693|mt6681|accdet' || echo 0) of aw8693/mt6681/accdet"
    for ps in /sys/class/power_supply/*; do
        [ -e "$ps/type" ] || continue
        echo "  battery: $(basename $ps) type=$(cat $ps/type 2>/dev/null) present=$(cat $ps/present 2>/dev/null) capacity=$(cat $ps/capacity 2>/dev/null) status=$(cat $ps/status 2>/dev/null) health=$(cat $ps/health 2>/dev/null)"
    done
    echo "  bm dump -a lines: $(timeout 25 /system/bin/bm dump -a 2>/dev/null | wc -l) user0_json=$(ls /data/local/tmp/bm-installed-0-*.json 2>/dev/null | wc -l) user100_json=$(ls /data/local/tmp/bm-installed-100-*.json 2>/dev/null | wc -l)"
    echo "  preinstall: declared_hap=$(ls /system/app/*/*.hap 2>/dev/null | wc -l) declared_hsp=$(ls /system/app/*/*.hsp 2>/dev/null | wc -l) app_dirs=$(ls -d /system/app/*/ 2>/dev/null | wc -l)"
    echo "--- WP4 keys (read-only) ---"
    grep -a 'input-cap: event[01] keys=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 4 || true
    echo "  mmi key-subscribe lines: $(grep -ac 'SubscribeKeyEvent\|RegisterKey' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "--- WP5 ArkWeb / SA8350 / IME ---"
    echo "  arkwebcore dir: $(ls -d /data/app/el1/bundle/public/com.huawei.hmos.arkwebcore 2>/dev/null || echo missing) arkwebcore_hap_hits=$(grep -ac 'arkwebcore' /data/harmony-logs/desktop_install.log 2>/dev/null || echo 0)"
    echo "  SA8350 publish=$(grep -ac 'Publish SA:8350' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) nwebspawn_pid=$(pidof nwebspawn 2>/dev/null || echo none) app_fwk_update=$(pidof app_fwk_update_service 2>/dev/null || echo none)"
    echo "  inputmethod JS_ERROR=$(grep -ac 'inputmethod.*JS_ERROR\|JS_ERROR.*inputmethod' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0) inputmethod_proc=$(pidof inputmethod 2>/dev/null || echo none)"
    # b404: touch device identity + ABS table (donor libinput rejects devices
    # with optional ABS axes whose min == max) and the libkpad_input_compat log.
    echo "=== b404 touch / input caps ==="
    for n in event0 event1 event2 event3 event4 event5; do
        d=/sys/class/input/$n/device
        [ -e "$d/name" ] || continue
        # b405: no tr in the guest image; $(cat) already strips the newline
        echo "  $n name=$(cat "$d/name" 2>/dev/null) phys=$(cat "$d/phys" 2>/dev/null) uniq=$(cat "$d/uniq" 2>/dev/null) id=$(cat "$d/id/bustype" 2>/dev/null):$(cat "$d/id/vendor" 2>/dev/null):$(cat "$d/id/product" 2>/dev/null):$(cat "$d/id/version" 2>/dev/null)"
        echo "     abs_bits=$(cat "$d/capabilities/abs" 2>/dev/null)"
        echo "     (sysfs absinfo/prop absent on this kernel; paramd input-cap ioctl lines below have min/max and props)"
    done
    ls -l /dev/input/event2 2>/dev/null || echo "  no /dev/input/event2"
    echo "  b405: MMI environ/maps preload proof:"
    mmipid=$(pidof multimodalinput 2>/dev/null | head -n 1 || true)
    if [ -n "$mmipid" ]; then
        echo "    mmi_pid=$mmipid environ_match=$(grep -ac 'libkpad_input_compat.so' /proc/$mmipid/environ 2>/dev/null || echo 0) maps_match=$(grep -ac 'libkpad_input_compat.so' /proc/$mmipid/maps 2>/dev/null || echo 0) gid=$(grep -a '^Gid:' /proc/$mmipid/status 2>/dev/null)"
        grep -a 'libkpad_input_compat' /proc/$mmipid/maps 2>/dev/null | head -n 2 || true
    else
        echo "    no multimodalinput process"
    fi
    echo "  b405: /dev/input nodes:"
    ls -l /dev/input 2>/dev/null | head -n 10 || true
    echo "  input_compat.log (tail 20):"
    tail -n 20 /data/harmony-logs/input_compat.log 2>/dev/null || echo "  (absent: preload did not run or MMI never called libevdev_new_from_fd)"
    echo "  MMI libinput lines (OnDeviceAdded/open_restricted/libevdev/reject):"
    grep -aE 'LibinputAdapter.*(OnDeviceAdded|OpenDevice|open_restricted|libevdev|Invalid|ignore)|open_restricted|libevdev.*(min|Invalid|fail)' /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 12 || true
    echo "  paramd input-cap lines:"
    grep -a 'input-cap:' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 20 || true

    # b403: black-frame protection (composer VDI holds the last good frame).
    echo "=== b403 black-frame guard ==="
    echo "  opt-out allow_black_frame=$(ls /data/service/el1/public/kpad/allow_black_frame 2>/dev/null || echo absent) threshold_permille=$(cat /data/service/el1/public/kpad/black_frame_permille 2>/dev/null || echo default-10)"
    echo "  PRESENT skip-black=$(dmesg 2>/dev/null | grep -ac 'PRESENT skip-black' || echo 0) black-shown=$(dmesg 2>/dev/null | grep -ac 'PRESENT black-shown' || echo 0)"
    dmesg 2>/dev/null | grep -a 'PRESENT skip-black' | tail -n 5 || true
    dmesg 2>/dev/null | grep -a 'PRESENT black-shown' | tail -n 3 || true
    dmesg 2>/dev/null | grep -a 'PRESENT black-guard' | tail -n 2 || true
    echo "  PRESENT beat (skips/blacks):"
    dmesg 2>/dev/null | grep -a 'PRESENT beat' | tail -n 3 || true
    echo "  PRESENT ok / beat totals: ok=$(dmesg 2>/dev/null | grep -ac 'PRESENT ok' || echo 0) beat=$(dmesg 2>/dev/null | grep -ac 'PRESENT beat' || echo 0) skip=$(dmesg 2>/dev/null | grep -ac 'PRESENT skip-black' || echo 0)"
    echo "  vdi build: $(dmesg 2>/dev/null | grep -a 'b403-blackguard' | head -n 1 | cut -c1-160 || true)"
    # b425: composer-stats.log is the reliable (kmsg-independent) present/skip
    # record: every present and every held frame, plus a 2 s / 32-frame summary.
    echo "=== b425 composer-stats (file, not kmsg) ==="
    for f in /data/harmony-logs/composer-stats.log /metadata/gsi/dsu/logs/composer-stats.log; do
        [ -f "$f" ] || continue
        echo "--- $f bytes=$(wc -c < "$f" 2>/dev/null || echo 0) lines=$(wc -l < "$f" 2>/dev/null || echo 0) ---"
        echo "  present=$(grep -ac 'ev=present' "$f" 2>/dev/null || echo 0) skip=$(grep -ac 'ev=skip' "$f" 2>/dev/null || echo 0) last_n=$(grep -a 'ev=' "$f" 2>/dev/null | tail -n 1 | sed 's/.* ev=//' | cut -c1-40)"
        grep -a 'ev=skip' "$f" 2>/dev/null | tail -n 8 || true
        grep -a 'ev=present' "$f" 2>/dev/null | tail -n 12 || true
        echo "  non-zero snb presents: $(grep -a 'ev=present' "$f" 2>/dev/null | grep -av 'snb=0/' | wc -l)"
    done
    echo "  renderer screen size (RS view): $(grep -a 'GetScreenActiveMode' /data/harmony-logs/render-direct.log 2>/dev/null | tail -n 1 | sed 's/.*GetScreenActiveMode/GetScreenActiveMode/' || true)"
    echo "  display probe / geometry lines: $(dmesg 2>/dev/null | grep -aE 'harmony-composer: (display probe \(query|PRESENT geometry|PRESENT black-guard native|rendermode)' | tail -n 3 | tr '\n' '|' || true)"
    echo "  b402: helper paths in this boot (fast-fail expected): createDataShareHelper_freeze=$(grep -al 'createDataShareHelper' /data/log/eventlog/freeze/* 2>/dev/null | wc -l) GetFeatureInterface=$(grep -ac 'GetFeatureInterface' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
    echo "  paramd datashare/mmi lines:"
    grep -a 'datashare: \|mmi: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 12 || true
    # b399: b398 looked for /data/log/hisysevent/* and
    # /data/log/faultlog/faultlogger/js-error-*; neither exists on this image.
    # The event store is /data/log/hiview (hiview DB) and the only interface
    # is /system/bin/hisysevent -l.  faultloggerd writes to
    # /data/log/faultlog/temp (cppcrash-*, jsstack-*; see
    # /system/etc/faultloggerd_config.json).  JS_ERROR is reported by AppKit
    # (ability_runtime main_thread.cpp) into hisysevent domain AAFWK with
    # SUMMARY/REASON = the real exception text.
    echo "--- hisysevent (AAFWK/JS_ERROR etc. via hisysevent -l) ---"
    echo "  --- /data/log/hiview ---"
    ls -lt /data/log/hiview 2>/dev/null | head -n 15 || true
    if [ -x /system/bin/hisysevent ]; then
        echo "  --- AAFWK JS_ERROR (last 8) ---"
        /system/bin/hisysevent -l -c WHOLE_WORD -o AAFWK -n JS_ERROR -m 8 2>&1 | head -n 30 || true
        echo "  --- FRAMEWORK PROCESS_KILL (last 6) ---"
        /system/bin/hisysevent -l -c WHOLE_WORD -o FRAMEWORK -n PROCESS_KILL -m 6 2>&1 | head -n 20 || true
        echo "  --- FRAMEWORK APP_HICOLLIE / SERVICE_TIMEOUT (last 6 each) ---"
        /system/bin/hisysevent -l -c WHOLE_WORD -o FRAMEWORK -n APP_HICOLLIE -m 4 2>&1 | head -n 12 || true
        /system/bin/hisysevent -l -c WHOLE_WORD -o FRAMEWORK -n SERVICE_TIMEOUT -m 4 2>&1 | head -n 12 || true
    else
        echo "  no /system/bin/hisysevent"
    fi
    echo "--- faultlog files (faultloggerd temp) ---"
    ls -lt /data/log/faultlog 2>/dev/null | head -n 15 || true
    ls -lt /data/log/faultlog/temp 2>/dev/null | head -n 20 || true
    echo "  --- newest temp file ---"
    for f in $(ls -t /data/log/faultlog/temp/* 2>/dev/null | head -n 1); do
        echo "  --- $f bytes=$(wc -c < "$f" 2>/dev/null || echo 0) ---"
        head -c 3000 "$f" 2>/dev/null || true
        echo
    done
    echo "--- JS throw chain in the boot hilog (counts) ---"
    all=/data/harmony-logs/hilog-boot-all.log
    for pat in "JSE845" "JSE849" "Kill Reason:Js Error" "checkSearchItems" "getValueSync err msg" "dataShareHelper from proxy is null" "GetSaWrap SA:180 not start" "GetSaWrap SA:3299 not start" "ConnectSA: Failed to GetSystemAbility" "Get metaData fail" "GetDistributedDataManager" "Publish SA:1301" "Start-SA:1301" "rm DeadSA:1301" "process will exit"; do
        echo "  $pat = $(grep -ac "$pat" "$all" 2>/dev/null || echo 0)"
    done
    echo "--- JS throw chain tail ---"
    grep -aE "checkSearchItems|getValueSync err msg|dataShareHelper from proxy is null|ConnectSA: Failed|GetSaWrap SA:180|GetSaWrap SA:3299|Get metaData fail|Publish SA:1301|Start-SA:1301|SA_LOAD_DURATION" \
        "$all" /data/harmony-logs/hilog-boot-appconnect.log /data/harmony-logs/hilog-boot-extconnect.log \
        /data/harmony-logs/hilog-boot-saclient.log 2>/dev/null | tail -n 60 || true
    echo "--- SettingsData DB rows (what SceneBoard reads) ---"
    for t in SETTINGSDATA USER_SETTINGSDATA_100 USER_SETTINGSDATA_SECURE_100; do
        for db in /data/app/el1/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db \
                  /data/app/el1/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db; do
            [ -f "$db" ] || continue
            echo "  db=$db table=$t rows=$(/system/bin/sqlite3 "$db" "select count(*) from $t;" 2>/dev/null || echo ?)"
            /system/bin/sqlite3 "$db" "select KEYWORD||'='||VALUE from $t limit 60;" 2>/dev/null | tr '\n' ' ' || true
            echo
        done
    done
    echo "--- SA 180 / 1301 / 3299 timeline (SAMGR + SAFWK) ---"
    grep -aE "SA:180|SA:1301|SA:3299|SA 180|SA 1301|SA 3299" "$all" 2>/dev/null | tail -n 60 || true
    echo "--- SA on-demand / scheduler evidence (SAMGR, b399) ---"
    slog=/data/harmony-logs/hilog-boot-samgr.log
    for pat in "insert onDemand SA:" "Scheduler SA:180" "Scheduler SA:3299" "Scheduler SA:401" "Scheduler SA:1301" "is unloading" "abilityStateScheduler is nullptr" "GetOnDemandSystemAbilityIds" "NF SA:180" "NF SA:401"; do
        echo "  $pat = $(grep -ac "$pat" "$slog" 2>/dev/null || echo 0)"
    done
    grep -aE "insert onDemand SA:|is unloading|abilityStateScheduler is nullptr|GetOnDemandSystemAbilityIds|SA:180 is" "$slog" 2>/dev/null | tail -n 30 || true
    echo "  --- sa_keepalive.log probes ---"
    grep -aE "probe SA|API divergence|LOST|start b3" /data/harmony-logs/sa_keepalive.log 2>/dev/null | tail -n 50 || true
    echo "--- DataShare BMS / BMS-proxy evidence (b399) ---"
    dlog=/data/harmony-logs/hilog-boot-datashare.log
    for pat in "BMS service not ready to complete" "GetBundleMgrProxy is nullptr" "CalledInfo failed" "Get metaData fail" "GetFeatureInterface" "BMS or metaData not ready"; do
        echo "  $pat = $(grep -ac "$pat" "$dlog" 2>/dev/null || echo 0)"
    done
    grep -aE "BMS service not ready|GetBundleMgrProxy|GetBundleInfo failed" "$dlog" 2>/dev/null | tail -n 20 || true
    echo "  --- DataShare slow requests ---"
    grep -aE "over time|cost:[0-9]" /data/harmony-logs/hilog-boot-datashare.log /data/harmony-logs/hilog-boot-dhdata.log 2>/dev/null | tail -n 20 || true
    echo "--- MMI (multimodalinput) init / input fd ---"
    mmi=$(pidof multimodalinput 2>/dev/null)
    mmi=${mmi%% *}
    echo "  mmi_pid=${mmi:-none}"
    if [ -n "${mmi:-}" ]; then
        ls -l /proc/"$mmi"/fd 2>/dev/null | grep -E '/dev/input|-> /dev/input' || echo "  no /dev/input fd open"
        for t in /proc/"$mmi"/task/*; do
            st=$(cat "$t/stat" 2>/dev/null)
            set -- $st
            printf '  tid=%s state=%s wchan=%s\n' "${t#/proc/$mmi/task/}" \
                "${3:-?}" "$(cat "$t/wchan" 2>/dev/null)"
        done | head -n 20
    fi
    grep -aE "LibinputAdapter|open_restricted|setting_DataShare|Ces: Failed|GetSaWrap SA:180|GetSaWrap SA:3299|SubscribeCommonEvent fail|SclockKit" "$all" 2>/dev/null | tail -n 40 || true
    echo "=== b398 evidence (end) ==="
}

# b398: background evidence watcher.  Every 5 s append SA presence, SceneBoard
# pids and the latest JS_ERROR/SIGABRT counters; every 30 s also snapshot the
# hisysevent + faultlog files.  Both the /data/harmony-logs copy (pulled) and
# the /metadata copy (survives a truncated script) are written.
b398_start_watch() {
    # b399: b398's watcher ran every 5 s and spawned five
    # `kpad_sa_keepalive --check` processes plus six greps over the growing
    # hilog-boot-all.log each tick; that is pure CPU/IO on a device whose
    # RenderFrame already takes 3.5-4 s, and the b398 boot went black.  Now it
    # is 30 s, checks only 1301/180/3299, and asks hisysevent for the JS_ERROR
    # text once per 2 min (no file scans at all).
    (
        w=/data/harmony-logs/b398-evidence.log
        n=0
        while [ "$n" -lt 120 ]; do
            up=$(cat /proc/uptime 2>/dev/null); up=${up%% *}
            {
                printf -- "--- t=%ss procs=%s" "${up}" "$(sceneboard_procs)"
                for sa in 1301 180 3299; do
                    rc=0
                    env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check "$sa" >/dev/null 2>&1 || rc=$?
                    printf ' SA%s=%s' "$sa" "$rc"
                done
                echo
            } >> "$w" 2>/dev/null || true
            if [ $((n % 4)) -eq 0 ] && [ -x /system/bin/hisysevent ]; then
                {
                    echo "--- t=${up}s hisysevent JS_ERROR ---"
                    /system/bin/hisysevent -l -c WHOLE_WORD -o AAFWK -n JS_ERROR -m 2 2>&1 | head -n 6
                } >> "$w" 2>/dev/null || true
            fi
            n=$((n+1)); sleep 30
        done
    ) &
    echo "=== b398 evidence watcher started (pid=$!) -> /data/harmony-logs/b398-evidence.log ==="
}

# b394: hwstartupguide (OOBE wizard) is launched by SceneBoard when the boot
# guide has not completed; b393 app-crash.log shows 27 distinct
# .hwstartupguide processes in 11 minutes and the composer's alternating
# black frames have a 230x230 non-black square where that window sits.  Keep
# its per-pid hilog so the next boot either proves the crash loop or the
# watchdog kill, and so the JS error that kills it is visible.
start_guide_streams() {
    for p in /proc/[0-9]*; do
        [ -r "$p/cmdline" ] || continue
        case "$(cat "$p/cmdline" 2>/dev/null || true)" in
            *com.huawei.hmos.hwstartupguide*)
                gp=${p#/proc/}
                case "$gp" in ''|*[!0-9]*) continue ;; esac
                if [ ! -f "/data/local/tmp/guide-$gp.log" ]; then
                    /system/bin/hilog -P "$gp" -v epoch > "/data/local/tmp/guide-$gp.log" 2>&1 &
                    echo "=== guide hilog stream: pid=$gp collector=$! -> /data/local/tmp/guide-$gp.log ==="
                fi
                ;;
        esac
    done
}

# b394: SceneBoard's early Js Error kills happen as soon as the bundle is
# started (before the activation gate), while the existing per-pid watcher only
# ran after activation.  Watch from here (a few seconds into the installer) so
# every SceneBoard pid gets a full hilog stream; AppKit's "message:"/"stack:"
# lines are in those streams, not in the SCB tag.
start_pid_watcher() {
    (
        i=0
        while [ "$i" -lt 900 ]; do
            start_scb_child_streams
            start_guide_streams
            i=$((i+1))
            sleep 1
        done
    ) &
    echo "=== pid watcher started: collector=$! (sceneboard + hwstartupguide per-pid hilog, 900s) ==="
}

boot_markers() {
    out=""
    for f in /metadata/gsi/dsu/booted /metadata/gsi/dsu/harmony_marker.txt \
             /data/service/el1/public/account/.dsu-boot-proof; do
        out="${out}$(ls -l "$f" 2>&1);"
    done
    echo "$out"
}

# b355 evidence for 9568344.  BMS scans <root>/etc/app for the roots returned
# by GetCfgDirList(); with const.cust.config_dir_layer unset those are only
# /system:/chipset:/sys_prod:/chip_prod, while the capability list lives under
# /system/variant/tablet/base.  Record both copies and the sceneboard entry.
# The exact BMS HiLog line (no has preinstall capability / signature verify
# failed in capability list / not allow use privilege extension) tells which
# branch of the 0x920058 check fired.
app_config_evidence() {
    echo "=== app configs ==="
    for f in /system/etc/app/install_list_capability.json \
             /system/variant/tablet/base/etc/app/install_list_capability.json \
             /system/etc/app/install_list_permissions.json; do
        ls -l "$f" 2>&1
    done
    echo "=== sceneboard capability entry ==="
    grep -A16 '"com.ohos.sceneboard"' /system/etc/app/install_list_capability.json 2>/dev/null | head -20 || true
    # b382: SCB crash-reboot escalation + the SettingsData singleton entry that
    # makes bm install -u 100 map to user 0 (BMS GetConfirmUserId).
    echo "=== SCB crash reboot config (b382) ==="
    grep -n 'supportSCBCrashReboot' /system/etc/ams_service_config.json 2>/dev/null || true
    echo "=== settingsdata capability entry ==="
    grep -A14 '"com.ohos.settingsdata"' /system/etc/app/install_list_capability.json 2>/dev/null | head -18 || true
}

# ---- b356: BMS readiness, bm wait budget, and real BMS log capture --------
# uptime_s: whole seconds since boot; used to time every bm call.
uptime_s() {
    up=""
    read up rest < /proc/uptime 2>/dev/null || true
    whole=${up%%.*}
    case "$whole" in ''|*[!0-9]*) whole=0;; esac
    echo "$whole"
}

foundation_pid() {
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        if [ "$(cat "$p/comm" 2>/dev/null)" = "foundation" ]; then
            echo "${p#/proc/}"
            return 0
        fi
    done
    return 0
}

# paramd records every SET it handles in /dev/kpadparams.store as
# "<mono> <name>=<value>".  The donor param client's GetParameter() reads the
# init parameter trie, which never sees paramd's dynamic SETs, so "param get"
# still shows the .para default; read the store instead.
param_store_get() {
    line=$(grep -a " $1=" /dev/kpadparams.store 2>/dev/null | tail -n 1 || true)
    v=${line#* }
    v=${v#"$1="}
    echo "$v"
}

bm_dump() {
    timeout "${BM_DUMP_TIMEOUT:-20}" /system/bin/desktop_client "$LAUNCHER_PID" "$@" 2>/dev/null
}

# b381: "installed for user N" needs the per-user BundleInfo entry, and
# neither bm dump signal used before proves it.  BMS DumpBundleInfo falls back
# to DEFAULT_USERID when the requested user has no userInfo
# (bundle_mgr_host_impl.cpp: GetBundleUserInfo(bundle, userId) ||
# GetBundleUserInfo(bundle, DEFAULT_USERID) || ...), and GetResponseUserId()
# returns user 0's applicationInfo; `bm dump -a -u 100` uses the same
# GetResponseUserId fallback.  So a user-0-only bundle appears in BOTH user
# 100 outputs.  b380's SettingsData is exactly that: `bm dump -n ... -u 100`
# returned 21416 bytes but applicationInfo.uid=10021 (user 0), and the
# installer therefore skipped the explicit user-100 install.
# Accept only a dump whose applicationInfo.uid belongs to the requested user.
bundle_installed() {
    user=$1
    bundle=$2
    installed_dump=/data/local/tmp/bm-installed-${user}-${bundle}.json
    bm_dump bm dump -n "$bundle" -u "$user" > "$installed_dump" 2>/dev/null || true
    [ -s "$installed_dump" ] || return 1
    /system/bin/kpad_scene_uid "$installed_dump" "$bundle" "$user" >/dev/null 2>&1
}

sceneboard_installed() {
    bundle_installed "$1" com.ohos.sceneboard
}

# b382: SettingsData is a singleton in install_list_capability.json.  The b381
# probe demanded a user-100 BundleInfo entry (uid 20010021) and could never get
# one: BMS BaseBundleInstaller::GetConfirmUserId maps a singleton install to
# DEFAULT_USERID regardless of the requested -u (donor libbms 0x3c44d0:
# "isSingleton || u1Enable" && !otaInstall -> return 0).  The OnePlus 13
# reference has exactly the same layout (preinstall-plan: com.ohos.settingsdata
# singleton=true, user=0; the live provider runs as uid 20027 = user 0), and its
# DataShare connect for user 100 succeeds because InnerBundleInfo::
# GetResponseUserId(100) falls back to the user-0 entry.  So user 0 is the only
# identity a singleton can have; read the capability list instead of guessing.
settingsdata_capability() {
    sed -n '/"bundleName": "com.ohos.settingsdata"/,/^    }/p' \
        /system/etc/app/install_list_capability.json 2>/dev/null
}
settingsdata_singleton() {
    settingsdata_capability | grep -q '"singleton": *true'
}

# b362: fall back to the uid BMS itself reported for the install when the
# detailed `bm dump -n` JSON is unusable.  b361's identity probe only got a
# 66-byte dump (never printed: `tr` does not exist in this image), so the
# SceneBoard sandbox roots were never prepared.  foundation logs the PACKAGE_CHANGED
# event with the exact uid; /data/local/tmp/bms-install-hilog.log is the
# `hilog -P <foundation>` stream captured around the install.  The AppSpawn
# lock-bundle line (`AddLockBundleRef: ... uid=20010012, bundleName=
# com.ohos.sceneboard`) is an equally exact second source during activation.
scene_uid_from_bms_log() {
    for f in /data/local/tmp/bms-install-hilog.log /data/local/tmp/act-foundation.log \
             /data/local/tmp/act-appspawn.log /metadata/gsi/dsu/hilog/hilog-all.txt; do
        [ -f "$f" ] || continue
        uid=$(grep -a "bundleName:com.ohos.sceneboard, action:usual.event.PACKAGE_CHANGED, userId:100" \
                "$f" 2>/dev/null | tail -n 1 | sed 's/.*uid://; s/[^0-9].*//')
        case "$uid" in
            ''|*[!0-9]*) uid="" ;;
        esac
        if [ -z "$uid" ]; then
            uid=$(grep -a "new lockPath /mnt/sandbox/100/com.ohos.sceneboard_preunlock, uid=" \
                    "$f" 2>/dev/null | tail -n 1 | sed 's/.*uid=//; s/,.*//')
            case "$uid" in
                ''|*[!0-9]*) uid="" ;;
            esac
        fi
        if [ -n "$uid" ] && [ "$uid" -ge 20000000 ] && [ "$uid" -lt 20200000 ]; then
            echo "$uid"
            return 0
        fi
    done
    return 1
}

# b356: 9568392 is bm's own client-side wait expiry, not a BMS verdict.  bm
# carries InstallParam.waitTime (default 180 s: mov w8,#0xb4 at 0x34f08,
# accepted range 180..600 at 0x35390/0x353a0) into its status receiver and
# waits for the final OnStatusChanged callback; on expiry it returns
# 0x920088 = 9568392, which the bm message table renders as
# "error: operation time out." (0x186f4 add w8,w20,#0x87 / 0x18700 string).
# A 53-module SceneBoard install competing with BMS's own boot preinstall
# therefore needs the maximum window.
BM_WAIT=600
BM_PROBE_WAIT=180
INSTALL_USER=100

# b375: event-driven BMS/account gating.  b374 deleted the BMS wait and started
# the 53-module install at t≈65.  With a wiped /data, BMS is still in its
# first-boot scan then: every bm call fails with the generic
# "error: failed to execute your command." while foundation logs
# "Bms not ready" and even "bm dump -a" fails.  BMS is SA 401 (libbms) inside
# foundation; its boot preinstall publishes "BmsStartEvent end" and sets
# bootevent.bms.main.bundles.ready=true.  Wait for those events (or for SA 401
# plus a working bm dump -a) instead of a fixed sleep.  BMS_READY_TIMEOUT is a
# safety bound only: the loop ends as soon as the event appears.
# b376: a wiped /data forces BMS to extract all preinstall HAPs for user 100
# (~194 bundles / ~2.9 GiB under /system/app in this image).  b375 proved the
# 600 s bound was not the cause of its timeout (the BMS install thread died at
# t~175 s after Installd/el5 failed), but after fixing that the first pass is
# still minutes long.  Give the one-time first boot a 900 s bound; the event
# path (ready/BmsStartEvent/SA401) still ends it immediately.
BMS_READY_TIMEOUT=900
BMS_SETTLE_GRACE=60
BMS_RETRY_WAIT=180
INSTALL_RETRY_BUDGET=300
ACCOUNT_WAIT_TIMEOUT=300
BMS_STATE=unusable
BMS_SA_ID=401
# Same loader search path the later SA 1301 check uses; the keepalive helper
# dlopens libsamgr_proxy.z.so, so this must be exported for --check 401.
SA_LD="/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:/system/lib64/platformsdk:/system/lib:/vendor/lib"

# b374: the desktop path now runs in parallel with account creation.
# account100_ready() is the single predicate used by the early gate writer and
# by bm_install's retry logic.
account100_ready() {
    [ -f /data/service/el1/public/account/100/account_info.json ] || \
    [ -f /data/local/tmp/dsu-account-100-created ]
}

# b374: wait for foundation + appfwk.ready (the bm Binder peer's own process).
# b375: this is no longer treated as "BMS is ready"; the BMS SA/preinstall wait
# is separate (bms_wait_ready) and runs after this.
wait_appfwk_ready() {
    t0=$(uptime_s)
    while :; do
        f=$(foundation_pid)
        ready=$(param_store_get bootevent.appfwk.ready)
        if [ -n "$f" ] && [ "$ready" = true ]; then
            echo "=== b375 boot ready: foundation=${f} appfwk.ready=true after $(( $(uptime_s) - t0 ))s ==="
            return 0
        fi
        now=$(uptime_s)
        if [ "$((now - t0))" -ge 60 ]; then
            echo "=== b375 boot ready deadline: foundation=${f:-none} appfwk.ready=${ready:-unset} after $((now - t0))s; continuing ==="
            return 0
        fi
        sleep 1
    done
}

# b374: one writer for both gate paths.  accountmgr uid 3058 can only see the
# account-directory copy (b360).
# b375: both the early parallel writer and the post-install path may call this.
# The files are the commit point: once either is on disk the gate is released
# and must never be withdrawn (the bootstrap has a 900 s wait and its own
# activation retries).  Re-entry is therefore idempotent and reports the
# existing state instead of pretending a second write happened.
gate_state() {
    g_meta=no; g_acct=no
    [ -f /metadata/gsi/dsu/op13compat/account-activate ] && g_meta=yes
    [ -f /data/service/el1/public/account/.dsu-activate-gate ] && g_acct=yes
    echo "metadata=$g_meta account=$g_acct"
}

gate_both() {
    [ -f /metadata/gsi/dsu/op13compat/account-activate ] && \
    [ -f /data/service/el1/public/account/.dsu-activate-gate ]
}

write_activation_gate() {
    if gate_both; then
        echo "=== account activation gate already present (metadata=yes account=yes, uptime=$(uptime_s)); writer skipped ==="
        return 0
    fi
    mkdir -p /metadata/gsi/dsu/op13compat
    chmod 0755 /metadata/gsi/dsu/op13compat 2>/dev/null || true
    : > /metadata/gsi/dsu/op13compat/account-activate
    chmod 0644 /metadata/gsi/dsu/op13compat/account-activate 2>/dev/null || true
    : > /data/service/el1/public/account/.dsu-activate-gate
    chmod 0644 /data/service/el1/public/account/.dsu-activate-gate 2>/dev/null || true
    chown 3058:3058 /data/service/el1/public/account/.dsu-activate-gate 2>/dev/null || true
    # The gate files are empty markers opened with O_TRUNC.  Verify both names
    # exist after the write: a partially written gate would otherwise be
    # reported as released while the bootstrap (which prefers the account-dir
    # path) still waits.
    if ! gate_both; then
        echo "=== account activation gate write INCOMPLETE: $(gate_state) at uptime=$(uptime_s) ==="
        return 1
    fi
    echo "=== account activation gate written (install user $INSTALL_USER, uptime=$(uptime_s)) ==="
    echo "=== account activation gate paths: metadata=/metadata/gsi/dsu/op13compat/account-activate account=/data/service/el1/public/account/.dsu-activate-gate ==="
    echo "=== account activation gate state: $(gate_state) ==="
    return 0
}

# b374: seed /data/service/el1/public/themes/100/{a,b}/system and the
# SceneBoard sandbox roots before the gate can start SceneBoard.  The uid has
# been 20010012 in every boot recorded by b361..b372; the post-install pass
# repeats this with the uid parsed from bm dump.
preseed_desktop_roots() {
    if /system/bin/kpad_prepare_scene_data.sh 20010012 > /data/local/tmp/preseed-desktop.log 2>&1; then
        echo "=== default theme and desktop data roots pre-seeded for uid 20010012 (b375) ==="
    else
        echo "=== desktop pre-seed failed; the post-install prepare will repeat it with the bm dump uid ==="
    fi
    tail -n 4 /data/local/tmp/preseed-desktop.log 2>/dev/null || true
}

# b374: account activation no longer depends on the install or the SA1301
# wait.  Poll once per second in a child and release the gate the moment
# account 100 exists; the main script continues into BMS/SceneBoard install.
# b375: the child covers the whole retry horizon (900 s, matching the
# bootstrap's activation-gate wait) so a boot where BMS is slow still releases
# the gate when account 100 finally appears, even if the main script has
# already given up on the install for this boot.
release_activation_gate_early() {
    (
        i=0
        while [ "$i" -lt 900 ]; do
            account100_ready && break
            i=$((i+1)); sleep 1
        done
        if account100_ready; then
            echo "=== b375 early gate: account 100 ready after ${i}s at uptime=$(uptime_s) ==="
            write_activation_gate
        else
            echo "=== b375 early gate: account 100 absent after ${i}s at uptime=$(uptime_s) ==="
        fi
    ) &
    echo "=== b375 activation gate writer started in parallel (pid=$!, install user $INSTALL_USER) ==="
}

# Capture the real BMS/install timeline.  The old section grepped only the
# 9568344 capability-error phrases, so a timeout produced an empty block.
bms_interesting() {
    # b382: drop the "ohos.permission.X not in ATM" flood.  That line comes
    # from BundlePermissionMgr::GetRequestPermissionStates for a dump whose
    # token has no permission definitions; b381's tail of 120 interesting
    # lines was 95% this noise and pushed the real install lines out.  Also
    # include the SCB crash-reboot and singleton/user mapping evidence.
    grep -aE 'BMS|BMSInstaller|BundleInstall|BmsStartEvent|ProcessMainBundle|HandlePreInstall|preinstall|InstallBundle|install|Install|SetEl5|SetEncryptionPolicy|GenerateAppKey|GenerateKeyId|el5|El5|BMSInstalld|installd|Installd|8250|ExtractFiles|RenameDir|com\.ohos\.sceneboard|9568|CreateNewUser|user is not existed|invalid userId|NotifyStartProcessFailed|DataExtAbility|StartUser|StartHighestPriority|ImplicitQuery|highest priority|ProcessMgr|AppSpawn|AppMgr|signal: 11|SIGSEGV|KpadCrash|singleton|Singleton|GetConfirmUserId|SetDisposedRule|InitHapToken|CreateBundleDataDir|SceneBoard exits|startup\.device\.ctl|powerctrl|supportSCBCrashReboot' "$1" 2>/dev/null \
        | grep -avE 'not in ATM' | tail -n "$2"
}

# b376: when the 900 s BMS gate expires, the process that died and the SA that
# failed are the whole root cause.  b375 had only the final 120 BMS lines:
#   SetEl5DirPolicy -> SetEncryptionPolicy -> IPCObjectProxy *.Installd
#   DFX_BlockMonitor 16848 ms -> Load system ability 511 failed 29201
#   MUSL-SIGCHAIN signal 11 (foundation's BMS install thread), then silence.
# Copy the faultlogger files and the per-pid installs / el5 streams into one
# durable file (mirrored by paramd) so the next boot can name the crash site.
dump_bms_timeout_diag() {
    out=/data/harmony-logs/bms-timeout-fault.log
    mkdir -p /data/harmony-logs 2>/dev/null
    {
        echo "=== b376 BMS timeout diagnostics uptime=$(uptime_s) ==="
        if [ -n "${BMS_FOUNDATION_PID:-}" ]; then
            if [ -d "/proc/$BMS_FOUNDATION_PID" ]; then
                echo "foundation pid=$BMS_FOUNDATION_PID ALIVE comm=$(cat /proc/$BMS_FOUNDATION_PID/comm 2>/dev/null)"
            else
                echo "foundation pid=$BMS_FOUNDATION_PID GONE (BMS/AMS thread died)"
            fi
        else
            echo "foundation pid unknown"
        fi
        echo "--- SA/process presence ---"
        for p in /proc/[0-9]*; do
            [ -r "$p/comm" ] || continue
            c=$(cat "$p/comm" 2>/dev/null || true)
            case "$c" in
                installs|el5_filekey_manager|el5_filekey_man*|foundation|samgr|accountmgr)
                    echo "$c pid=${p#/proc/} uid=$(grep '^Uid:' "$p/status" 2>/dev/null | cut -f2) start=$(cut -d' ' -f22 "$p/stat" 2>/dev/null)"
                    ;;
            esac
        done
        echo "--- SA 511/8250/401 via keepalive ---"
        for sa in 511 8250 401; do
            rc=0
            timeout 10 env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check "$sa" >/dev/null 2>&1 || rc=$?
            echo "SA $sa check rc=$rc"
        done
        echo "--- faultlogger dir ---"
        ls -lat /data/log/faultlog/faultlogger 2>&1 | head -n 20
        for f in $(ls -t /data/log/faultlog/faultlogger 2>/dev/null | head -n 3); do
            echo "--- faultlog $f ---"
            head -n 160 "/data/log/faultlog/faultlogger/$f" 2>/dev/null
        done
        echo "--- per-pid installs ---"
        tail -n 80 /data/harmony-logs/hilog-installs-all.log 2>/dev/null
        echo "--- per-pid el5_filekey_manager ---"
        tail -n 80 /data/harmony-logs/hilog-el5_filekey_manager-all.log 2>/dev/null
        echo "--- foundation/installs/el5 keyword ring ---"
        timeout 30 /system/bin/hilog -x -v epoch 2>/dev/null \
            | grep -aE 'BMSInstalld|installs|el5_filekey_manager|SetEncryptionPolicy|GenerateAppKey|SetEl5DirPolicy|8250|Load system ability 511|IPCObjectProxy.*Installd|signal: 11|SIGSEGV' \
            | tail -n 200
    } > "$out" 2>&1
    echo "=== b376 BMS timeout diagnostics: $out bytes=$(wc -c < "$out" 2>/dev/null || echo 0) ==="
    head -n 60 "$out" 2>/dev/null
}

capture_boot_hilog() {
    BMS_FOUNDATION_PID=$(foundation_pid)
    BMS_HILOG_PID=""
    if [ -z "$BMS_FOUNDATION_PID" ]; then
        echo "=== bms hilog: foundation process not found ==="
        return 0
    fi
    echo "=== bms hilog: foundation pid=$BMS_FOUNDATION_PID ==="
    timeout 30 /system/bin/hilog -x -P "$BMS_FOUNDATION_PID" > /data/local/tmp/bms-boot-hilog.log 2>&1 || true
    if [ -f /data/local/tmp/bms-boot-hilog.log ]; then
        echo "=== bms boot hilog ring: lines=$(wc -l < /data/local/tmp/bms-boot-hilog.log 2>/dev/null || echo 0) ==="
        bms_interesting /data/local/tmp/bms-boot-hilog.log 40 || true
    fi
}

start_bms_stream() {
    [ -n "${BMS_FOUNDATION_PID:-}" ] || return 0
    /system/bin/hilog -P "$BMS_FOUNDATION_PID" -v epoch > /data/local/tmp/bms-install-hilog.log 2>&1 &
    BMS_HILOG_PID=$!
    trap 'kill "$BMS_HILOG_PID" 2>/dev/null || true' EXIT
    echo "=== bms install hilog stream: pid=$BMS_HILOG_PID -> /data/local/tmp/bms-install-hilog.log ==="
}

stop_bms_stream() {
    [ -n "${BMS_HILOG_PID:-}" ] || return 0
    kill "$BMS_HILOG_PID" 2>/dev/null || true
    sleep 1
    if [ -f /data/local/tmp/bms-install-hilog.log ]; then
        echo "=== bms install hilog: lines=$(wc -l < /data/local/tmp/bms-install-hilog.log 2>/dev/null || echo 0) ==="
        bms_interesting /data/local/tmp/bms-install-hilog.log 120 || true
    fi
}

# ---- b375: wait for BMS with events, not a fixed sleep ---------------------
# Evidence for the regression this replaces: the b374 boot (wiped /data) had
#   === bm dump probe === / error: failed to execute your command.
#   foundation/BMSHelper: Bms not ready
#   bm install timing: ... duration=2s error_lines=1 ... / verdict FAILURE
# The failure is not account-related: account 100 appeared 20 s later and AMS
# logged SwitchToUser 0->100 ("startUser in service:100") while BMS was still
# not ready.  The generic bm message is the client's "failed to get bundle
# manager proxy" path, i.e. SA 401 was not published yet.  Waiting on the
# bootevent/ready log and on a working bm dump keeps the install valid while
# preserving the b374 gate/activation parallelism (the gate is still written
# as soon as account 100 exists, independent of this wait).
bms_sa_present() {
    [ -x /system/bin/kpad_sa_keepalive ] || return 1
    timeout 10 env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check "$BMS_SA_ID" >/dev/null 2>&1
}

# bm's generic client failure for an unpublished BMS SA.  A dump that returns
# data (or at least no "failed to execute your command"/BMS proxy error) is the
# confirmation that the client path works end to end.
bms_client_probe() {
    bp=/data/local/tmp/bm-ready-probe.log
    timeout 15 /system/bin/desktop_client "$LAUNCHER_PID" bm dump -a > "$bp" 2>&1 || return 1
    grep -q 'failed to execute your command' "$bp" 2>/dev/null && return 1
    grep -q 'failed to get bundle manager proxy' "$bp" 2>/dev/null && return 1
    [ -s "$bp" ] || return 1
    return 0
}

# A settled-BMS event is either the explicit bootevent or the BMS boot
# preinstall end marker (the reference start_desktop_boot.sh waits for the
# latter).  Both are covered: a failed preinstall may leave ready=false while
# BmsStartEvent end is still logged, and a first boot may never get the flag.
bms_log_has() {
    for f in /data/local/tmp/bms-install-hilog.log \
             /data/local/tmp/bms-boot-hilog.log \
             /data/local/tmp/act-early-foundation.log; do
        [ -f "$f" ] || continue
        grep -aq "$1" "$f" 2>/dev/null && return 0
    done
    return 1
}

# b375: the boot-time wait.  Returns 0 as soon as BMS is usable and its boot
# preinstall is settled.  The grace fallback only fires when SA 401 answers and
# bm dump -a works but neither ready event ever appears (the historical
# ready-flag-missing case); the install then still uses -w 600 behind any
# remaining BMS queue.  Limit is a safety bound: no fixed sleep on the success
# path.
bms_wait_ready() {
    bwr_limit=${1:-$BMS_READY_TIMEOUT}
    bwr_t0=$(uptime_s)
    bwr_usable=0
    bwr_usable_t=0
    bwr_last=-1
    bwr_dead_logged=0
    # b401: open the SA 1301 (distributeddata / DataShare) gate as soon as BMS
    # is ready.  The keepalive daemon holds SA 1301 until this marker exists
    # (reference boot order: distributeddata is released only after BMS and
    # account 100; b399/b400 started it at t~41 -> DataShare came up with a
    # null BMS proxy, "CalledInfo failed! ret:1050" = E_BMS_NOT_READY, and every
    # helper creation blocked in GetFeatureInterface).
    bms_open_sa1301_gate() {
        mkdir -p /data/service/el1/public/kpad 2>/dev/null || true
        echo 1 > /data/service/el1/public/kpad/sa1301_go 2>/dev/null || true
        echo "=== b401 SA 1301 gate opened (BMS ready): /data/service/el1/public/kpad/sa1301_go uptime=$(uptime_s) ==="
    }
    echo "=== b375 BMS wait: start uptime=$bwr_t0 timeout=${bwr_limit}s (events: bootevent.bms.main.bundles.ready=true, BmsStartEvent end, SA 401 + bm dump -a) ==="
    while :; do
        bwr_now=$(uptime_s)
        bwr_el=$((bwr_now - bwr_t0))
        bwr_ready=$(param_store_get bootevent.bms.main.bundles.ready)
        if [ "$bwr_ready" = true ]; then
            echo "=== b375 BMS ready: bootevent.bms.main.bundles.ready=true after ${bwr_el}s uptime=$bwr_now (usable=${bwr_usable}) ==="
            bms_open_sa1301_gate
            return 0
        fi
        if bms_log_has "BmsStartEvent end"; then
            echo "=== b375 BMS ready: BmsStartEvent end in foundation hilog after ${bwr_el}s uptime=$bwr_now (ready=${bwr_ready:-unset}) ==="
            bms_open_sa1301_gate
            return 0
        fi
        if [ "$bwr_usable" = 0 ]; then
            if bms_sa_present; then
                # The SA exists; verify the client path at most every 5 s and
                # return only when bm itself can execute a dump.  This is the
                # direct replacement for "bm install failed to execute".
                if [ $((bwr_el % 5)) -eq 0 ]; then
                    if bms_client_probe; then
                        bwr_usable=1
                        bwr_usable_t=$bwr_now
                        echo "=== b375 BMS usable: SA 401 present + bm dump -a succeeded after ${bwr_el}s uptime=$bwr_now ==="
                    fi
                fi
            elif [ $((bwr_el % 15)) -eq 0 ] && [ "$bwr_el" -ge 15 ]; then
                # No SA yet; keep a slower client probe as a second source.
                if bms_client_probe; then
                    bwr_usable=1
                    bwr_usable_t=$bwr_now
                    echo "=== b375 BMS usable: bm dump -a succeeded after ${bwr_el}s uptime=$bwr_now (SA 401 check not yet positive) ==="
                fi
            fi
        fi
        if [ "$bwr_usable" = 1 ] && [ $((bwr_now - bwr_usable_t)) -ge "$BMS_SETTLE_GRACE" ]; then
            echo "=== b375 BMS ready: usable for $((bwr_now - bwr_usable_t))s but no ready/BmsStartEvent-end event; proceeding (ready=${bwr_ready:-unset}, bm install uses -w $BM_WAIT) uptime=$bwr_now ==="
            bms_open_sa1301_gate
            return 0
        fi
        if [ "$bwr_el" -ge "$bwr_limit" ]; then
            echo "=== b375 BMS wait TIMEOUT after ${bwr_el}s: ready=${bwr_ready:-unset} usable=$bwr_usable (install deferred to the next boot) ==="
            dump_bms_timeout_diag
            return 1
        fi
        if [ "$bwr_dead_logged" = 0 ] && [ -n "${BMS_FOUNDATION_PID:-}" ] && [ ! -d "/proc/$BMS_FOUNDATION_PID" ]; then
            echo "=== b376 BMS wait: foundation pid=$BMS_FOUNDATION_PID GONE at ${bwr_el}s (the process that publishes SA 401 died) ==="
            bwr_dead_logged=1
        fi
        if [ "$bwr_el" -ne "$bwr_last" ] && [ $((bwr_el % 30)) -eq 0 ] && [ "$bwr_el" -ge 30 ]; then
            bwr_last=$bwr_el
            echo "=== b375 BMS wait: ${bwr_el}s ready=${bwr_ready:-unset} usable=$bwr_usable SA401=$(bms_sa_present && echo yes || echo no) ==="
        fi
        sleep 2
    done
}

# b375: re-wait used after a failed install.  Unlike the boot-time wait this
# ignores the already-seen BmsStartEvent/ready events (a stale event cannot
# prove BMS still answers) and requires SA 401 plus a working bm dump.
bms_wait_usable() {
    bwu_limit=${1:-$BMS_RETRY_WAIT}
    bwu_t0=$(uptime_s)
    echo "=== b375 BMS usable wait: start uptime=$bwu_t0 limit=${bwu_limit}s ==="
    while :; do
        bwu_now=$(uptime_s)
        bwu_el=$((bwu_now - bwu_t0))
        if bms_sa_present; then
            if bms_client_probe; then
                echo "=== b375 BMS usable: SA 401 present + bm dump -a succeeded after ${bwu_el}s uptime=$bwu_now ==="
                return 0
            fi
        elif [ $((bwu_el % 15)) -eq 0 ] && [ "$bwu_el" -ge 15 ]; then
            if bms_client_probe; then
                echo "=== b375 BMS usable: bm dump -a succeeded after ${bwu_el}s uptime=$bwu_now ==="
                return 0
            fi
        fi
        if [ "$bwu_el" -ge "$bwu_limit" ]; then
            echo "=== b375 BMS still not usable after ${bwu_el}s (SA 401 + bm dump -a both fail) ==="
            return 1
        fi
        sleep 2
    done
}

# b375: account 100 is a hard prerequisite for installing user 100.  b374
# submitted the install before account 100 existed and then fell back to user 0
# when BMS refused a user that did not exist yet; the correct order is
# BMS usable -> account 100 -> install user 100.  The gate is written as soon
# as the account appears, so this wait never delays activation.
wait_account100() {
    wa_limit=${1:-$ACCOUNT_WAIT_TIMEOUT}
    wa_t0=$(uptime_s)
    if account100_ready; then
        echo "=== b375 account 100 ready at wait start uptime=$(uptime_s) ==="
        write_activation_gate
        return 0
    fi
    while :; do
        if account100_ready; then
            echo "=== b375 account 100 ready after $(( $(uptime_s) - wa_t0 ))s uptime=$(uptime_s) ==="
            write_activation_gate
            return 0
        fi
        wa_el=$(( $(uptime_s) - wa_t0 ))
        if [ "$wa_el" -ge "$wa_limit" ]; then
            echo "=== b375 account 100 ABSENT after ${wa_el}s; user 100 install skipped (user 0 is NOT installed first) ==="
            return 1
        fi
        sleep 1
    done
}

# Classify a bm install failure for the retry loop.  Only BMS-not-ready and a
# missing account are worth an immediate re-wait; bm's client-side 9568392
# timeout is handled by polling the dump; everything else is retried with
# backoff until the bounded budget runs out.
bm_failure_reason() {
    bfr_log=$1
    if grep -q 'code:9568392' "$bfr_log" 2>/dev/null; then
        echo client-timeout
    elif grep -q 'user not exist' "$bfr_log" 2>/dev/null; then
        echo account-missing
    elif grep -q 'failed to execute your command' "$bfr_log" 2>/dev/null; then
        echo bms-not-ready
    elif grep -q 'failed to get bundle manager proxy' "$bfr_log" 2>/dev/null; then
        echo bms-not-ready
    else
        echo other
    fi
}

# b372: record the same-boot BMS token of the SettingsData DataAbility next to
# SceneBoard's row.  Android Binder carries no OHOS token extension, so the
# token bridge resolves a system HAP's caller identity from this uid->token
# table.  SettingsData serves the settings DataShare that SceneBoard's WMS
# orientation reads; without its real token it would present a synthetic
# non-system identity.  Diagnostic only: the desktop path does not wait on it.
# b372: services may not share the /metadata view of PID 1 (accountmgr saw
# ENOENT there), so keep a world-readable mirror where the token bridge can
# always read it.  /data/local/tmp is visible to the native service UIDs.
mirror_app_token_rows() {
    [ -f /metadata/gsi/dsu/op13compat/app-tokens.tsv ] || return 0
    mkdir -p /data/local/tmp/hmos7-display 2>/dev/null || true
    chmod 0755 /data/local/tmp/hmos7-display 2>/dev/null || true
    cat /metadata/gsi/dsu/op13compat/app-tokens.tsv \
        > /data/local/tmp/hmos7-display/app-tokens.tsv 2>/dev/null || return 0
    chmod 0644 /data/local/tmp/hmos7-display/app-tokens.tsv 2>/dev/null || true
}

record_settingsdata_app_token() {
    sd_user=${1:-100}
    sd_boot=${2:-}
    sd_dump=/data/local/tmp/settingsdata-dump-${sd_user}.json
    sd_err=/data/local/tmp/settingsdata-dump-${sd_user}.err
    [ -n "$sd_boot" ] || sd_boot=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null || true)
    [ -n "$sd_boot" ] || return 0
    sd_rc=0
    timeout 60 /system/bin/desktop_client "$LAUNCHER_PID" \
        bm dump -n com.ohos.settingsdata -u "$sd_user" > "$sd_dump" 2> "$sd_err" || sd_rc=$?
    sd_bytes=$(wc -c < "$sd_dump" 2>/dev/null || echo 0)
    if [ "$sd_bytes" != 0 ] && sd_row=$(/system/bin/kpad_scene_uid "$sd_dump" com.ohos.settingsdata 2>> "$sd_err"); then
        set -- $sd_row
        mkdir -p /metadata/gsi/dsu/op13compat 2>/dev/null || true
        if printf '%s\t%s\t%s\t%s\n' "$sd_boot" "$1" "$2" "com.ohos.settingsdata" \
                >> /metadata/gsi/dsu/op13compat/app-tokens.tsv 2>/dev/null; then
            chmod 0644 /metadata/gsi/dsu/op13compat/app-tokens.tsv 2>/dev/null || true
            mirror_app_token_rows
            echo "=== SettingsData app-token row recorded: uid=$1 token=$2 boot=$sd_boot ==="
        else
            echo "=== SettingsData app-token row write failed: uid=$1 token=$2 boot=$sd_boot ==="
        fi
    else
        echo "=== SettingsData app-token row not recorded: rc=$sd_rc bytes=$sd_bytes ==="
        tail -n 3 "$sd_err" 2>/dev/null || true
    fi
}

# b381: SettingsData is the DataShare provider host for the settings store and
# the reference installs it into user 100 explicitly
# (`install_missing com.ohos.settingsdata 100 ... bm install -u 100 -g -r`).
# Our old probe only ran when SceneBoard was missing, so the BMS boot-preinstalled
# SceneBoard made it skip SettingsData entirely.  It now runs on every boot,
# before SceneBoard's identity/data-root work, retries the install, and only
# trusts a user-100 uid (see bundle_installed above).
#
# b382: it is a singleton, so "user-100 uid" is unreachable by design.  BMS
# BaseBundleInstaller::GetConfirmUserId() returns DEFAULT_USERID whenever
# newInfo.IsSingleton() (donor libbms 0x3c44d0..: isSingleton||u1Enable and
# !otaInstall -> 0), i.e. `bm install -u 100` installs/replaces the user-0
# entry.  b381's attempt 1 proved it: bm printed "install bundle successfully."
# and the next dump was still uid=10021.  The reference never had a user-100
# SettingsData either (preinstall-plan.json: singleton=true, user=0; the live
# provider ran as uid 20027 = user 0) - its user-100 DataShare connect works
# because BMS InnerBundleInfo::GetResponseUserId(100) falls back to the user-0
# entry.  So: check the capability list, do one -u <user> attempt capped at
# 90 s for the evidence, and accept the user-0 entry instead of looping for
# 240 s (which, in b381, ran into the SCB crash-reboot shutdown).
probe_single_hap() {
    probe_user=$1
    probe_hap=/system/app/SettingsData/SettingsData.hap
    probe_log=/data/local/tmp/bm-probe-$probe_user.log
    if [ ! -f "$probe_hap" ]; then
        echo "=== single-package probe skipped: $probe_hap missing ==="
        return 1
    fi
    sa180_rc=0
    timeout 10 env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check 180 >/dev/null 2>&1 || sa180_rc=$?
    echo "=== SA 180 (AMS) before SettingsData probe: rc=$sa180_rc (b382; 0=present) ==="
    if settingsdata_singleton; then
        echo "=== SettingsData capability: singleton=true (b382; BMS GetConfirmUserId maps -u $probe_user to user 0) ==="
        # b397: the identity helper is strict JSON parsing; keep a second,
        # dumb check of the same user-0 dump (b396's live provider was uid
        # 10021).  A transient parse failure must not re-enable the install.
        settingsdata_user0_present=no
        if bundle_installed 0 com.ohos.settingsdata; then
            settingsdata_user0_present=yes
        elif grep -aqE '"uid": *10021([^0-9]|$)' "/data/local/tmp/bm-installed-0-com.ohos.settingsdata.json" 2>/dev/null; then
            settingsdata_user0_present=yes
        fi
        if [ "$settingsdata_user0_present" = yes ]; then
            if [ -s "/data/local/tmp/bm-installed-0-com.ohos.settingsdata.json" ]; then
                echo "=== SettingsData user-0 identity: $(/system/bin/kpad_scene_uid "/data/local/tmp/bm-installed-0-com.ohos.settingsdata.json" com.ohos.settingsdata 0 2>&1) ==="
            fi
            # b397: the b382 probe ran `bm install -r -u 100` on every boot even
            # though SettingsData was already installed.  BMS answered with
            # UpgradeApp -> Kill Reason: UpgradeApp (uid 10021), which made
            # DataShare throw and SceneBoard's ServiceExt hit
            # [JSE849]call js func failed: 10; AMS then killed/restarted
            # SceneBoard in a loop (b393 and b396 both have that storm).
            # SettingsData is a singleton (user 0, uid 10021): if its user-0
            # entry exists, the install adds nothing, so never touch it again.
            # Only a truly missing entry gets the one install attempt below.
            # Observation (identity + app-token row) still runs every boot.
            echo "=== single-package probe skipped (b397): com.ohos.settingsdata already installed for user 0; NO bm install -r on this boot ==="
            echo "=== single-package probe verdict: user=$probe_user installed=yes singleton=yes mapped_user=0 install_skipped=yes (b397: no SettingsData UpgradeApp/SceneBoard JS_ERROR storm) ==="
            mkdir -p /metadata/gsi/dsu/logs 2>/dev/null || true
            cp -f "/data/local/tmp/bm-installed-0-com.ohos.settingsdata.json" \
                /metadata/gsi/dsu/logs/settingsdata-dump-100.json 2>/dev/null || true
            record_settingsdata_app_token "$probe_user"
            return 0
        fi
        echo "=== single-package probe: $probe_hap user=$probe_user singleton=yes waitting-time=$BM_PROBE_WAIT (entry absent: one install, b397) ==="
        p0=$(uptime_s)
        probe_attempt=1
        echo "=== single-package probe attempt: user=$probe_user attempt=$probe_attempt singleton=yes ==="
        if timeout 90 /system/bin/desktop_client "$LAUNCHER_PID" bm install -p "$probe_hap" -u "$probe_user" -g -r -w "$BM_PROBE_WAIT" >"$probe_log" 2>&1; then probe_rc=0; else probe_rc=$?; fi
        cat "$probe_log"
        echo "=== BMS lines during SettingsData probe attempt ==="
        bms_interesting /data/local/tmp/bms-install-hilog.log 60 || true
        probe_bad=$(grep -c -E 'error:|code:[0-9]+' "$probe_log" || true)
        p1=$(uptime_s)
        if bundle_installed "$probe_user" com.ohos.settingsdata; then
            echo "=== single-package probe verdict: user=$probe_user rc=$probe_rc error_lines=$probe_bad duration=$((p1-p0))s installed=yes attempts=$probe_attempt singleton=yes ==="
            echo "=== SettingsData per-user identity: $(/system/bin/kpad_scene_uid "/data/local/tmp/bm-installed-$probe_user-com.ohos.settingsdata.json" com.ohos.settingsdata "$probe_user" 2>&1) ==="
            mkdir -p /metadata/gsi/dsu/logs 2>/dev/null || true
            cp -f "/data/local/tmp/bm-installed-$probe_user-com.ohos.settingsdata.json" \
                /metadata/gsi/dsu/logs/settingsdata-dump-100.json 2>/dev/null || true
            record_settingsdata_app_token "$probe_user"
            return 0
        fi
        if bundle_installed 0 com.ohos.settingsdata; then
            echo "=== SettingsData user-0 identity: $(/system/bin/kpad_scene_uid "/data/local/tmp/bm-installed-0-com.ohos.settingsdata.json" com.ohos.settingsdata 0 2>&1) ==="
            echo "=== SettingsData singleton verdict (b382): bm install -u $probe_user landed on the user-0 entry; no user-$probe_user entry is possible for a singleton.  user-$probe_user DataShare uses the BMS GetResponseUserId fallback (OnePlus 13 reference: provider uid 20027 = user 0, ConnectDataShareExtAbility ret=0). ==="
            echo "=== single-package probe verdict: user=$probe_user rc=$probe_rc error_lines=$probe_bad duration=$((p1-p0))s installed=no attempts=$probe_attempt singleton=yes mapped_user=0 ==="
            record_settingsdata_app_token "$probe_user"
            return 0
        fi
        echo "=== single-package probe verdict: user=$probe_user rc=$probe_rc error_lines=$probe_bad duration=$((p1-p0))s installed=no attempts=$probe_attempt singleton=yes mapped_user=none ==="
        return 1
    fi
    if bundle_installed "$probe_user" com.ohos.settingsdata; then
        echo "=== single-package probe skipped: com.ohos.settingsdata already installed for user $probe_user (b381 per-user uid) ==="
        return 0
    fi
    echo "=== single-package probe: $probe_hap user=$probe_user waitting-time=$BM_PROBE_WAIT ==="
    p0=$(uptime_s)
    probe_rc=0
    probe_attempt=0
    probe_now=no
    while :; do
        probe_attempt=$((probe_attempt + 1))
        echo "=== single-package probe attempt: user=$probe_user attempt=$probe_attempt ==="
        if timeout 240 /system/bin/desktop_client "$LAUNCHER_PID" bm install -p "$probe_hap" -u "$probe_user" -g -r -w "$BM_PROBE_WAIT" >"$probe_log" 2>&1; then probe_rc=0; else probe_rc=$?; fi
        cat "$probe_log"
        echo "=== BMS lines during SettingsData probe attempt ==="
        bms_interesting /data/local/tmp/bms-install-hilog.log 60 || true
        probe_bad=$(grep -c -E 'error:|code:[0-9]+' "$probe_log" || true)
        if bundle_installed "$probe_user" com.ohos.settingsdata; then
            probe_now=yes
            p1=$(uptime_s)
            echo "=== single-package probe verdict: user=$probe_user rc=$probe_rc error_lines=$probe_bad duration=$((p1-p0))s installed=yes attempts=$probe_attempt ==="
            echo "=== SettingsData per-user identity: $(/system/bin/kpad_scene_uid "/data/local/tmp/bm-installed-$probe_user-com.ohos.settingsdata.json" com.ohos.settingsdata "$probe_user" 2>&1) ==="
            mkdir -p /metadata/gsi/dsu/logs 2>/dev/null || true
            cp -f "/data/local/tmp/bm-installed-$probe_user-com.ohos.settingsdata.json" \
                /metadata/gsi/dsu/logs/settingsdata-dump-100.json 2>/dev/null || true
            record_settingsdata_app_token "$probe_user"
            return 0
        fi
        p1=$(uptime_s)
        if [ "$((p1 - p0))" -ge 240 ]; then
            echo "=== single-package probe verdict: user=$probe_user rc=$probe_rc error_lines=$probe_bad duration=$((p1-p0))s installed=no attempts=$probe_attempt ==="
            return 1
        fi
        echo "=== single-package probe: SettingsData still missing for user $probe_user (rc=$probe_rc); retrying in 10s ==="
        sleep 10
    done
}

# bm exits 0 even when it prints "error: failed to install bundle." /
# "code:9568xxx", so the output and the post-install dump decide together.
# This donor's bm has no standalone "install bundle successfully." string
# (only "uninstall bundle successfully."), so a success line is NOT required:
# rc=0 + no error:/code: line + bm dump showing applicationInfo is the verdict.
bm_install() {
    bm_user=$1
    bm_log=/data/local/tmp/bm-install-$bm_user.log
    bm_t0=$(uptime_s)
    if install_sceneboard "$bm_user" >"$bm_log" 2>&1; then
        bm_rc=0
    else
        bm_rc=$?
    fi
    bm_t1=$(uptime_s)
    cat "$bm_log"
    bm_bad=$(grep -c -E 'error:|code:[0-9]+' "$bm_log" || true)
    if grep -q 'install bundle successfully' "$bm_log"; then bm_ok=yes; else bm_ok=no; fi
    if sceneboard_installed "$bm_user"; then bm_now=yes; else bm_now=no; fi
    echo "=== bm install timing: user=$bm_user waitting-time=$BM_WAIT rc=$bm_rc duration=$((bm_t1-bm_t0))s error_lines=$bm_bad success_line=$bm_ok dump_installed=$bm_now ==="
    if [ "$bm_rc" = 0 ] && [ "$bm_bad" = 0 ] && [ "$bm_now" = yes ]; then
        echo "=== bm install verdict: SUCCESS user=$bm_user (no error:/code:, bm dump lists the bundle) ==="
        return 0
    fi
    # b375: bm returning rc=0 with no error:/code: line is the concrete
    # install signal; a 120 s bm dump can still time out while BMS is busy.
    # The post-install block re-verifies with that longer dump.  Do not throw
    # away a completed install just because the dump was transiently
    # unavailable (the old b374 path also used this to start before account
    # 100; b375 does not install before the account exists).
    if [ "$bm_rc" = 0 ] && [ "$bm_bad" = 0 ]; then
        echo "=== bm install verdict: SUCCESS-EARLY user=$bm_user (rc=0, no error/code; bm dump deferred to the post-install 120 s check) ==="
        return 0
    fi
    echo "=== bm install verdict: FAILURE user=$bm_user rc=$bm_rc error_lines=$bm_bad success_line=$bm_ok dump_installed=$bm_now ==="
    return 1
}
# The reference waits for account-created before installing.  b375 keeps the
# b374 parallelism where it matters (the activation gate is released the
# moment account 100 exists, independent of the install) but restores the
# correct install order: BMS usable -> account 100 -> bm install user 100.
# It never installs user 0 first; if either prerequisite times out, the
# install is left for the next boot with the state printed below.
echo "=== account preflight: dir=$(ls -ld /data/service/el1/public/account 2>&1) marker0=$( [ -f /data/local/tmp/dsu-account-0-created ] && echo yes || echo no ) marker100=$( [ -f /data/local/tmp/dsu-account-100-created ] && echo yes || echo no ) gate=$( [ -f /metadata/gsi/dsu/op13compat/account-activate ] && echo yes || echo no ) procs=$(account_procs) ==="
echo "=== kpad_install_desktop.sh b375 starting uptime=$(uptime_s) install_user=$INSTALL_USER ==="
preseed_desktop_roots &
release_activation_gate_early
app_config_evidence
echo "=== boot markers: $(boot_markers) ==="
# b361: AppSpawn records spawn rejections in HiLog, never in the wrapper's
# stdout.  Dump its retained boot-time lines from hilogd's text logs before
# the install starts, and also keep the foundation ring for the BMS state.
ASP_BOOT=$(appspawn_pid)
FOUND_BOOT=$(foundation_pid)
echo "=== boot hilog probe: appspawn_pid=$ASP_BOOT foundation_pid=$FOUND_BOOT ==="
HILOG_FILES=""
for hd in /data/log/hilog /metadata/gsi/dsu/hilog; do
    if [ -d "$hd" ]; then
        echo "=== hilog dir $hd ==="
        ls -l "$hd" 2>&1 | head -12
        HILOG_FILES="$HILOG_FILES $hd/*"
    fi
done
if [ -n "$HILOG_FILES" ]; then
    if [ "$ASP_BOOT" != 0 ]; then
        echo "=== appspawn hilog lines (pid=$ASP_BOOT, boot to install) ==="
        grep -a " $ASP_BOOT " $HILOG_FILES 2>/dev/null | tail -n 120 || true
    else
        echo "=== appspawn pid not found ==="
    fi
    echo "=== spawn/AMS/BMS hilog lines (boot to install) ==="
    grep -aE "CheckAppSpawnMsg|No must tlv|Invalid uid|Invalid bundle name|Invalid property|AppSpawnProcessMsg|ProcessSpawnReqMsg|NotifyStartProcessFailed|DataExtAbility|CreateNewUser|user is not existed|ProcessMainBundle|BmsStartEvent|GetTokenTypeFlag|set access token|token type|Execute hook|NotifyResToParent|SpawnFailedHook|invalid ref" \
        $HILOG_FILES 2>/dev/null | tail -n 160 || true
else
    echo "=== no hilog directory found ==="
fi
for f in /data/service/el1/public/account/account-bootstrap.log /data/local/tmp/account-bootstrap.log; do
    if [ -f "$f" ]; then
        echo "=== account bootstrap log $f ==="
        tail -n 12 "$f" 2>/dev/null || true
    fi
done
if account100_ready; then acct100=yes; else acct100=no; fi
echo "=== account state at install start: account100=$acct100 uptime=$(uptime_s) (b374: install runs in parallel) ==="
echo "=== account postflight: dir=$(ls -ld /data/service/el1/public/account 2>&1) marker0=$( [ -f /data/local/tmp/dsu-account-0-created ] && echo yes || echo no ) marker100=$( [ -f /data/local/tmp/dsu-account-100-created ] && echo yes || echo no ) procs=$(account_procs) ==="
echo "=== boot markers: $(boot_markers) ==="
for f in /data/service/el1/public/account/account-bootstrap.log /data/local/tmp/account-bootstrap.log; do
    if [ -f "$f" ]; then
        echo "=== account bootstrap log at install start $f ==="
        tail -n 12 "$f" 2>/dev/null || true
    fi
done
wait_appfwk_ready
# b374: the gate was released before the install, so the normal activation
# streams (started after the install) can miss AMS StartUser.  Capture
# foundation's hilog from here; the post-install section prints this file too.
EARLY_FOUND_PID=$(foundation_pid)
if [ -n "$EARLY_FOUND_PID" ]; then
    /system/bin/hilog -P "$EARLY_FOUND_PID" -v epoch > /data/local/tmp/act-early-foundation.log 2>&1 &
    echo "=== b375 early activation hilog stream: foundation pid=$EARLY_FOUND_PID collector=$! ==="
fi
capture_boot_hilog
# b375: the stream is started before the wait so BmsStartEvent end and the
# ready transition are observable as events; it also keeps the install-window
# evidence.  b374 started it only after the (deleted) wait.
start_bms_stream
if bms_wait_ready "$BMS_READY_TIMEOUT"; then
    BMS_STATE=ready
else
    BMS_STATE=unusable
fi
if [ "$BMS_STATE" = ready ]; then
    echo "=== bm dump probe (b375: only after BMS is usable) ==="
    /system/bin/desktop_client "$LAUNCHER_PID" bm dump -a 2>&1 | head -20 || true
else
    echo "=== b375: BMS not usable after ${BMS_READY_TIMEOUT}s; no bm call will be issued this boot ==="
fi

install_sceneboard() {
    install_user=$1
    # timeout is a safety net only: bm itself returns 9568392 after BM_WAIT.
    timeout 660 /system/bin/desktop_client "$LAUNCHER_PID" bm install -p \
    /system/app/SceneBoard/SceneBoard.hap \
    /system/app/SceneBoard/basecommon.hsp \
    /system/app/SceneBoard/launchercommon.hsp \
    /system/app/SceneBoard/launcherbasic.hsp \
    /system/app/SceneBoard/frameworkcommon.hsp \
    /system/app/SceneBoard/windowext.hsp \
    /system/app/SceneBoard/windowscene.hsp \
    /system/app/SceneBoard/multiwindow_ext.hsp \
    /system/app/SceneBoard/multiwindowdynamic.hsp \
    /system/app/SceneBoard/multiwindowlinkage.hsp \
    /system/app/SceneBoard/multiwindowmidscene.hsp \
    /system/app/SceneBoard/SceneBoard_MultiWindowManager.hap \
    /system/app/SceneBoard/SceneBoard_EngineService.hap \
    /system/app/SceneBoard/SceneBoard_ThemeComponent.hap \
    /system/app/SceneBoard/SceneBoard_ThemeServiceCore.hap \
    /system/app/SceneBoard/SceneBoard_CoverThemeComponent.hap \
    /system/app/SceneBoard/SceneBoard_NotificationManagement.hap \
    /system/app/SceneBoard/SceneBoard_onekeylock.hap \
    /system/app/SceneBoard/SceneBoard_MetaBallsTurbo.hap \
    /system/app/SceneBoard/SceneBoard_Intelligent.hsp \
    /system/app/SceneBoard/SceneBoard_app-colorstyle-default-signed.hsp \
    /system/app/SceneBoard/aodcommon.hsp \
    /system/app/SceneBoard/componentanimator.hsp \
    /system/app/SceneBoard/componentdrag.hsp \
    /system/app/SceneBoard/componenthelper.hsp \
    /system/app/SceneBoard/controlcentercommon.hsp \
    /system/app/SceneBoard/drawermode.hsp \
    /system/app/SceneBoard/extendedtoggles.hsp \
    /system/app/SceneBoard/formparticle.hsp \
    /system/app/SceneBoard/formzoom.hsp \
    /system/app/SceneBoard/intelligentscenentf.hsp \
    /system/app/SceneBoard/launcherscenario.hsp \
    /system/app/SceneBoard/layoutswitch.hsp \
    /system/app/SceneBoard/liveform.hsp \
    /system/app/SceneBoard/liveviewext.hsp \
    /system/app/SceneBoard/luoshu.hsp \
    /system/app/SceneBoard/mediacollector.hsp \
    /system/app/SceneBoard/mediacontrolcomponent.hsp \
    /system/app/SceneBoard/momentx.hsp \
    /system/app/SceneBoard/notificationcomponentext.hsp \
    /system/app/SceneBoard/pcmode.hsp \
    /system/app/SceneBoard/screenlockcommon.hsp \
    /system/app/SceneBoard/screenrecordercomponent.hsp \
    /system/app/SceneBoard/spatialclock.hsp \
    /system/app/SceneBoard/systemdialog.hsp \
    /system/app/SceneBoard/systemuibasic.hsp \
    /system/app/SceneBoard/systemuicommon.hsp \
    /system/app/SceneBoard/volumepanelcomponent.hsp \
    /system/app/SceneBoard/aidesktop.hsp \
    /system/app/SceneBoard/airingsmartdock.hsp \
    /system/app/SceneBoard/appfloatingwindow.hsp \
    /system/app/SceneBoard/educomponent.hsp \
    /system/app/SceneBoard/pcresourcesoverlay.hsp \
        -u "$install_user" -g -r -w "$BM_WAIT"
}

INSTALL_USER=100
if account100_ready; then acct100=yes; else acct100=no; fi
echo "=== bm install (account100_record=$acct100, user=$INSTALL_USER, b375 after BMS ready + account 100) ==="
echo "=== b375 timeline: bm install decision uptime=$(uptime_s) bms=$BMS_STATE ==="
RC=0
if [ "$BMS_STATE" != ready ]; then
    RC=1
    echo "=== b375: bm install skipped: BMS was not usable within ${BMS_READY_TIMEOUT}s; leaving the install for the next boot ==="
elif ! wait_account100 "$ACCOUNT_WAIT_TIMEOUT"; then
    RC=1
    echo "=== b375: bm install skipped: account 100 did not appear within ${ACCOUNT_WAIT_TIMEOUT}s; user 0 is NOT installed in its place ==="
else
    # b381: probe SettingsData even when SceneBoard is already preinstalled.
    # b382: SettingsData is a singleton, so the probe verifies the user-0
    # entry and accepts the BMS GetResponseUserId fallback for user 100; the
    # only thing b381's user-100 demand could do was loop into the SCB
    # crash-reboot shutdown (see probe_single_hap).
    probe_single_hap "$INSTALL_USER" || true
    if sceneboard_installed "$INSTALL_USER"; then
        echo "=== com.ohos.sceneboard already installed for user $INSTALL_USER (BMS boot preinstall); manual install skipped ==="
        RC=0
    else
    RC=1
    inst_t0=$(uptime_s)
    inst_deadline=$((inst_t0 + INSTALL_RETRY_BUDGET))
    inst_attempt=0
    inst_backoff=5
    while :; do
        inst_attempt=$((inst_attempt+1))
        if bm_install "$INSTALL_USER"; then
            RC=0
            break
        fi
        inst_log=/data/local/tmp/bm-install-$INSTALL_USER.log
        inst_reason=$(bm_failure_reason "$inst_log")
        inst_now=$(uptime_s)
        echo "=== b375 bm install attempt=$inst_attempt failed: reason=$inst_reason uptime=$inst_now ==="
        if [ "$inst_reason" = bms-not-ready ]; then
            echo "=== b375: BMS is not usable at install time; waiting for SA 401/bm dump again (max ${BMS_RETRY_WAIT}s) ==="
            if ! bms_wait_usable "$BMS_RETRY_WAIT"; then
                echo "=== b375: BMS still not usable; leaving the remaining install for the next boot ==="
                break
            fi
        fi
        if [ "$inst_reason" = account-missing ]; then
            if ! wait_account100 "$ACCOUNT_WAIT_TIMEOUT"; then
                break
            fi
        fi
        if [ "$inst_reason" = client-timeout ] && [ "$inst_attempt" -le 1 ]; then
            echo "=== b375: bm gave up waiting (9568392): the request is still in BMS; poll bm dump for up to 240s ==="
            ct0=$(uptime_s)
            while :; do
                if sceneboard_installed "$INSTALL_USER"; then
                    cnow=$(uptime_s)
                    echo "=== com.ohos.sceneboard installed for user $INSTALL_USER $((cnow - ct0))s after bm's client timeout (BMS finished on its own) ==="
                    RC=0
                    break
                fi
                cnow=$(uptime_s)
                if [ "$((cnow - ct0))" -ge 240 ]; then
                    echo "=== b375: com.ohos.sceneboard still not installed $((cnow - ct0))s after bm's client timeout ==="
                    break
                fi
                sleep 10
            done
            [ "$RC" = 0 ] && break
        fi
        if [ "$inst_now" -ge "$inst_deadline" ]; then
            echo "=== b375: bm install retry budget exhausted after $((inst_now - inst_t0))s attempts=$inst_attempt; leaving the install for the next boot ==="
            break
        fi
        echo "=== b375: retrying bm install user $INSTALL_USER in ${inst_backoff}s (attempt=$inst_attempt, uptime=$inst_now) ==="
        sleep "$inst_backoff"
        inst_backoff=$((inst_backoff * 2))
        if [ "$inst_backoff" -gt 60 ]; then inst_backoff=60; fi
    done
    fi
fi
stop_bms_stream
u100=unknown; u0=unknown
if [ "$BMS_STATE" = ready ]; then
    if sceneboard_installed 100; then u100=yes; else u100=no; fi
    if sceneboard_installed 0; then u0=yes; else u0=no; fi
fi
echo "=== final bm state: install_user=$INSTALL_USER rc=$RC sceneboard_user100=$u100 sceneboard_user0=$u0 ==="
echo "=== b375 final: bms=$BMS_STATE account100=$(account100_ready && echo yes || echo no) gate=$(gate_state) activation_marker=$( [ -f /data/local/tmp/dsu-account-activated ] && echo yes || echo no ) sceneboard_user100=$u100 sceneboard_user0=$u0 ==="
# b382: the b381 boot's bm-install hang and ConnectSA failure both line up with
# the SceneBoard crash-reboot escalation: "SceneBoard exits Ntimes in 240000ms"
# -> ohos.startup.powerctrl=reboot,panic -> init.ohos writes
# startup.device.ctl=stop, after which SA 180 (AMS) cannot be (re)loaded and
# bm install blocks.  ams_service_config.json now has supportSCBCrashReboot=false.
echo "=== SCB crash-reboot / shutdown evidence (b382) ==="
echo "supportSCBCrashReboot=$(grep -a 'supportSCBCrashReboot' /system/etc/ams_service_config.json 2>/dev/null | head -n 1)"
echo "ohos.startup.powerctrl=$(param_store_get ohos.startup.powerctrl)"
echo "startup.device.ctl=$(param_store_get startup.device.ctl)"
scb_panic=$(grep -ac 'SceneBoard exits .*times in' /data/local/tmp/bms-install-hilog.log 2>/dev/null || true)
case "$scb_panic" in ''|*[!0-9]*) scb_panic=0 ;; esac
echo "scb_panic_lines=$scb_panic"
grep -a 'SceneBoard exits .*times in\|powerctrl=reboot\|startup.device.ctl=stop' /data/local/tmp/bms-install-hilog.log 2>/dev/null | tail -n 5 || true
if [ "$RC" = 0 ]; then
    echo "=== bm install succeeded for user $INSTALL_USER (rc=0; see durations above) ==="
    # b375: the install now waits for account 100, but keep this defensive
    # wait: the identity dump and app-token rows still need user 100 in BMS.
    if ! account100_ready; then
        echo "=== b375 post-install: waiting for account 100 before identity dump ==="
        i=0
        while [ "$i" -lt 300 ]; do
            account100_ready && break
            i=$((i+1)); sleep 1
        done
        if account100_ready; then acct100=yes; else acct100=no; fi
        echo "=== b375 post-install: account 100 ready=$acct100 after ${i}s ==="
    fi
    # SceneBoard sandbox roots and its identity map.  AppSpawn bind-mounts
    # /data/app/el{1..5}/100/<category>/com.ohos.sceneboard with
    # check-action-status; bm only records the bundle database entries.
    if sceneboard_installed 100; then
        scene_dump=/data/local/tmp/sceneboard-dump-100.json
        scene_err=/data/local/tmp/sceneboard-dump-100.err
        scene_ident=/data/local/tmp/sceneboard-dump-100.uid
        scene_ident_ok=no
        scene_attempt=0
        scene_row=""
        BM_DUMP_TIMEOUT=120
        # b361: the 53-module SceneBoard dump behind a busy BMS exceeded the
        # old 20 s bm timeout, and every kpad_scene_uid error was hidden by
        # 2>/dev/null.  Retry with a 120 s window and record bytes, stderr and
        # the JSON head so the format can be identified if it still fails.
        while [ "$scene_attempt" -lt 3 ]; do
            scene_attempt=$((scene_attempt+1))
            # b362: keep bm's stderr (the old bm_dump wrapper discarded it and
            # `tr` never existed, so both the error text and the 66-byte dump
            # body were invisible).  Plain head/tail only.
            timeout "$BM_DUMP_TIMEOUT" /system/bin/desktop_client "$LAUNCHER_PID" \
                bm dump -n com.ohos.sceneboard -u 100 > "$scene_dump" 2>"$scene_err" || true
            scene_bytes=$(wc -c < "$scene_dump" 2>/dev/null || echo 0)
            if [ "$scene_bytes" = 0 ]; then
                echo "=== SceneBoard identity dump attempt=$scene_attempt bytes=0 ==="
                echo "--- bm stderr ---"
                tail -n 4 "$scene_err" 2>/dev/null || true
                sleep 5
                continue
            fi
            if scene_row=$(/system/bin/kpad_scene_uid "$scene_dump" 2>"$scene_ident"); then
                scene_ident_ok=yes
                break
            fi
            echo "=== SceneBoard identity dump attempt=$scene_attempt bytes=$scene_bytes ==="
            echo "--- kpad_scene_uid stderr ---"
            tail -n 4 "$scene_ident" 2>/dev/null || true
            echo "--- bm stderr ---"
            tail -n 4 "$scene_err" 2>/dev/null || true
            echo "=== SceneBoard identity dump head ==="
            head -c 800 "$scene_dump" 2>/dev/null || true
            echo
            sleep 5
        done
        BM_DUMP_TIMEOUT=20
        echo "=== SceneBoard identity probe: attempts=$scene_attempt ok=$scene_ident_ok bytes=$(wc -c < "$scene_dump" 2>/dev/null || echo 0) dump=$scene_dump ==="
        set -- $scene_row
        scene_uid=${1:-}
        scene_token=${2:-}
        scene_token_key=${3:-}
        if [ "$scene_ident_ok" = yes ] && [ -n "$scene_uid" ] && [ -n "$scene_token" ]; then
            echo "=== SceneBoard identity: uid=$scene_uid token=$scene_token source=$scene_token_key ==="
            echo "=== SceneBoard accessToken fields (bm dump) ==="
            grep -aE '"accessTokenId"|"accessTokenIdEx"' "$scene_dump" 2>/dev/null | head -n 4 || true
            if /system/bin/kpad_prepare_scene_data.sh "$scene_uid"; then
                echo "=== SceneBoard data roots prepared for uid=$scene_uid ==="
            else
                echo "=== SceneBoard data roots FAILED uid=$scene_uid ==="
            fi
            mkdir -p /metadata/gsi/dsu/op13compat
            boot=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null || true)
            if [ -n "$boot" ]; then
                printf '%s\t%s\t%s\tcom.ohos.sceneboard\n' "$boot" "$scene_uid" "$scene_token" \
                    > /metadata/gsi/dsu/op13compat/app-tokens.tsv
                chmod 0644 /metadata/gsi/dsu/op13compat/app-tokens.tsv
                mirror_app_token_rows
                echo "=== SceneBoard app-token row recorded for boot $boot ==="
                record_settingsdata_app_token 100 "$boot"
            fi
        else
            echo "=== SceneBoard identity: bm dump did not yield uid/token (dump=$scene_dump) ==="
            echo "=== SceneBoard identity dump tail ==="
            tail -c 600 "$scene_dump" 2>/dev/null || true
            echo
            echo "--- bm stderr ---"
            tail -n 4 "$scene_err" 2>/dev/null || true
            echo "--- kpad_scene_uid stderr ---"
            tail -n 4 "$scene_ident" 2>/dev/null || true
            # b362: the uid is still needed to create the sandbox roots even
            # when BMS's dump lacks a usable token (token 0 from the
            # atokenhook InitHapToken stub before this build).  The appspawn
            # zero-token fallback in libop13compat supplies the runtime token.
            scene_uid_guess=$(scene_uid_from_bms_log || true)
            if [ -n "$scene_uid_guess" ]; then
                echo "=== SceneBoard uid $scene_uid_guess recovered from BMS PACKAGE_CHANGED log ==="
                if /system/bin/kpad_prepare_scene_data.sh "$scene_uid_guess"; then
                    echo "=== SceneBoard data roots prepared for uid=$scene_uid_guess (log-derived) ==="
                else
                    echo "=== SceneBoard data roots FAILED uid=$scene_uid_guess (log-derived) ==="
                fi
            else
                echo "=== SceneBoard uid could not be recovered from BMS install log ==="
            fi
        fi
    fi
    # b361: capture the activation window and arm the detached fallback before
    # releasing the gate.  The collected b360 log ended at the activation
    # lines; everything after (60 s wait, aa fallback, AppSpawn record) was
    # missing, so those steps must run even if this script is cut short.
    rm -f /data/local/tmp/desktop_fallback_started /data/local/tmp/desktop_post_activation_done
    : > /data/local/tmp/act-foundation.log
    : > /data/local/tmp/act-appspawn.log
    : > /data/local/tmp/act-scb.log
    : > /data/local/tmp/act-atm.log
    : > /data/local/tmp/act-theme.log
    : > /data/local/tmp/act-wms.log
    : > /data/local/tmp/act-appdfr.log
    : > /data/local/tmp/act-appms.log
    : > /data/local/tmp/act-samgr.log
    : > /data/local/tmp/act-hdi.log
    : > /data/local/tmp/act-alloc.log
    : > /data/local/tmp/act-data.log
    rm -f /data/local/tmp/scb-*.log /data/local/tmp/guide-*.log
    ACT_FOUND_PID=""
    ACT_AS_PID=""
    ACT_SCB_PID=""
    ACT_ATM_PID=""
    ACT_THEME_PID=""
    ACT_WMS_PID=""
    ACT_APPDFR_PID=""
    ACT_APPMS_PID=""
    ACT_SAMGR_PID=""
    ACT_HDI_PID=""
    ACT_ALLOC_PID=""
    ACT_DATA_PID=""
    ACT_DATA_TAG_PID=""
    ACT_KVMETA_PID=""
    ACT_CRYPTO_PID=""
    ACT_SCB_CHILD_PID=""
    start_pid_watcher
    ACT_FOUND_PID_F=$(foundation_pid)
    ACT_AS_PID_F=$(appspawn_pid)
    if [ -n "$ACT_FOUND_PID_F" ] && [ "$ACT_FOUND_PID_F" != 0 ]; then
        /system/bin/hilog -P "$ACT_FOUND_PID_F" -v epoch > /data/local/tmp/act-foundation.log 2>&1 &
        ACT_FOUND_PID=$!
        echo "=== activation hilog stream: foundation pid=$ACT_FOUND_PID_F collector=$ACT_FOUND_PID ==="
    fi
    if [ "$ACT_AS_PID_F" != 0 ]; then
        # b362: filter by TAG, not pid.  b361's -P 513 stream could never show
        # the child's own lines (the AppSpawn child has its own pid); those
        # lines carry the real SetAppAccessToken / sandbox failure cause.
        /system/bin/hilog -T APPSPAWN -v epoch > /data/local/tmp/act-appspawn.log 2>&1 &
        ACT_AS_PID=$!
        echo "=== activation hilog stream: appspawn pid=$ACT_AS_PID_F tag=APPSPAWN collector=$ACT_AS_PID ==="
    fi
    # b367: keep SceneBoard's SCB tag and the access-token/service logs from the
    # release of the gate onward.  The global hilog ring only holds ~4 s on this
    # image, so a ring dump taken at the end can never show the startup path.
    /system/bin/hilog -T SCB -v epoch > /data/local/tmp/act-scb.log 2>&1 &
    ACT_SCB_PID=$!
    /system/bin/hilog -T ATM -v epoch > /data/local/tmp/act-atm.log 2>&1 &
    ACT_ATM_PID=$!
    /system/bin/hilog -T WMS -v epoch > /data/local/tmp/act-wms.log 2>&1 &
    ACT_WMS_PID=$!
    # b368: why SceneBoard is SIGKILLed after ~30 s.  The freeze/kill decision
    # lives in foundation/AppDfr (faultType, NotifyAppFault, processExit).
    # b367's collection never captured it, so the boot looked like an
    # unexplained signal:9.  SAMGR shows whether SA 5100 (hdf_device_manager)
    # is still inserted; the HDI allocator errors show the main-thread retry.
    /system/bin/hilog -T AppDfr -v epoch > /data/local/tmp/act-appdfr.log 2>&1 &
    ACT_APPDFR_PID=$!
    # b369: AppMS carries the faultType/forceExit line and the final
    # "faultData: ... will exit because ..." for both the main process and the
    # EngineServiceAbility extension; the b368 slices lost the main one.
    /system/bin/hilog -T AppMS -v epoch > /data/local/tmp/act-appms.log 2>&1 &
    ACT_APPMS_PID=$!
    /system/bin/hilog -T SAMGR -v epoch > /data/local/tmp/act-samgr.log 2>&1 &
    ACT_SAMGR_PID=$!
    /system/bin/hilog -T hdi_servmgr_client -v epoch > /data/local/tmp/act-hdi.log 2>&1 &
    ACT_HDI_PID=$!
    /system/bin/hilog -T allocator_proxy -v epoch > /data/local/tmp/act-alloc.log 2>&1 &
    ACT_ALLOC_PID=$!
    echo "=== activation hilog stream: tag=SCB collector=$ACT_SCB_PID tag=ATM collector=$ACT_ATM_PID tag=WMS collector=$ACT_WMS_PID tag=AppDfr collector=$ACT_APPDFR_PID tag=AppMS collector=$ACT_APPMS_PID tag=SAMGR collector=$ACT_SAMGR_PID hdi=$ACT_HDI_PID allocator=$ACT_ALLOC_PID ==="
    for p in /proc/[0-9]*; do
        n=$(cat "$p/comm" 2>/dev/null || true)
        case "$n" in
            theme_manager_service|theme_manager_s*)
                /system/bin/hilog -P "${p#/proc/}" -v epoch > /data/local/tmp/act-theme.log 2>&1 &
                ACT_THEME_PID=$!
                echo "=== activation hilog stream: theme_manager_service pid=${p#/proc/} collector=$ACT_THEME_PID ==="
                break
                ;;
        esac
    done
    # b371: start DataShare's hilog tags *before* the SA wait so the 132 s
    # OnStart and the process exit are recorded even if the main script is cut
    # off before its final diagnostics.  b370's act-data.log was started only
    # after the wait and was never printed by the main script; the per-pid
    # stream below remains, the tag streams are the always-reached copy.
    /system/bin/hilog -T KvStoreDataService -v epoch > /data/local/tmp/act-data-tag.log 2>&1 &
    ACT_DATA_TAG_PID=$!
    /system/bin/hilog -T KvStoreMetaManager -v epoch > /data/local/tmp/act-kvmeta.log 2>&1 &
    ACT_KVMETA_PID=$!
    /system/bin/hilog -T CryptoManager -v epoch > /data/local/tmp/act-crypto.log 2>&1 &
    ACT_CRYPTO_PID=$!
    # b380: the ThemeServiceAbility timeout is not a timed-out service call but
    # SceneBoardMainAbility::initThemeService blocking on settings.getValueSync()
    # -> DataShareHelper::CreateServiceHelper -> GetFeatureInterface("data_share")
    # on the main thread.  This windowed stream records both candidate causes:
    # the silent-proxy metadata lookup (QueryMetaData / GetLocalDeviceInfo /
    # device_manager) and the fallback extension connect (ConnectExtension).
    ( /system/bin/hilog -v epoch 2>/dev/null \
        | grep -aE "initThemeService|ThemeServiceAbility|DataShareHelper|GetFeatureInterface|GetSilentProxyStatus|QueryMetaData|Get metaData fail|ConnectExtension|Connect ability failed|AppConnectManager|ExtensionAbilityManager|DeviceManagerAdapter|GetLocalDeviceInfo|device_manager|DHDM|SettingsData|settingsdata" \
        > /data/local/tmp/act-settings.log 2>&1 ) &
    ACT_SETTINGS_PID=$!
    echo "=== activation hilog streams: KvStoreDataService=$ACT_DATA_TAG_PID KvStoreMetaManager=$ACT_KVMETA_PID CryptoManager=$ACT_CRYPTO_PID settings=$ACT_SETTINGS_PID ==="
    SA_LD="/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:/system/lib64/platformsdk:/system/lib:/vendor/lib"
    # b373: b372's per-pid distributeddata log proves SA 1301 DID publish
    # (Publish SA:1301 result:0 at OnStart+132.690 s) and then the *process*
    # exited 41.1 s later because its RdbServiceImpl::AfterOpen ran under an
    # XCollie with XCOLLIE_RECOVERY (30 s) while DmAdapter waited for the
    # on-demand device_manager SA 4802.  b371's RefCountCollect explanation was
    # wrong; b373 clears XCOLLIE_RECOVERY for AfterOpen and starts SA 4802 at
    # boot.  b374 no longer lets this wait hold the account gate (the gate was
    # released when account 100 appeared) and cuts the bound from 420 s to
    # 120 s: it only delays the explicit SceneBoard fallback now.  Presence is
    # accepted from the --check helper OR from the long-lived keepalive daemon's
    # log (the helper is a short-lived process whose SAMGR proxy teardown
    # prints a harmless "*.accessToken" line).
    echo "=== b375 timeline: SA1301 wait start uptime=$(uptime_s) (gate already written) ==="
    sa1301_daemon_state() {
        [ -f /data/harmony-logs/sa_keepalive.log ] || { echo none; return; }
        # b378: the DSU image has no awk.  The old awk here always returned
        # empty, so the daemon-log presence fallback never worked.
        sa_last=$(grep -E 'SA 1301 \(distributeddata\)' /data/harmony-logs/sa_keepalive.log 2>/dev/null | tail -n 1)
        case "$sa_last" in
            *present*) echo present ;;
            *LOST*) echo lost ;;
            *) echo none ;;
        esac
    }
    if [ -x /system/bin/kpad_sa_keepalive ]; then
        sa_i=0
        sa_ready=no
        while [ "$sa_i" -lt 120 ]; do
            sa_rc=0
            env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check 1301 >/dev/null 2>&1 || sa_rc=$?
            sa_daemon=$(sa1301_daemon_state)
            if [ "$sa_rc" -eq 0 ]; then
                sa_ready=yes
                echo "=== SA 1301 distributeddata present after ${sa_i}s (helper check) ==="
                break
            fi
            if [ "$sa_daemon" = present ]; then
                sa_ready=yes
                echo "=== SA 1301 distributeddata present after ${sa_i}s (keepalive daemon log) ==="
                break
            fi
            if [ $((sa_i % 15)) -eq 0 ]; then
                echo "=== waiting for SA 1301 distributeddata: ${sa_i}s check_rc=${sa_rc} daemon=${sa_daemon} ==="
                sa_load_rc=0
                env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --load 1301 2 >/dev/null 2>&1 || sa_load_rc=$?
                echo "=== SA 1301 load at ${sa_i}s rc=${sa_load_rc} ==="
                for p in /proc/[0-9]*; do
                    n=$(cat "$p/comm" 2>/dev/null || true)
                    if [ "$n" = distributeddata ]; then
                        if [ -z "$ACT_DATA_PID" ]; then
                            /system/bin/hilog -P "${p#/proc/}" -v epoch > /data/local/tmp/act-data.log 2>&1 &
                            ACT_DATA_PID=$!
                            echo "=== activation hilog stream: distributeddata pid=${p#/proc/} collector=$ACT_DATA_PID ==="
                        fi
                        break
                    fi
                done
            fi
            sa_i=$((sa_i+1))
            sleep 1
        done
        if [ "$sa_ready" != yes ]; then
            echo "=== SA 1301 distributeddata NOT present after ${sa_i}s; continuing ==="
        fi
    else
        echo "=== SA 1301 wait skipped: /system/bin/kpad_sa_keepalive missing ==="
    fi
    # b371: always print the state here, before the long SceneBoard/composer
    # waits, so the SA evidence is collected even if the main script is cut off.
    echo "=== SA keepalive log (b371) ==="
    tail -n 80 /data/harmony-logs/sa_keepalive.log 2>/dev/null || true
    echo "=== kpad boot pid lifecycle (b373) ==="
    tail -n 20 /data/harmony-logs/kpad-boot-pids.log 2>/dev/null || true
    echo "=== XCollie AfterOpen / exit lines (b373) ==="
    tail -n 20 /data/harmony-logs/hilog-boot-xcollie.log 2>/dev/null || true
    echo "=== SA presence (b371) ==="
    for sa in 1301 3510 3704 3503 2802 1120 1121 3705 65846 4802 4607 3301 901 180 401 511; do
        sa_rc=0
        env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check "$sa" >/dev/null 2>&1 || sa_rc=$?
        if [ "$sa_rc" -eq 0 ]; then
            echo "SA $sa present"
        else
            echo "SA $sa absent (helper rc=$sa_rc)"
        fi
    done
    echo "=== distributeddata / huks processes (b371) ==="
    ps -A -o PID,UID,NAME,ARGS 2>/dev/null | grep -E "distributeddata|huks_service" | head -n 20 || true
    echo "=== DataShare tag hilog (b371) ==="
    for f in /data/local/tmp/act-data-tag.log /data/local/tmp/act-kvmeta.log /data/local/tmp/act-crypto.log \
             /data/local/tmp/act-settings.log; do
        echo "--- $f lines=$(wc -l < "$f" 2>/dev/null || echo 0) ---"
        tail -n 60 "$f" 2>/dev/null || true
    done
    for p in /proc/[0-9]*; do
        n=$(cat "$p/comm" 2>/dev/null || true)
        case "$n" in
            distributeddata)
                /system/bin/hilog -P "${p#/proc/}" -v epoch > /data/local/tmp/act-data.log 2>&1 &
                ACT_DATA_PID=$!
                echo "=== activation hilog stream: distributeddata pid=${p#/proc/} collector=$ACT_DATA_PID ==="
                break
                ;;
        esac
    done
    if [ -x /system/bin/kpad_after_activation.sh ]; then
        setsid /system/bin/kpad_after_activation.sh < /dev/null > /dev/null 2>&1 &
        echo "=== after-activation watcher launched (setsid) ==="
    else
        echo "=== after-activation watcher missing ==="
    fi
    # b374: the gate is normally already on disk from the parallel writer.  Only
    # write it here if that writer saw no account 100; keep the paths visible.
    if [ ! -f /metadata/gsi/dsu/op13compat/account-activate ] || \
       [ ! -f /data/service/el1/public/account/.dsu-activate-gate ]; then
        echo "=== b375: early activation gate missing; writing it now at uptime=$(uptime_s) ==="
        write_activation_gate
    else
        echo "=== b375: activation gate already released in parallel at uptime=$(uptime_s) ==="
    fi
    echo "=== account activation gate paths: metadata=/metadata/gsi/dsu/op13compat/account-activate account=/data/service/el1/public/account/.dsu-activate-gate ==="
    echo "=== account service registry row: $(grep -a "accountmgr" /metadata/gsi/dsu/op13compat/native-services-v2.tsv 2>/dev/null | tail -n 1) ==="
    i=0
    while [ "$i" -lt 120 ] && [ ! -f /data/local/tmp/dsu-account-activated ]; do
        i=$((i+1))
        [ "$i" -eq 60 ] && echo "=== account activation: still waiting after 60s ==="
        sleep 1
    done
    if [ -f /data/local/tmp/dsu-account-activated ]; then
        echo "=== account activation: marker=yes account_ready_store=$(param_store_get bootevent.account.ready) account_ready_client=$(timeout 10 /system/bin/param get bootevent.account.ready 2>/dev/null | head -n 1) ==="
        for f in /data/service/el1/public/account/account-bootstrap.log /data/local/tmp/account-bootstrap.log; do
            if [ -f "$f" ]; then
                echo "=== account bootstrap log (post activation) $f ==="
                tail -n 30 "$f" 2>/dev/null || true
                echo "=== account activation lines $f ==="
                grep -a "activation gate\|ActivateDefaultOsAccount\|ACCOUNT 100 STATE\|DSU native peer identity" \
                    "$f" 2>/dev/null | tail -n 20 || true
            fi
        done
        # b361: print the activation-window evidence before any long wait, then
        # give Foundation a short window and use explicit aa starts as the
        # fallback.  The detached watcher repeats the fallback if this script
        # is cut off before replacing the sentinels.
        i=0
        while [ "$i" -lt 5 ]; do
            [ "$(sceneboard_procs)" = none ] || break
            i=$((i+1)); sleep 1
        done
        echo "=== b375 timeline: activation marker observed uptime=$(uptime_s); sceneboard after activation: waited=${i}s procs=$(sceneboard_procs) ==="
        echo "=== activation foundation hilog: lines=$(wc -l < /data/local/tmp/act-foundation.log 2>/dev/null || echo 0) ==="
        grep -aE "StartUser|SwitchToUser|StartUserApps|StartHighestPriority|ImplicitQuery|highest priority|user is not existed|invalid userId|user 100|com\.ohos\.sceneboard|StartExtensionAbility|StartAbility|ProcessMgr|AppSpawn|AppMgr|NotifyStartProcessFailed|CreateNewUser|bootevent|Attach err|AttachAbilityThread|JudgeSelfCalled|IsAppSelfCalled|not self|AddWindow|CreateWindow|WindowScene|SceneSession|RequestSceneSession|WindowManager|GetCallingTokenID" \
            /data/local/tmp/act-foundation.log 2>/dev/null | tail -n 100 || true
        echo "=== b375 early activation foundation hilog: lines=$(wc -l < /data/local/tmp/act-early-foundation.log 2>/dev/null || echo 0) ==="
        grep -aE "StartUser|SwitchToUser|StartUserApps|StartHighestPriority|ImplicitQuery|highest priority|user is not existed|invalid userId|user 100|com\.ohos\.sceneboard|StartExtensionAbility|StartAbility|ProcessMgr|AppSpawn|AppMgr|NotifyStartProcessFailed|bootevent|Attach err|AttachAbilityThread|JudgeSelfCalled|AddWindow|CreateWindow|WindowScene|SceneSession|RequestSceneSession|WindowManager|GetCallingTokenID" \
             /data/local/tmp/act-early-foundation.log 2>/dev/null | tail -n 160 || true
        echo "=== activation appspawn hilog: lines=$(wc -l < /data/local/tmp/act-appspawn.log 2>/dev/null || echo 0) ==="
        grep -aE "ProcessMgr|spawn|Spawn|sceneboard|sandbox|Sandbox|fail|Fail|error|Error|token|uid|bundle" \
            /data/local/tmp/act-appspawn.log 2>/dev/null | tail -n 100 || true
        if [ "$(sceneboard_procs)" = none ]; then
            : > /data/local/tmp/desktop_fallback_started
            echo "=== sceneboard fallback: aa start -a com.ohos.sceneboard.MainAbility -b com.ohos.sceneboard -u 100 ==="
            timeout 25 /system/bin/desktop_client "$LAUNCHER_PID" aa start \
                -a com.ohos.sceneboard.MainAbility -b com.ohos.sceneboard -u 100 2>&1 | head -30 || true
            i=0
            while [ "$i" -lt 15 ]; do
                [ "$(sceneboard_procs)" = none ] || break
                i=$((i+1)); sleep 1
            done
            echo "=== sceneboard after fallback: waited=${i}s procs=$(sceneboard_procs) ==="
        fi
        if [ "$(sceneboard_procs)" = none ]; then
            echo "=== sceneboard fallback2: aa start -A action.system.home -e entity.system.home -u 100 ==="
            timeout 25 /system/bin/desktop_client "$LAUNCHER_PID" aa start \
                -A action.system.home -e entity.system.home -u 100 2>&1 | head -30 || true
            i=0
            while [ "$i" -lt 15 ]; do
                [ "$(sceneboard_procs)" = none ] || break
                i=$((i+1)); sleep 1
            done
            echo "=== sceneboard after fallback2: waited=${i}s procs=$(sceneboard_procs) ==="
        fi
        # ---- b367: access-token service and SceneBoard progress evidence ----
        echo "=== access token service state (post activation) ==="
        # Runtime safety net: after a boot where the nativetoken owner is still
        # root:root, repair it so an AccessToken restart can read it.  The real
        # fix is fchown(0,3020) in op13compat_write_tokens() (paramd tick t=2).
        chown 0:3020 /data/service/el0/access_token 2>/dev/null || true
        chmod 0750 /data/service/el0/access_token 2>/dev/null || true
        if [ -f /data/service/el0/access_token/nativetoken.json ]; then
            chown 0:3020 /data/service/el0/access_token/nativetoken.json 2>/dev/null || true
            chmod 0640 /data/service/el0/access_token/nativetoken.json 2>/dev/null || true
        fi
        ps -A -o PID,UID,NAME,ARGS 2>/dev/null | grep -E "accesstoken_service|theme_manager_service" | head -10 || true
        ls -ld /data/service/el0/access_token 2>&1 || true
        ls -l /data/service/el0/access_token/nativetoken.json 2>&1 || true
        echo "=== access token service crashes (kmsg) ==="
        dmesg 2>/dev/null | grep -aE "Child process accesstoken_service|accesstoken_service will reStart|will reStart 240" | tail -n 10 || true
        # Start per-pid SceneBoard streams (SCB tag alone misses ArkTS/JS lines
        # that use other tags).  The global ring only holds a few seconds.
        start_scb_child_streams
        # Wait for the SceneBoard MainAbility to get past initThemeService and
        # reach content/initSceneBoard.  90 s is a bound, not a guarantee: a
        # timeout prints the last SCB lines so the next step can see where it
        # stopped.
        milestone=none
        i=0
        while [ "$i" -lt 90 ]; do
            found=""
            for f in /data/local/tmp/act-scb.log /data/local/tmp/scb-*.log; do
                [ -f "$f" ] || continue
                if grep -aE "initSceneBoard ok|loadContentAndInitState|initSceneBoard_event|SetRootSceneSessionCreated|CreateWindowScene|AddWindow" "$f" 2>/dev/null | grep -q .; then
                    found=$f
                    break
                fi
            done
            if [ -n "$found" ]; then
                milestone="content($found)"
                break
            fi
            start_scb_child_streams
            if [ $((i % 15)) -eq 0 ]; then
                echo "=== sceneboard milestone wait: ${i}s procs=$(sceneboard_procs) scb_lines=$(wc -l < /data/local/tmp/act-scb.log 2>/dev/null || echo 0) ==="
            fi
            i=$((i+1)); sleep 1
        done
        echo "=== sceneboard milestone: waited=${i}s milestone=${milestone} procs=$(sceneboard_procs) ==="
        b398_evidence 2>&1 || true
        b398_start_watch
        if [ "$milestone" != none ]; then
            i=0
            while [ "$i" -lt 240 ]; do
                if dmesg 2>/dev/null | grep -aE "harmony-composer: PRESENT ok" | grep -q .; then
                    composer=present
                    break
                fi
                composer=none
                if [ $((i % 10)) -eq 0 ]; then
                    conn=$(dmesg 2>/dev/null | grep -aE "harmony-composer: display conn" | wc -l)
                    pres=$(dmesg 2>/dev/null | grep -aE "harmony-composer: PRESENT" | wc -l)
                    addfb=$(dmesg 2>/dev/null | grep -aE "harmony-composer: ADDFB2" | wc -l)
                    vsync=$(grep -ac "RequestNextVSync: First vsync" /data/harmony-logs/render-direct.log 2>/dev/null)
                    [ -n "$vsync" ] || vsync=0
                    echo "=== composer wait: ${i}s display_conn=$conn present=$pres addfb2=$addfb first_vsync=$vsync procs=$(sceneboard_procs) ==="
                    start_scb_child_streams
                fi
                i=$((i+1)); sleep 1
            done
            echo "=== composer milestone: waited=${i}s state=${composer} ==="
        fi
        echo "=== sceneboard SCB log lines=$(wc -l < /data/local/tmp/act-scb.log 2>/dev/null || echo 0) ==="
        grep -aE "initThemeService|SetRootSceneSessionCreated|loadContentAndInitState|initSceneBoard|CreateWindowScene|WindowScene|Theme|StartExtensionAbility|onCreate|error|Error|fail|Fail" \
            /data/local/tmp/act-scb.log 2>/dev/null | tail -n 180 || true
        for f in /data/local/tmp/guide-*.log; do
            [ -f "$f" ] || continue
            echo "=== startupguide child log $f lines=$(wc -l < "$f" 2>/dev/null || echo 0) ==="
            grep -aE "error|Error|fail|Fail|exception|Exception|crash|Crash|kill|Kill|startupguide" \
                "$f" 2>/dev/null | tail -n 60 || true
        done
        for f in /data/local/tmp/scb-*.log; do
            [ -f "$f" ] || continue
            echo "=== sceneboard child log $f lines=$(wc -l < "$f" 2>/dev/null || echo 0) ==="
            grep -aE "initThemeService|SetRootSceneSessionCreated|loadContentAndInitState|initSceneBoard|CreateWindowScene|WindowScene|Theme|StartExtensionAbility|onCreate|error|Error|fail|Fail" \
                "$f" 2>/dev/null | tail -n 120 || true
        done
        echo "=== access token / theme service hilog ==="
        grep -aE "Init begin|Init success|GetAllNativeTokenInfo|Dlopen libaccesstoken|VerifyAccessToken|GetSystemAbility 3503|SA:3503|ReregisterTokenSyncCallback|ThemeServiceAbility|theme_manager_service" \
            /data/local/tmp/act-atm.log /data/local/tmp/act-foundation.log 2>/dev/null | tail -n 160 || true
        echo "=== theme manager service hilog lines=$(wc -l < /data/local/tmp/act-theme.log 2>/dev/null || echo 0) ==="
        grep -aE "error|Error|fail|Fail|theme|Theme|connect|Connect|scene|Scene|start" \
            /data/local/tmp/act-theme.log 2>/dev/null | tail -n 100 || true
        echo "=== WMS / SceneSession / window hilog lines=$(wc -l < /data/local/tmp/act-wms.log 2>/dev/null || echo 0) ==="
        grep -aE "sceneboard|SceneBoard|SceneSession|WindowScene|AddWindow|CreateWindow|NewWindow|WindowToken|SetWindowScene|RequestSceneSession|WindowManager|Permission|permission|token|Token|fail|Fail|error|Error" \
            /data/local/tmp/act-wms.log 2>/dev/null | tail -n 180 || true
        echo "=== composer kmsg evidence ==="
        dmesg 2>/dev/null | grep -aE "harmony-composer: (VDI library loaded|SET_MASTER|InitDisplay|display conn|ADDFB2|PRESENT|KBUF|backlight: node|RegHotPlug|GetDisplay|SetDisplayPowerStatus|SetDisplayVsyncEnabled)" | tail -n 120 || true
        echo "=== composer kmsg counts: display_conn=$(dmesg 2>/dev/null | grep -aE 'harmony-composer: display conn' | wc -l) present=$(dmesg 2>/dev/null | grep -aE 'harmony-composer: PRESENT ok' | wc -l) addfb2=$(dmesg 2>/dev/null | grep -aE 'harmony-composer: ADDFB2' | wc -l) kbuf=$(dmesg 2>/dev/null | grep -aE 'harmony-composer: KBUF' | wc -l) ==="
        echo "=== composer frame scans / PPM (b397) ==="
        dmesg 2>/dev/null | grep -aE "harmony-composer: FRAME [0-9]+: (1080x|black=)" | tail -n 30 || true
        ls -l /metadata/gsi/dsu/logs/composer-frame-last-small.ppm \
              /metadata/gsi/dsu/logs/composer-frame-last-detail.ppm \
              /metadata/gsi/dsu/composer-frame-last-small.ppm 2>/dev/null || echo "no composer-frame-last PPM in /metadata"
        ls -l /data/harmony-logs/composer-frame-last-small.ppm \
              /data/harmony-logs/composer-frame-last-detail.ppm \
              /data/harmony-logs/composer-frames.txt 2>/dev/null || true
        tail -n 20 /data/harmony-logs/composer-frames.txt 2>/dev/null || true
        echo "=== post-activation hilog tails (foundation + appspawn) ==="
        grep -aE "sceneboard|ProcessMgr|Start.*fail|start.*fail|spawn|Sandbox|sandbox|token|uid|user is not existed|invalid userId|highest priority|Attach err|AttachAbilityThread|JudgeSelfCalled|IsAppSelfCalled|not self|AddWindow|CreateWindow|WindowScene|SceneSession|WindowManager" \
            /data/local/tmp/act-foundation.log /data/local/tmp/act-appspawn.log 2>/dev/null | tail -n 120 || true
        echo "=== post-activation process table ==="
        ps -A -o PID,NAME,ARGS 2>/dev/null | grep -E "sceneboard|appspawn|foundation|theme_manager|wallpaper|multimodal|accesstoken|distributeddata|settingsdata|locationhub|wifi_manager|powermgr|useriam|screenlock" | head -50 || true
        # b368: freeze/kill and HDF service-manager evidence.  The b367 log line
        # "com.ohos.sceneboard with pid N exit with signal:9" had no matching
        # AppDfr/AppMS line in the collected slices, so the killer was unknown.
        echo "=== AppDfr / freeeze / kill evidence ==="
        grep -aE "AppDfr|appfreeze|NotifyAppFault|processExit|LIFECYCLE|APP_FREEZE|Child process attach|Kill|kill" \
            /data/local/tmp/act-foundation.log /data/local/tmp/act-appdfr.log 2>/dev/null | tail -n 120 || true
        echo "=== AppMS fault stream (b369) ==="
        grep -aE "LIFECYCLE|THREAD_BLOCK|APP_FREEZE|will exit|faultData|faultType|PROCESS_KILL" \
            /data/local/tmp/act-appms.log 2>/dev/null | tail -n 100 || true
        echo "=== SA keepalive log (b371) ==="
        tail -n 80 /data/harmony-logs/sa_keepalive.log 2>/dev/null || true
        echo "=== SA presence (b371) ==="
        for sa in 1301 3510 3704 3503 2802 1120 1121 3705 65846 4802 4607 3301 901 180 401 511; do
            sa_rc=0
            env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check "$sa" >/dev/null 2>&1 || sa_rc=$?
            if [ "$sa_rc" -eq 0 ]; then
                echo "SA $sa present"
            else
                echo "SA $sa absent (helper rc=$sa_rc)"
            fi
        done
        echo "=== DataShare / desktop data state (b371) ==="
        ls -ld /data/service/el1/public/database/distributeddata \
               /data/app/el2/100/base/com.ohos.sceneboard \
               /data/app/el2/100/database/com.ohos.sceneboard 2>&1 || true
        ls -l /data/service/el1/public/database/distributeddata 2>/dev/null | head -n 20 || true
        ls -l /data/app/el2/100/base/com.ohos.sceneboard 2>/dev/null | head -n 20 || true
        ls -l /data/app/el2/100/database/com.ohos.sceneboard 2>/dev/null | head -n 20 || true
        echo "=== DataShare service hilog (b371) ==="
        for f in /data/local/tmp/act-data.log /data/local/tmp/act-data-tag.log \
                 /data/local/tmp/act-kvmeta.log /data/local/tmp/act-crypto.log \
                 /data/local/tmp/act-settings.log \
                 /data/harmony-logs/hilog-distributeddata-all.log \
                 /data/harmony-logs/hilog-huks_service-all.log; do
            echo "--- $f lines=$(wc -l < "$f" 2>/dev/null || echo 0) ---"
            tail -n 80 "$f" 2>/dev/null || true
        done
        echo "--- boot full hilog distributeddata/refcount lines ---"
        grep -aE "KvStoreDataService|KvStoreMetaManager|CryptoManager|SA:1301|SA 1301|distributeddata|RefCountCollect|unreferenced|GenerateRootKey|HksGenerateKey|SA:3510" \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 200 || true
        echo "--- boot SAMGR tag tail ---"
        tail -n 80 /data/harmony-logs/hilog-boot-samgr.log 2>/dev/null || true
        echo "--- boot SAFWK tag tail ---"
        tail -n 60 /data/harmony-logs/hilog-boot-safwk.log 2>/dev/null || true
        echo "=== caller token bridge + app-token rows (b372) ==="
        echo "--- app-tokens.tsv ---"
        cat /metadata/gsi/dsu/op13compat/app-tokens.tsv 2>/dev/null || true
        echo "--- token-bridge.log (tail 60) ---"
        tail -n 60 /metadata/gsi/dsu/logs/token-bridge.log 2>/dev/null || true
        echo "--- /data/local/tmp mirror ---"
        ls -l /data/local/tmp/hmos7-display 2>/dev/null | head -n 8 || true
        cat /data/local/tmp/hmos7-display/app-tokens.tsv 2>/dev/null || true
        echo "=== screenlock/FSM lines (b372) ==="
        grep -aE "SlServerHelper|ScreenLockFsm|isScreenLockDisabled|IsScreenLockDisabled|IsSecureMode|no need do screen lock|BOUNCER_TO_UNLOCK|onSystemEvent|SendScreenLockEvent" \
            /data/local/tmp/act-scb.log /data/local/tmp/scb-*.log \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 120 || true
        echo "=== freeze stacks (newest, b371) ==="
        ls -lat /data/log/eventlog/freeze 2>/dev/null | head -n 12 || true
        # b380: b379 printed only head -c 4000/12000 of the LIFECYCLE_TIMEOUT
        # stack, which cut the SceneBoard main thread at DATA_SHARE
        # GetFeatureInterface and hid the rest of the thread table.  Dump the
        # whole file and also park the newest four stacks under
        # /metadata/gsi/dsu/logs so the next analysis does not depend on the
        # serial console capture being complete.
        mkdir -p /metadata/gsi/dsu/logs/freeze 2>/dev/null || true
        freeze_n=0
        for f in $(ls -t /data/log/eventlog/freeze 2>/dev/null | grep -a '_stack$' | head -n 4); do
            freeze_n=$((freeze_n + 1))
            echo "--- freeze/$f bytes=$(wc -c < "/data/log/eventlog/freeze/$f" 2>/dev/null || echo 0) ---"
            cat "/data/log/eventlog/freeze/$f" 2>/dev/null || true
            echo
            cp -f "/data/log/eventlog/freeze/$f" "/metadata/gsi/dsu/logs/freeze/$f" 2>/dev/null || true
        done
        sb_main_stack_pid=$(sceneboard_main_pid)
        if [ -n "$sb_main_stack_pid" ]; then
            main_stack=$(ls -t /data/log/eventlog/freeze/*_"$sb_main_stack_pid"_stack 2>/dev/null | head -n 1)
            if [ -n "$main_stack" ]; then
                echo "--- main pid freeze stack $main_stack bytes=$(wc -c < "$main_stack" 2>/dev/null || echo 0) ---"
                cat "$main_stack" 2>/dev/null || true
                echo
                cp -f "$main_stack" "/metadata/gsi/dsu/logs/freeze/$(basename "$main_stack")" 2>/dev/null || true
            else
                echo "--- main pid freeze stack none for pid=$sb_main_stack_pid ---"
            fi
        fi
        echo "=== Settings / DataShare / DAE evidence (b380) ==="
        # b380: the ThemeServiceAbility 5 s/10 s timeout is produced by a
        # 20-34 s DataShare helper creation.  Print the two chains that can
        # own that cost: (a) silent-proxy metadata lookup, which reaches
        # DeviceManagerAdapter::GetLocalDevice() -> device_manager 4802 ->
        # SoftBus (absent), and (b) the fallback extension connect to
        # com.ohos.settingsdata, which currently fails with ret:-1.
        for f in /data/harmony-logs/hilog-boot-datashare.log \
                 /data/harmony-logs/hilog-boot-datasharedb.log \
                 /data/harmony-logs/hilog-boot-dataprovider.log \
                 /data/harmony-logs/hilog-boot-appconnect.log \
                 /data/harmony-logs/hilog-boot-extconnect.log \
                 /data/harmony-logs/hilog-boot-dhdm.log \
                 /data/harmony-logs/hilog-boot-devicemanager.log \
                 /data/harmony-logs/hilog-boot-amsconnect.log \
                 /data/harmony-logs/hilog-boot-serviceext.log \
                 /data/harmony-logs/hilog-boot-saclient.log; do
            echo "--- $f lines=$(wc -l < "$f" 2>/dev/null || echo 0) bytes=$(wc -c < "$f" 2>/dev/null || echo 0) ---"
            # b398: cap every raw tag dump.  b397's mirrored desktop_install.log
            # is cut at 1 MiB and these ten files alone pushed the later
            # diagnostics (MMI fd, OOBE, composer) past the cut.
            echo "  (b398: last 120 lines only; head=$(head -c 200 "$f" 2>/dev/null | tr '\n' ' ' | cut -c1-120))"
            tail -n 120 "$f" 2>/dev/null || true
        done
        echo "--- SettingsData provider connect failures (all logs) ---"
        grep -aE "ConnectExtension|Connect ability failed|AppConnectManager: Wait|Get metaData fail|GetSilentProxyStatus|No store meta|QueryMetaData" \
            /data/local/tmp/act-data.log /data/local/tmp/act-settings.log \
            /data/harmony-logs/hilog-boot-appconnect.log \
            /data/harmony-logs/hilog-boot-extconnect.log \
            /data/harmony-logs/hilog-boot-amsconnect.log \
            /data/harmony-logs/hilog-boot-serviceext.log \
            /data/harmony-logs/hilog-boot-saclient.log \
            /data/harmony-logs/hilog-boot-datashare.log 2>/dev/null | tail -n 200 || true
        echo "--- SceneBoard kill reasons (Js Error vs LIFECYCLE_TIMEOUT) ---"
        grep -aE "PROCESS_KILL.*com.ohos.sceneboard|reason=Js Error|reason=LIFECYCLE_TIMEOUT" \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 40 || true
        echo "--- AppKit JS error message/stack (b394) ---"
        grep -aE "PROCESS_KILL,JS_ERROR|isUncatchable|message: |stack: |exception occurred" \
            /data/harmony-logs/hilog-boot-appkit.log 2>/dev/null | tail -n 80 || true
        echo "--- startup-guide watchdog / OOBE (b394/b422) ---"
        grep -aE "guide: (watchdog|killed|disabling)|hwstartupguide|OobeService|isOobe" \
            /data/harmony-logs/hilog-boot-all.log /data/local/tmp/guide-*.log 2>/dev/null | tail -n 60 || true
        echo "guide kills=$(grep -ac 'guide: killed' /data/harmony-logs/paramd.log 2>/dev/null || echo 0) (b422 expects 0)"
        echo "guide disable=$(grep -ac 'guide: disabling' /data/harmony-logs/paramd.log 2>/dev/null || echo 0) guide-disable.log=$(ls -l /data/harmony-logs/guide-disable.log 2>/dev/null || echo absent)"
        grep -aE "oobe: (SceneBoard|settings|user_setup|giving)" /data/harmony-logs/paramd.log 2>/dev/null | tail -n 20 || true
        tail -n 20 /data/harmony-logs/guide-disable.log 2>/dev/null || true
        echo "oobe keys in SettingsData (b422 must all be 1):"
        for db in /data/app/el1/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db \
                  /data/app/el1/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db; do
            [ -f "$db" ] || continue
            for tb in SETTINGSDATA USER_SETTINGSDATA_100 USER_SETTINGSDATA_SECURE_100; do
                echo "  $tb: $(timeout 8 /system/bin/sqlite3 "$db" \
                    "SELECT KEYWORD||'='||VALUE FROM $tb WHERE KEYWORD IN ('device_provisioned','user_setup_complete','basic_statement_agreed','is_ota_finished');" 2>&1 | head -n 8 | paste -sd' ' - 2>/dev/null)"
            done
        done
        echo "--- renderer effects / CPU big-core perf (b396) ---"
        grep -aE "^persist\.sys\.graphic\.(blurEnabled|HpsBlurEnable|motionBlurEnabled|maskLinearBlurEnabled|HveFilterEnable|foregroundFilterEnabled)=" \
            /system/etc/param/graphic.para 2>/dev/null || true
        for k in persist.sys.graphic.blurEnabled persist.sys.graphic.HpsBlurEnable \
                 persist.sys.graphic.motionBlurEnabled persist.sys.graphic.maskLinearBlurEnabled \
                 persist.sys.graphic.HveFilterEnable persist.sys.graphic.foregroundFilterEnabled; do
            v=$(timeout 5 /system/bin/param get "$k" 2>/dev/null | head -n 1)
            echo "$k=${v:-?}"
        done
        grep -aE "cpu: (big-core|perf|thermal|beat|policy)" /data/harmony-logs/paramd.log 2>/dev/null | tail -n 40 || true
        for p in policy4 policy7; do
            echo "$p governor=$(cat /sys/devices/system/cpu/cpufreq/$p/scaling_governor 2>/dev/null) min=$(cat /sys/devices/system/cpu/cpufreq/$p/scaling_min_freq 2>/dev/null) max=$(cat /sys/devices/system/cpu/cpufreq/$p/scaling_max_freq 2>/dev/null) cpuinfo_max=$(cat /sys/devices/system/cpu/cpufreq/$p/cpuinfo_max_freq 2>/dev/null)"
        done
        echo "bigcore opt-out=$(ls -l /data/service/el1/public/kpad/no_bigcore_perf 2>/dev/null || echo absent)"
        echo "--- SettingsData upgrade / SceneBoard storm counters (b397) ---"
        echo "SettingsData UpgradeApp lines=$(grep -ac 'UpgradeApp app, bundleName: com.ohos.settingsdata' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
        echo "SceneBoard JSE849 lines=$(grep -ac 'JSE849' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
        echo "SceneBoard PROCESS_KILL lines=$(grep -ac 'PROCESS_KILL.*com.ohos.sceneboard' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
        grep -aE 'UpgradeApp app, bundleName: com.ohos.settingsdata|JSE849|PROCESS_KILL.*com.ohos.sceneboard' \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 12 || true
        echo "--- partial render truth (b397) ---"
        grep -aE '^rosen\.(uni\.)?partialrender\.enabled=' /system/etc/param/graphic.para 2>/dev/null || true
        for k in rosen.uni.partialrender.enabled rosen.partialrender.enabled; do
            v=$(timeout 5 /system/bin/param get "$k" 2>/dev/null | head -n 1)
            echo "param $k=${v:-?}"
        done
        echo "expected: param rosen.uni.partialrender.enabled=0 and param rosen.partialrender.enabled=0"
        echo "(b394/b396 wrote false; RS parses these as integers with default 4 -> partial render stayed ON. b397 writes 0; both must read 0)"
        echo "render-direct MergeDirtyHistory invalid-age lines=$(grep -ac 'MergeDirtyHistory with invalid buffer age' /data/harmony-logs/render-direct.log 2>/dev/null || echo 0) RenderFrame_too_long=$(grep -ac 'RenderFrame task too long' /data/harmony-logs/render-direct.log 2>/dev/null || echo 0)"
        grep -aE 'RenderFrame task too long' /data/harmony-logs/render-direct.log 2>/dev/null | tail -n 8 || true
        echo "--- OOBE flags (b397) ---"
        for db in /data/app/el1/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db \
                  /data/app/el2/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db \
                  /data/app/el1/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db \
                  /data/app/el2/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db; do
            [ -f "$db" ] || continue
            echo "settingsdata db=$db bytes=$(wc -c < "$db" 2>/dev/null || echo 0)"
            for tb in SETTINGSDATA USER_SETTINGSDATA_100 USER_SETTINGSDATA_SECURE_100; do
                echo "  $tb: $(timeout 8 /system/bin/sqlite3 "$db" \
                    "SELECT KEYWORD||'='||VALUE FROM $tb WHERE KEYWORD IN ('user_setup_complete','device_provisioned','basic_statement_agreed','is_ota_finished');" 2>&1 | head -n 8 | paste -sd' ' - 2>/dev/null)"
            done
        done
        echo "OOBE opt-out allow_startupguide=$(ls -l /data/service/el1/public/kpad/allow_startupguide 2>/dev/null || echo absent)"
        grep -aE 'oobe: ' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 20 || true
        echo "--- MMI touch (b397) ---"
        for e in /sys/class/input/event*; do
            [ -e "$e/device/name" ] || continue
            echo "$(basename "$e") name=$(cat "$e/device/name" 2>/dev/null)"
        done
        for cp in /proc/[0-9]*/comm; do
            [ -r "$cp" ] || continue
            [ "$(cat "$cp" 2>/dev/null)" = "multimodalinput" ] || continue
            pid=${cp#/proc/}; pid=${pid%/comm}
            echo "MMI pid=$pid state=$(grep -a '^State:' /proc/$pid/status 2>/dev/null | head -n 1) threads=$(grep -a '^Threads:' /proc/$pid/status 2>/dev/null | head -n 1) wchan=$(cat /proc/$pid/wchan 2>/dev/null)"
            for fd in /proc/$pid/fd/*; do
                target=$(readlink "$fd" 2>/dev/null) || continue
                case "$target" in /dev/input/*) echo "  fd ${fd##*/} -> $target";; esac
            done
        done
        grep -aE 'LibinputAdapter|open_restricted|OnDeviceAdded|Data share not start|GetSilentProxyStatus|GetSaWrap SA:180|SA:3299|registering observer' \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 60 || true
        echo "--- touch raw / libinput tags / NVT driver (b422) ---"
        grep -aE "touch-raw:|b422 udev-tags|b422 udev-prop|b422 libinput_path_add_device|b422 dev=" \
            /data/harmony-logs/paramd.log /data/harmony-logs/input_compat.log 2>/dev/null | tail -n 60 || true
        dmesg 2>/dev/null | grep -aiE "nt36536e|nvt|touch.*(probe|irq|register)|input: NVTCapacitive" | tail -n 40 || true
        for e in /sys/class/input/event*; do
            [ -e "$e/device/name" ] || continue
            case "$(cat "$e/device/name" 2>/dev/null)" in
                *TouchScreen*|*touchscreen*)
                    echo "touch caps $(basename "$e"): name=$(cat "$e/device/name" 2>/dev/null) prop=$(cat "$e/device/properties" 2>/dev/null) abs=$(cat "$e/device/capabilities/abs" 2>/dev/null) key=$(cat "$e/device/capabilities/key" 2>/dev/null)"
                    ;;
            esac
        done
        echo "--- brightness / auto brightness (b422) ---"
        for n in /sys/class/leds/lcd-backlight/brightness /sys/class/leds/lcd-backlight/max_brightness; do
            [ -r "$n" ] && echo "$n=$(cat "$n" 2>/dev/null)"
        done
        grep -aE "bright: |brightness" /data/harmony-logs/paramd.log 2>/dev/null | tail -n 40 || true
        grep -aE "SetScreenBacklight|BrightnessManager|auto brightness|AutoAdjustBrightness|UpdateBrightness" \
            /data/harmony-logs/render-direct.log /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 40 || true
        echo "auto_brightness opt-out auto_brightness_on=$(ls -l /data/service/el1/public/kpad/auto_brightness_on 2>/dev/null || echo absent)"
        for db in /data/app/el1/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db \
                  /data/app/el1/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db; do
            [ -f "$db" ] || continue
            for tb in SETTINGSDATA USER_SETTINGSDATA_100 USER_SETTINGSDATA_SECURE_100; do
                echo "  auto brightness $tb: $(timeout 8 /system/bin/sqlite3 "$db" \
                    "SELECT KEYWORD||'='||VALUE FROM $tb WHERE KEYWORD IN ('settings.display.auto_screen_brightness','settings.display.screen_brightness_status','settings.display.offset_lux');" 2>&1 | head -n 4 | paste -sd' ' - 2>/dev/null)"
            done
        done
        echo "--- display mode / density (b394/b422) ---"
        cat /system/etc/kpad_display_mode 2>/dev/null || true
        ls -l /data/service/el1/public/kpad/display_mode 2>/dev/null || true
        grep -aE "harmony-composer: (rendermode|PRESENT scale|PRESENT setup)|display: mode=" \
            /data/harmony-logs/kmsg.txt 2>/dev/null | tail -n 30 || true
        grep -aE "ConfigureDpi|PhysicalScreenInit|GetDisplayCapability" \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 20 || true
        echo "=== SAMGR / HDF SA evidence (5100 must stay inserted) ==="
        dmesg 2>/dev/null | grep -aE "SAMGR: (insert|rm DeadSA|rm SA) SA:5100|hdf_devmgr|hdfprobe: hdf|hdfsup:" | tail -n 80 || true
        grep -aE "5100|hdf_devmgr|hdf" /data/local/tmp/act-samgr.log 2>/dev/null | tail -n 60 || true
        echo "=== HDI servmgr / allocator errors (expected 0) ==="
        echo "--- hdi_servmgr_client lines=$(wc -l < /data/local/tmp/act-hdi.log 2>/dev/null || echo 0) ---"
        tail -n 20 /data/local/tmp/act-hdi.log 2>/dev/null || true
        echo "--- allocator_proxy lines=$(wc -l < /data/local/tmp/act-alloc.log 2>/dev/null || echo 0) ---"
        tail -n 20 /data/local/tmp/act-alloc.log 2>/dev/null || true
        echo "=== theme resource presence ==="
        echo "--- b425 /sys_prod/media/themes ---"
        ls -la /sys_prod/media/themes 2>&1 || true
        echo "--- b425 bootanimation (deferred by paramd) ---"
        grep -aE 'bootanim: |bootevent: completed=' /data/harmony-logs/paramd.log 2>/dev/null | tail -n 12 || true
        grep -aE 'bootevent\.bootanimation\.(started|ready|finished)' /dev/kpadparams.store 2>/dev/null | tail -n 6 || true
        tail -n 20 /data/harmony-logs/bootanimation.log 2>/dev/null || true
        echo "--- b425 theme services (ThemeDataService / ThemeServiceAbility) ---"
        grep -aE 'ThemeDataService|ThemeServiceAbility|ThemeManager|theme_manager_service|theme_data_service' \
            /data/harmony-logs/hilog-boot-all.log /data/local/tmp/act-theme.log 2>/dev/null | tail -n 30 || true
        echo "  ThemeServiceAbility FAIL/INACTIVE lines: $(grep -acE 'ThemeServiceAbility.*(FAIL|INACTIVE|fail|inactive)' /data/harmony-logs/hilog-boot-all.log 2>/dev/null || echo 0)"
        ls -ld /sys_prod/variant/region_comm/china/resource/themes/theme/default 2>&1 || true
        ls -l /sys_prod/variant/region_comm/china/resource/themes/theme/default/description.json \
              /sys_prod/variant/region_comm/china/resource/themes/theme/default/lock/manifest.json 2>&1 || true
        ls -l /data/service/el1/public/themes/100/a/system/description.json \
              /data/service/el1/public/themes/100/b/system/description.json 2>&1 || true
        [ -n "$ACT_FOUND_PID" ] && kill "$ACT_FOUND_PID" 2>/dev/null || true
        [ -n "$ACT_AS_PID" ] && kill "$ACT_AS_PID" 2>/dev/null || true
        [ -n "$ACT_SCB_PID" ] && kill "$ACT_SCB_PID" 2>/dev/null || true
        [ -n "$ACT_ATM_PID" ] && kill "$ACT_ATM_PID" 2>/dev/null || true
        [ -n "$ACT_THEME_PID" ] && kill "$ACT_THEME_PID" 2>/dev/null || true
        [ -n "$ACT_WMS_PID" ] && kill "$ACT_WMS_PID" 2>/dev/null || true
        [ -n "$ACT_APPDFR_PID" ] && kill "$ACT_APPDFR_PID" 2>/dev/null || true
        [ -n "$ACT_APPMS_PID" ] && kill "$ACT_APPMS_PID" 2>/dev/null || true
        [ -n "$ACT_SAMGR_PID" ] && kill "$ACT_SAMGR_PID" 2>/dev/null || true
        [ -n "$ACT_HDI_PID" ] && kill "$ACT_HDI_PID" 2>/dev/null || true
        [ -n "$ACT_ALLOC_PID" ] && kill "$ACT_ALLOC_PID" 2>/dev/null || true
        [ -n "$ACT_DATA_PID" ] && kill "$ACT_DATA_PID" 2>/dev/null || true
        [ -n "$ACT_DATA_TAG_PID" ] && kill "$ACT_DATA_TAG_PID" 2>/dev/null || true
        [ -n "$ACT_KVMETA_PID" ] && kill "$ACT_KVMETA_PID" 2>/dev/null || true
        [ -n "$ACT_CRYPTO_PID" ] && kill "$ACT_CRYPTO_PID" 2>/dev/null || true
        for p in $ACT_SCB_CHILD_PID; do kill "$p" 2>/dev/null || true; done
        echo "=== appspawn log tail ==="
        tail -n 40 /data/harmony-logs/appspawn.log 2>/dev/null || true
        echo "=== appspawn sceneboard lines ==="
        grep -a -i "sceneboard" /data/harmony-logs/appspawn.log 2>/dev/null | tail -n 20 || true
        echo "=== appspawn hilog (post activation, tag=APPSPAWN parent+children) ==="
        timeout 20 /system/bin/hilog -x -T APPSPAWN 2>/dev/null | grep -aE "sceneboard|SetAppAccessToken|token|Execute hook|result|sandbox|SpawnFailed|invalid" | tail -n 120 || true
        # b363: the app process had fd 1/2 on /dev/null, so libc/libc++ SIGABRT
        # text never reached appspawn.log and no tag filter could see the app's
        # own HiLog.  Print the new crash log, the full HiLog ring and the
        # faultlogger directory so the abort reason is in this one log.
        echo "=== app crash diagnostics ==="
        if [ -f /data/local/tmp/kpad-crash/app.log ]; then
            echo "=== app crash log: bytes=$(wc -c < /data/local/tmp/kpad-crash/app.log 2>/dev/null || echo 0) ==="
            tail -n 260 /data/local/tmp/kpad-crash/app.log 2>/dev/null || true
        else
            echo "=== app crash log: none ==="
        fi
        # b364: an app is chrooted, so its crash log is written to its own
        # /data/storage/el2/base (kpad-crash.log) and therefore appears here.
        echo "=== app crash files in app data (newest 3) ==="
        for cf in $(ls -t /data/app/el2/*/base/*/kpad-crash.log 2>/dev/null | head -n 3); do
            echo "=== app data crash $cf bytes=$(wc -c < "$cf" 2>/dev/null || echo 0) ==="
            tail -n 120 "$cf" 2>/dev/null || true
        done
        echo "=== appspawn wrapper lines for app children ==="
        grep -a "appspawn wrapper: starting" /data/harmony-logs/appspawn.log 2>/dev/null | tail -n 12 || true
        echo "=== faultlogger dir ==="
        ls -lat /data/log/faultlog/faultlogger 2>&1 | head -n 20 || true
        for f in $(ls -t /data/log/faultlog/faultlogger 2>/dev/null | head -n 3); do
            echo "=== faultlog $f ==="
            head -n 80 "/data/log/faultlog/faultlogger/$f" 2>/dev/null || true
        done
        echo "=== full hilog dump ==="
        timeout 60 /system/bin/hilog -x -v epoch > /data/local/tmp/hilog-full.log 2>&1 || true
        echo "=== full hilog lines=$(wc -l < /data/local/tmp/hilog-full.log 2>/dev/null || echo 0) ==="
        sb_pid=$(sed -n 's/.*Child process:com.ohos.sceneboard success pid:\([0-9][0-9]*\).*/\1/p' /data/local/tmp/act-appspawn.log 2>/dev/null | tail -n 1)
        echo "=== full hilog sceneboard child pid=${sb_pid:-none} ==="
        if [ -n "$sb_pid" ]; then
            grep -aE " $sb_pid +[0-9]+ |sceneboard|SceneBoard" /data/local/tmp/hilog-full.log 2>/dev/null | tail -n 200 || true
        fi
        echo "=== full hilog crash keywords ==="
        grep -aE "Assertion|assert|abort|Abort|terminate|Terminate|libc\+\+|libc:|SIGABRT|signal:6|signal 6|KpadCrash" /data/local/tmp/hilog-full.log 2>/dev/null | tail -n 120 || true
        echo "=== full hilog attach/window keywords ==="
        grep -aE "Attach err|AttachAbilityThread|JudgeSelfCalled|IsAppSelfCalled|not self|AddWindow|CreateWindow|NewWindow|WindowScene|SceneSession|RequestSceneSession|WindowManagerService|WindowToken|GetCallingTokenID|PendingSessionActivation" /data/local/tmp/hilog-full.log 2>/dev/null | tail -n 160 || true
        echo "=== renderer and composer evidence ==="
        for f in /data/harmony-logs/render-direct.log \
                 /data/harmony-logs/hdf-composer_host.log \
                 /data/harmony-logs/hdf-composer-hilog.log; do
            [ -f "$f" ] || continue
            echo "--- $f bytes=$(wc -c < "$f" 2>/dev/null || echo 0) ---"
            grep -aE "render service init|PhysicalScreen|GetScreenCapability|screenType|display conn|PRESENT|ADDFB2|KBUF|COMMIT|InitDisplay|GetDisplayCapability|RegHotPlug|CreateSurface|AddWindow|RequestNextVSync" "$f" 2>/dev/null | tail -n 80 || true
            echo "--- $f tail ---"
            tail -n 40 "$f" 2>/dev/null || true
        done
        if [ -f /data/harmony-logs/render-direct.log ]; then
            echo "--- render-direct first-vsync lines ---"
            grep -a "RequestNextVSync: First vsync" /data/harmony-logs/render-direct.log 2>/dev/null | tail -n 20 || true
        fi
        echo "=== DRM clients (master column) ==="
        head -n 20 /sys/kernel/debug/dri/0/clients 2>&1 || true
        echo "=== renderer/composer processes ==="
        for p in /proc/[0-9]*; do
            n=$(cat "$p/comm" 2>/dev/null || true)
            case "$n" in render_service*|composer_host|hdf_devhost) echo "${p#/proc/} $n" ;; esac
        done
        echo "=== appspawn token events (current boot) ==="
        grep -aE "app token (synthesized|retained|accepted|from recorded|replaced)|app identity committed|app identity publication" /data/harmony-logs/appspawn.log 2>/dev/null | tail -n 40 || true
        echo "=== app-token registry ==="
        cat /metadata/gsi/dsu/op13compat/app-tokens.tsv 2>/dev/null || true
        echo "=== post-activation SceneBoard uid/sandbox roots ==="
        uid_now=$(scene_uid_from_bms_log || true)
        if [ -n "$uid_now" ]; then
            echo "=== post-activation SceneBoard uid=$uid_now ==="
            /system/bin/kpad_prepare_scene_data.sh "$uid_now" 2>/dev/null && \
                echo "=== post-activation data roots prepared for uid=$uid_now ==="
        else
            echo "=== post-activation SceneBoard uid still unknown ==="
        fi
        echo "=== op13compat app-token events ==="
        tail -n 20 /metadata/gsi/dsu/op13compat/events.log 2>/dev/null || true
        echo "=== op13compat app identities ==="
        ls -l /metadata/gsi/dsu/op13compat/app-identities 2>/dev/null | tail -n 12 || true
        for f in /metadata/gsi/dsu/op13compat/app-identities/*; do
            [ -f "$f" ] && echo "identity $(basename "$f"): $(cat "$f" 2>/dev/null)"
        done
        echo "=== post-activation SceneBoard identity retry ==="
        timeout 60 /system/bin/desktop_client "$LAUNCHER_PID" bm dump -n com.ohos.sceneboard -u 100 \
            > /data/local/tmp/sceneboard-dump-100b.json 2>/data/local/tmp/sceneboard-dump-100b.err || true
        echo "=== post-activation dump bytes=$(wc -c < /data/local/tmp/sceneboard-dump-100b.json 2>/dev/null || echo 0) ==="
        if scene_row=$(/system/bin/kpad_scene_uid /data/local/tmp/sceneboard-dump-100b.json 2>/data/local/tmp/sceneboard-dump-100b.uid); then
            set -- $scene_row
            echo "=== post-activation SceneBoard identity: uid=$1 token=$2 source=$3 ==="
            echo "=== post-activation accessToken fields (bm dump) ==="
            grep -aE '"accessTokenId"|"accessTokenIdEx"' /data/local/tmp/sceneboard-dump-100b.json 2>/dev/null | head -n 4 || true
            /system/bin/kpad_prepare_scene_data.sh "$1" 2>/dev/null && \
                echo "=== post-activation data roots prepared for uid=$1 ==="
            boot=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null || true)
            if [ -n "$boot" ] && [ -n "$2" ]; then
                printf '%s\t%s\t%s\tcom.ohos.sceneboard\n' "$boot" "$1" "$2" \
                    > /metadata/gsi/dsu/op13compat/app-tokens.tsv
                chmod 0644 /metadata/gsi/dsu/op13compat/app-tokens.tsv
                mirror_app_token_rows
                echo "=== post-activation app-token row recorded for boot $boot ==="
                record_settingsdata_app_token 100 "$boot"
            fi
        else
            echo "=== post-activation identity parse failed ==="
            tail -n 3 /data/local/tmp/sceneboard-dump-100b.err 2>/dev/null || true
            head -c 400 /data/local/tmp/sceneboard-dump-100b.json 2>/dev/null || true
            echo
        fi
        echo "=== bm dump probe (post activation) ==="
        /system/bin/desktop_client "$LAUNCHER_PID" bm dump -a 2>&1 | head -20 || true
        echo "=== post-activation block complete ==="
        : > /data/local/tmp/desktop_post_activation_done
    else
        echo "account activation marker not seen within 120s"
        echo "=== account activation gate on disk: metadata=$(ls -l /metadata/gsi/dsu/op13compat/account-activate 2>&1) account=$(ls -l /data/service/el1/public/account/.dsu-activate-gate 2>&1) ==="
        for f in /data/service/el1/public/account/account-bootstrap.log /data/local/tmp/account-bootstrap.log; do
            if [ -f "$f" ]; then
                echo "=== account bootstrap log (activation missing) $f ==="
                tail -n 30 "$f" 2>/dev/null || true
                echo "=== account activation lines $f ==="
                grep -a "activation gate\|ActivateDefaultOsAccount\|ACCOUNT 100 STATE\|DSU native peer identity" \
                    "$f" 2>/dev/null | tail -n 20 || true
            fi
        done
    fi
else
    # b375: the gate is written by the parallel early writer as soon as
    # account 100 exists, several minutes before the install verdict in the
    # slow-BMS case.  Never derive "gate not written" from the install result:
    # report the real files and, when they exist, the account side's activation
    # evidence.  This is the fix for b374's contradictory tail
    # ("gate written" at t=126 vs "gate NOT written: bm install failed").
    if gate_both; then
        echo "=== b375: bm install failed, but the activation gate IS on disk: $(gate_state) (written early; it is not withdrawn) ==="
        i=0
        while [ "$i" -lt 30 ] && [ ! -f /data/local/tmp/dsu-account-activated ]; do
            i=$((i+1)); sleep 1
        done
        echo "=== b375 account side: marker=$( [ -f /data/local/tmp/dsu-account-activated ] && echo yes || echo no ) account100=$(account100_ready && echo yes || echo no) after ${i}s ==="
        for f in /data/service/el1/public/account/account-bootstrap.log /data/local/tmp/account-bootstrap.log; do
            if [ -f "$f" ]; then
                echo "=== account bootstrap log (b375 install failure) $f ==="
                tail -n 20 "$f" 2>/dev/null || true
                echo "=== account activation lines $f ==="
                grep -a "activation gate present\|calling ActivateDefaultOsAccount\|ActivateDefaultOsAccount ret=\|ACCOUNT 100 STATE\|DSU native peer identity" \
                    "$f" 2>/dev/null | tail -n 20 || true
            fi
        done
    else
        echo "=== account activation gate NOT written at script exit: $(gate_state) (bm install failed: rc=$RC bms=$BMS_STATE; the early writer keeps polling until 900s) ==="
    fi
fi
echo "=== appspawn probe: process=$(appspawn_state) socket=$(ls -l /dev/unix/socket/AppSpawn 2>&1) ==="
echo "=== boot completion: store=$(param_store_get bootevent.boot.completed) client=$(timeout 10 /system/bin/param get bootevent.boot.completed 2>/dev/null | head -n 1) ==="
# b398: the watcher's evidence is the only record of what happened *after* the
# first 1 MiB of this log (SA 180/1301/3299 gaps, JS_ERROR counts, hisysevent).
echo "=== b398 evidence tail (b398-evidence.log) lines=$(wc -l < /data/harmony-logs/b398-evidence.log 2>/dev/null || echo 0) ==="
tail -n 100 /data/harmony-logs/b398-evidence.log 2>/dev/null || true
echo "=== b398 JS_ERROR text (final: hisysevent AAFWK/JS_ERROR, b399) ==="
if [ -x /system/bin/hisysevent ]; then
    /system/bin/hisysevent -l -c WHOLE_WORD -o AAFWK -n JS_ERROR -m 6 2>&1 | head -n 24 || true
fi
echo "=== b399 SA keepalive log (tail 120) ==="
tail -n 120 /data/harmony-logs/sa_keepalive.log 2>/dev/null || true
echo "=== b399 SAMGR timeline (180/401/3299 on-demand, tail 40) ==="
grep -aE "insert onDemand SA:|Scheduler SA:(180|401|3299) |is unloading|abilityStateScheduler is nullptr" \
    /data/harmony-logs/hilog-boot-samgr.log 2>/dev/null | tail -n 40 || true
exit "$RC"
