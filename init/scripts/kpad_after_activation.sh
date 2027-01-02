#!/system/bin/sh
# b361: detached SceneBoard fallback for the account-activation window.
#
# The collected b360 desktop_install.log ended at the "account activation
# lines" header: the main script's 60 s SceneBoard wait and its aa fallback
# never appeared in the log.  This helper is started with setsid from
# kpad_install_desktop.sh *before* the activation gate is written.  It waits
# for /data/local/tmp/dsu-account-activated itself and, if the main script has
# not completed its post-activation block, performs the same two aa starts and
# records the results.  Every line is appended to both its own log and the
# collected /data/harmony-logs/desktop_install.log (paramd mirrors that file to
# /metadata/gsi/dsu/desktop_install.log for the host).
export HMOS7_TOKEN_LIBRARY=/system/lib64/libsamgr_desktop_bridge.so
export HMOS7_CLIENT_COMPAT=/system/lib64/libop13compat.so
LOG=/data/harmony-logs/desktop_after_activation.log
MAIN=/data/harmony-logs/desktop_install.log
mkdir -p /data/harmony-logs 2>/dev/null || true
: >> "$LOG" 2>/dev/null || true
: >> "$MAIN" 2>/dev/null || true
note() { echo "$*" | tee -a "$LOG" "$MAIN" 2>/dev/null || true; }
run_aa() {
    note "=== detached aa start: $* ==="
    timeout 25 /system/bin/desktop_client "$LAUNCHER_PID" aa start "$@" 2>&1 \
        | head -30 | tee -a "$LOG" "$MAIN" 2>/dev/null || true
}
# b371: the b370 watcher replaced the main script's tail but only printed its
# own 20 lines, so nothing showed distributeddata's hilog, the SA keepalive
# state, the SceneBoard window lines or the composer counters.  This snapshot
# runs at takeover and then every 30 s until the main script completes.
SA_LD="/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:/system/lib64/platformsdk:/system/lib:/vendor/lib"
snapshot() {
    tag="$1"
    {
        echo "=== watcher snapshot ${tag} uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null) procs=$(sceneboard_procs) ==="
        echo "--- keepalive log ---"
        tail -n 60 /data/harmony-logs/sa_keepalive.log 2>/dev/null || true
        echo "--- boot pid lifecycle (b373) ---"
        tail -n 20 /data/harmony-logs/kpad-boot-pids.log 2>/dev/null || true
        echo "--- XCollie AfterOpen / exit lines (b373) ---"
        tail -n 20 /data/harmony-logs/hilog-boot-xcollie.log 2>/dev/null || true
        echo "--- SA presence ---"
        for sa in 1301 3510 3704 3503 2802 1120 1121 3705 65846 3301 901; do
            sa_rc=0
            env LD_LIBRARY_PATH="$SA_LD" /system/bin/kpad_sa_keepalive --check "$sa" >/dev/null 2>&1 || sa_rc=$?
            if [ "$sa_rc" -eq 0 ]; then
                echo "SA $sa present"
            else
                echo "SA $sa absent (helper rc=$sa_rc)"
            fi
        done
        echo "--- distributeddata / huks / sceneboard procs ---"
        ps -A -o PID,UID,NAME,ARGS 2>/dev/null | grep -E "distributeddata|huks_service|sceneboard|appspawn" | head -n 20 || true
        echo "--- DataShare tag hilog ---"
        for f in /data/local/tmp/act-data.log /data/local/tmp/act-data-tag.log \
                 /data/local/tmp/act-kvmeta.log /data/local/tmp/act-crypto.log \
                 /data/harmony-logs/hilog-boot-kvdataservice.log \
                 /data/harmony-logs/hilog-boot-kvmetamanager.log \
                 /data/harmony-logs/hilog-boot-cryptomanager.log \
                 /data/harmony-logs/hilog-distributeddata-all.log \
                 /data/harmony-logs/hilog-huks_service-all.log; do
            [ -f "$f" ] || continue
            echo "[$f lines=$(wc -l < "$f" 2>/dev/null || echo 0)]"
            tail -n 40 "$f" 2>/dev/null || true
        done
        echo "--- caller token bridge (b372) ---"
        cat /metadata/gsi/dsu/op13compat/app-tokens.tsv 2>/dev/null || true
        echo "--- /data/local/tmp mirror ---"
        cat /data/local/tmp/hmos7-display/app-tokens.tsv 2>/dev/null || true
        tail -n 40 /metadata/gsi/dsu/logs/token-bridge.log 2>/dev/null || true
        echo "--- boot hilog distributeddata/refcount lines ---"
        tail -n 20000 /data/harmony-logs/hilog-boot-all.log 2>/dev/null \
            | grep -aE "KvStoreDataService|KvStoreMetaManager|CryptoManager|SA:1301|SA 1301|distributeddata|RefCountCollect|unreferenced|GenerateRootKey|HksGenerateKey|SA:3510" \
            | tail -n 120 || true
        echo "--- SceneBoard content/window lines ---"
        grep -aE "initSceneBoard|loadContentAndInitState|SetRootSceneSessionCreated|CreateWindowScene|AddWindow|init orientation settings DataShare|no left retry|dataShareHelper|Load SA: 1301" \
            /data/local/tmp/act-scb.log /data/local/tmp/scb-*.log 2>/dev/null | tail -n 80 || true
        echo "--- b374 early activation foundation (gate released before install) ---"
        grep -aE "StartUser|SwitchToUser|StartUserApps|StartHighestPriority|ImplicitQuery|highest priority|user is not existed|invalid userId|com\.ohos\.sceneboard|StartExtensionAbility|ProcessMgr|AppSpawn|NotifyStartProcessFailed|Attach err|AttachAbilityThread|AddWindow|CreateWindow" \
            /data/local/tmp/act-early-foundation.log 2>/dev/null | tail -n 120 || true
        echo "--- ScreenLock FSM / system-app permission lines (b372) ---"
        grep -aE "SlServerHelper|ScreenLockFsm|isScreenLockDisabled|no need do screen lock|BOUNCER_TO_UNLOCK|onSystemEvent errorCode|Calling app is not system app" \
            /data/local/tmp/act-scb.log /data/local/tmp/scb-*.log \
            /data/harmony-logs/hilog-boot-all.log 2>/dev/null | tail -n 80 || true
        echo "--- composer ---"
        echo "display_conn=$(dmesg 2>/dev/null | grep -ac 'harmony-composer: display conn') present=$(dmesg 2>/dev/null | grep -ac 'harmony-composer: PRESENT') addfb2=$(dmesg 2>/dev/null | grep -ac 'harmony-composer: ADDFB2')"
        dmesg 2>/dev/null | grep -aE "harmony-composer: (display conn|PRESENT ok|ADDFB2)" | tail -n 20 || true
        echo "--- renderer first vsync ---"
        grep -a "RequestNextVSync: First vsync" /data/harmony-logs/render-direct.log 2>/dev/null | tail -n 5 || true
        echo "--- newest freeze stacks ---"
        for f in $(ls -t /data/log/eventlog/freeze/*_stack 2>/dev/null | head -n 2); do
            echo "[$f bytes=$(wc -c < "$f" 2>/dev/null || echo 0)]"
            head -c 4000 "$f" 2>/dev/null || true
            echo
        done
    } 2>/dev/null | tee -a "$LOG" "$MAIN" 2>/dev/null || true
}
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
launcher_pid() {
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        [ "$(cat "$p/comm" 2>/dev/null || true)" = launcher ] && { echo "${p#/proc/}"; return 0; }
    done
    echo 1
}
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
LAUNCHER_PID=$(launcher_pid)
note "=== after-activation watcher start pid=$$ uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null) launcher_pid=$LAUNCHER_PID ==="
marker=/data/local/tmp/dsu-account-activated
i=0
while [ "$i" -lt 600 ]; do
    [ -f "$marker" ] && break
    i=$((i+1)); sleep 1
done
if [ ! -f "$marker" ]; then
    note "=== watcher: activation marker not seen in 600s ==="
    exit 0
fi
note "=== watcher: activation marker seen after ${i}s ==="
# Wait for the main script to either finish its post-activation block or start
# its own fallback.
j=0
while [ "$j" -lt 45 ]; do
    [ -f /data/local/tmp/desktop_post_activation_done ] && {
        note "=== watcher: main script completed its post-activation block; nothing to do ==="
        exit 0
    }
    [ -f /data/local/tmp/desktop_fallback_started ] && break
    j=$((j+1)); sleep 1
done
if [ -f /data/local/tmp/desktop_post_activation_done ]; then
    note "=== watcher: main script completed after ${j}s; nothing to do ==="
    exit 0
fi
if [ -f /data/local/tmp/desktop_fallback_started ]; then
    note "=== watcher: main script started its fallback after ${j}s; waiting for completion ==="
    k=0
    while [ "$k" -lt 120 ]; do
        [ -f /data/local/tmp/desktop_post_activation_done ] && {
            note "=== watcher: main script completed its fallback; nothing to do ==="
            exit 0
        }
        k=$((k+1)); sleep 1
    done
    note "=== watcher: main script fallback did not complete in 120s; taking over ==="
else
    note "=== watcher: main script did not reach its post-activation fallback in ${j}s; taking over ==="
fi
note "=== watcher: procs=$(sceneboard_procs) ==="
if [ "$(sceneboard_procs)" = none ]; then
    run_aa -a com.ohos.sceneboard.MainAbility -b com.ohos.sceneboard -u 100
    k=0
    while [ "$k" -lt 20 ]; do
        [ "$(sceneboard_procs)" = none ] || break
        k=$((k+1)); sleep 1
    done
    note "=== watcher: after explicit aa start waited=${k}s procs=$(sceneboard_procs) ==="
fi
if [ "$(sceneboard_procs)" = none ]; then
    run_aa -A action.system.home -e entity.system.home -u 100
    k=0
    while [ "$k" -lt 20 ]; do
        [ "$(sceneboard_procs)" = none ] || break
        k=$((k+1)); sleep 1
    done
    note "=== watcher: after implicit home aa start waited=${k}s procs=$(sceneboard_procs) ==="
fi
ASP=$(appspawn_pid)
note "=== watcher: appspawn_pid=$ASP ==="
# b362: the AppSpawn child logs under its own pid, so b361's -P filter could
# never show the SetAppAccessToken / sandbox failure.  Filter by tag instead.
timeout 20 /system/bin/hilog -x -T APPSPAWN 2>/dev/null \
    | grep -aE "spawn|Spawn|sceneboard|sandbox|fail|error|token|uid|bundle|SetAppAccessToken|hook" \
    | tail -n 100 | tee -a "$LOG" "$MAIN" 2>/dev/null || true
{
    echo "=== watcher: op13compat events ==="
    tail -n 15 /metadata/gsi/dsu/op13compat/events.log 2>/dev/null || true
    echo "=== watcher: app identities ==="
    ls -l /metadata/gsi/dsu/op13compat/app-identities 2>/dev/null | tail -n 10 || true
} >> "$LOG" 2>/dev/null || true
{
    echo "=== watcher: op13compat events ==="
    tail -n 15 /metadata/gsi/dsu/op13compat/events.log 2>/dev/null || true
    echo "=== watcher: app identities ==="
    ls -l /metadata/gsi/dsu/op13compat/app-identities 2>/dev/null | tail -n 10 || true
} >> "$MAIN" 2>/dev/null || true
ps -A -o PID,NAME,ARGS 2>/dev/null | grep -E "sceneboard|appspawn|foundation" \
    | head -20 | tee -a "$LOG" "$MAIN" 2>/dev/null || true
{
    echo "=== watcher: app crash log ==="
    if [ -f /data/local/tmp/kpad-crash/app.log ]; then
        tail -n 200 /data/local/tmp/kpad-crash/app.log 2>/dev/null || true
    else
        echo "=== watcher: app crash log none ==="
    fi
} >> "$MAIN" 2>/dev/null || true
# b371: preserve the SA/DataShare/composer evidence even when the main script
# never reaches its own final diagnostics.  Snapshot at takeover, every 30 s,
# and once more when the main script completes (or after 300 s).
snapshot "takeover"
k=0
while [ "$k" -lt 300 ]; do
    [ -f /data/local/tmp/desktop_post_activation_done ] && break
    [ $((k % 30)) -eq 0 ] && snapshot "t+${k}s"
    k=$((k+1)); sleep 1
done
snapshot "final"
note "=== after-activation watcher done ==="
exit 0
