#!/system/bin/sh
# b373: boot-time hilog capture for SA 1301 / distributeddata.
#
# b371 kept a full hilog stream plus tag streams and one "hilog -P" stream per
# distributeddata/huks_service pid.  b372 proved two defects in that collector:
#
#   1) the SAMGR tag stream was flooded by the DHDM client's
#      "NF SA:4607/4802" polling (every ~100 ms).  The 1 MiB mirror cap cut it
#      at t=74 s, before SA 1301 published at t=186 s, so the SAMGR evidence
#      for the publish/after-open phase was missing.  SAMGR is now filtered to
#      SA 1301 / device_manager / RefCountCollect / DeadSA lifecycle lines.
#   2) a "hilog -P <pid>" stream was kept for the pid even after that process
#      exited.  pid 12828 (distributeddata) exited at t=227 s; at t=647 s the
#      installer's short-lived "kpad_sa_keepalive --load 1301" helper happened
#      to reuse pid 12828, and its normal 16 ms teardown (IPCObjectProxy
#      "*.accessToken" = SAMGR's interface token) was collected into the old
#      file.  That made a helper exit look like a keepalive crash.  Per-pid
#      streams now key on (pid, process start time) and are stopped as soon as
#      /proc/<pid>/stat's starttime or comm no longer matches.
#
# Outputs (fixed names, mirrored by paramd):
#   hilog-boot-all.log              full hilog stream
#   hilog-boot-samgr.log            filtered SAMGR (SA 1301 / 4802 / unload)
#   hilog-boot-safwk.log            SAFWK (Start-SA / Publish / OnStart finished)
#   hilog-boot-kvdataservice.log    KvStoreDataService
#   hilog-boot-kvmetamanager.log    KvStoreMetaManager
#   hilog-boot-cryptomanager.log    CryptoManager
#   hilog-boot-huks.log             HUKS client/server
#   hilog-boot-xcollie.log          XCollie (AfterOpen / process exit)
#   hilog-boot-installd.log         BMSInstalld tag (install path, SA 511)
#   hilog-boot-amsconnect.log       AMS tag, filtered to extension-connect lines
#   hilog-boot-serviceext.log       ServiceExt tag (AMS-side ConnectAbility/StartExt)
#   hilog-boot-saclient.log         SA_CLIENT tag, filtered to SA:180
#   hilog-distributeddata-all.log   merged per-pid distributeddata streams
#   hilog-huks_service-all.log      merged per-pid huks_service streams
#   hilog-installs-all.log          merged per-pid installs (SA 511) streams
#   hilog-el5_filekey_manager-all.log merged per-pid SA 8250 streams (legacy
#                                      name; the kernel comm is truncated, see below)
#   hilog-el5_filekey_man-all.log   same stream under the real 15-char comm
#   hilog-<name>-<pid>-<start>.log  per-pid stream named by process identity
#   kpad-boot-pids.log              pid start/exit lifecycle with starttime
#
# Every stream is bounded to 1500 s and restarted for 2 s after an early hilog
# exit (hilogd recovery).
D=/data/harmony-logs
T=/data/local/tmp/bootlogs
PIDLOG=$D/kpad-boot-pids.log
proc_start() {
    # b378: the DSU image has no awk (proc_start returned empty, so no per-pid
    # stream ever started: b377 produced only the collector start/exit lines).
    # cut is already used by this script and the target comms contain no spaces.
    cut -d' ' -f22 "/proc/$1/stat" 2>/dev/null
}
proc_comm() {
    cat "/proc/$1/comm" 2>/dev/null
}

# Runs one per-pid stream.  Its process group is killed by the main loop when
# the watched identity is gone; the identity is rechecked between retries too.
if [ "${1:-}" = "--stream-pid" ]; then
    name="$2"
    pid="$3"
    st="$4"
    out="$D/hilog-$name-$pid-$st.log"
    all="$D/hilog-$name-all.log"
    echo "# stream start name=$name pid=$pid starttime=$st uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null)" >> "$all"
    end=$(( $(date +%s 2>/dev/null || echo 0) + 1500 ))
    [ "$end" -le 1500 ] && end=1500
    while :; do
        now=$(date +%s 2>/dev/null || echo 0)
        [ "$now" -ge "$end" ] && break
        [ "$(proc_comm "$pid")" = "$name" ] || break
        [ "$(proc_start "$pid")" = "$st" ] || break
        left=$((end - now))
        [ "$left" -gt 1500 ] && left=1500
        /system/bin/timeout "$left" /system/bin/hilog -P "$pid" -v epoch 2>&1 \
            | tee -a "$out" "$all"
        [ "$(proc_comm "$pid")" = "$name" ] || break
        [ "$(proc_start "$pid")" = "$st" ] || break
        sleep 2
    done
    echo "# stream stop name=$name pid=$pid starttime=$st uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null)" >> "$all"
    exit 0
fi

mkdir -p "$D" 2>/dev/null || true
rm -f "$T".* 2>/dev/null || true
: > "$D/hilog-boot-all.log"
for name in samgr safwk kvdataservice kvmetamanager cryptomanager huks xcollie installd \
            amsconnect serviceext saclient bmsquery appkit; do
    : > "$D/hilog-boot-$name.log"
done
: > "$D/hilog-distributeddata-all.log"
: > "$D/hilog-huks_service-all.log"
: > "$D/hilog-installs-all.log"
: > "$D/hilog-el5_filekey_manager-all.log"
: > "$D/hilog-el5_filekey_man-all.log"
: > "$PIDLOG"
echo "uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null) collector start" >> "$PIDLOG"

# hilogd may not have bound its socket yet when paramd starts.
n=0
while [ "$n" -lt 60 ] && [ ! -S /dev/unix/socket/hilogInput ]; do
    n=$((n+1))
    sleep 1
done

stream_tag() {
    tag="$1"
    out="$2"
    filter="$3"
    (
        end=$(( $(date +%s 2>/dev/null || echo 0) + 1500 ))
        [ "$end" -le 1500 ] && end=1500
        while :; do
            now=$(date +%s 2>/dev/null || echo 0)
            [ "$now" -ge "$end" ] && break
            left=$((end - now))
            [ "$left" -gt 1500 ] && left=1500
            if [ -n "$filter" ]; then
                /system/bin/timeout "$left" /system/bin/hilog -T "$tag" -v epoch 2>&1 \
                    | grep -E "$filter" >> "$out"
            elif [ -n "$tag" ]; then
                /system/bin/timeout "$left" /system/bin/hilog -T "$tag" -v epoch >> "$out" 2>&1
            else
                /system/bin/timeout "$left" /system/bin/hilog -v epoch >> "$out" 2>&1
            fi
            sleep 2
        done
    ) &
}

stream_pid_start() {
    name="$1"
    pid="$2"
    st="$3"
    [ -f "$T.seen.$name.$pid.$st" ] && return
    : > "$T.seen.$name.$pid.$st"
    /system/bin/setsid /system/bin/sh /system/bin/kpad_boot_logs.sh --stream-pid "$name" "$pid" "$st" &
    cpid=$!
    echo "$name $pid $st $cpid" > "$T.stream.$name.$pid.$st"
    echo "uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null) start name=$name pid=$pid starttime=$st collector=$cpid" >> "$PIDLOG"
}

monitor_streams() {
    for f in "$T".stream.*; do
        [ -f "$f" ] || continue
        read -r n p s c < "$f" || continue
        cur=$(proc_start "$p")
        comm=$(proc_comm "$p")
        if [ "$cur" != "$s" ] || [ "$comm" != "$n" ]; then
            # The collector runs under setsid, so -c is its process group.
            kill -TERM -"$c" 2>/dev/null || kill -TERM "$c" 2>/dev/null || true
            echo "uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null) exit name=$n pid=$p starttime=$s collector=$c comm=${comm:-gone} starttime_now=${cur:-gone}" >> "$PIDLOG"
            rm -f "$f"
        fi
    done
}

SAMGR_FILTER='(SA:1301|AddProc:distributeddata|Start dynamic proc:distributeddata|CleanCallback clean process:distributeddata|process:distributeddata not exist|AddProc:device_manager|Start dynamic proc:device_manager|CleanCallback clean process:device_manager|process:device_manager not exist|DoLoadSA:4802|Scheduler SA:4802|RefCountCollect|unreferenced|DeadSA|Publish SA:1301|Start OnStart-SA:1301|NotifyAddSA:1301|SubscribeSA:1301|Publish SA:511|Start OnStart-SA:511|SubscribeSA:511|AddProc:installs|Publish SA:8250|Start OnStart-SA:8250|SubscribeSA:8250|AddProc:el5_filekey_manager)'
XCOLLIE_FILTER='(AfterOpen|Process is going to exit|Remove XCollieTask)'
# b380: SceneBoard's ThemeServiceAbility is only ever killed while its main
# thread sits in Settings::QueryValue -> DataShareHelper::CreateServiceHelper.
# The 30 s cost is created inside SA 1301 by the silent-proxy path
# (QueryMetaData -> DeviceManagerAdapter::GetLocalDevice -> dmkit ->
# device_manager 4802 -> SoftBus, which is absent here) and then by the
# fallback extension connect to com.ohos.settingsdata.  Stream those tags so
# the next boot shows which of the two the request actually waits on.
DHDM_FILTER='(GetLocalDeviceInfo|SendRequest|dmInterface|InitDeviceManager|DFX_BlockMonitor|GetTrustedDeviceList|GetUuidByNetworkId|GetUdidByNetworkId)'
DM_FILTER='(GetLocalDeviceInfo|ConnectExtension|Softbus|softbus|DM_ERR|InitDeviceManager)'
# b381: b380 showed ConnectExtension ret:-1 but only the ExtensionAbilityManager
# line survived the copy.  The branch proof lives in AppConnectManager
# (hilog-boot-appconnect.log) and, if ConnectAbilityCommon itself failed, in
# AMS/ServiceExt; if ConnectSA failed, in SA_CLIENT's "GetSaWrap SA:180 not
# start".  Keep all three small enough to survive a late-boot copy.
# b382: also include the SceneBoard crash-reboot reason and the
# supportSCBCrashReboot decision; the b381 boot hit "SceneBoard exits Ntimes
# in 240000ms" -> ohos.startup.powerctrl=reboot,panic -> init stop, which is
# what removed SA 180 and made bm install -u 100 hang.
AMS_CONNECT_FILTER='(settingsdata|SettingsData|DataExtAbility|ConnectExtension|ConnectAbilityCommon|Connect ability|extension ability|ExtensionAbility|GetValidUserId|GetCallerUserId|SceneBoard exits|supportSCBCrashReboot|IsSupportSCBCrashReboot|powerctrl)'

stream_tag "" "$D/hilog-boot-all.log" ""
stream_tag SAMGR "$D/hilog-boot-samgr.log" "$SAMGR_FILTER"
stream_tag SAFWK "$D/hilog-boot-safwk.log" ""
stream_tag KvStoreDataService "$D/hilog-boot-kvdataservice.log" ""
stream_tag KvStoreMetaManager "$D/hilog-boot-kvmetamanager.log" ""
stream_tag CryptoManager "$D/hilog-boot-cryptomanager.log" ""
stream_tag HUKS "$D/hilog-boot-huks.log" ""
stream_tag XCollie "$D/hilog-boot-xcollie.log" "$XCOLLIE_FILTER"
stream_tag BMSInstalld "$D/hilog-boot-installd.log" ""
# b380: Settings/DataShare/DAE evidence (see the comment above).
stream_tag DataShareServiceImpl "$D/hilog-boot-datashare.log" ""
stream_tag DataShareDbConfig "$D/hilog-boot-datasharedb.log" ""
stream_tag DataProviderConfig "$D/hilog-boot-dataprovider.log" ""
stream_tag AppConnectManager "$D/hilog-boot-appconnect.log" ""
stream_tag ExtensionAbilityManager "$D/hilog-boot-extconnect.log" ""
stream_tag DHDM "$D/hilog-boot-dhdm.log" "$DHDM_FILTER"
stream_tag device_manager "$D/hilog-boot-devicemanager.log" "$DM_FILTER"
# b381: AMS-side extension-connect branch evidence (see AMS_CONNECT_FILTER).
stream_tag AMS "$D/hilog-boot-amsconnect.log" "$AMS_CONNECT_FILTER"
stream_tag ServiceExt "$D/hilog-boot-serviceext.log" ""
stream_tag SA_CLIENT "$D/hilog-boot-saclient.log" '(SA:180|SA 180)'
# b382: BMSQuery proves whether the user-100 DATASHARE extension lookup is
# resolved through InnerBundleInfo::GetResponseUserId() to the user-0
# SettingsData entry (the OnePlus 13 reference's successful path).  b381 only
# captured the downstream ConnectSA failure, so this query evidence was missing.
stream_tag BMSQuery "$D/hilog-boot-bmsquery.log" \
    '(ExplicitQueryExtension|QueryExtensionAbilityInfoByUri|GetExtensionAbilityInfo|GetResponseUserId|settingsdata|SettingsData)'
# b394: AppKit logs the JS error that kills a process ("JS_ERROR, ... msg=...
# isUncatchable", then "message: %s" / "stack: %s").  b393's SceneBoard storm
# was only visible as reason=Js Error in AppMS; the AppKit stream keeps the
# message/stack for the next boot.  Also catch the hwstartupguide OOBE loop.
stream_tag AppKit "$D/hilog-boot-appkit.log" ''

i=0
while [ "$i" -lt 1500 ]; do
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        # b378: this loop runs every second for 1500 iterations.  A `cat`
        # here forked twice per /proc entry; b377's loop took 2695 s to finish
        # its 1500 iterations (instead of ~1500 s), i.e. the collector itself
        # was a CPU hog during the very boot it was meant to observe.  The
        # shell's read builtin opens the file without a fork.
        n=
        IFS= read -r n < "$p/comm" 2>/dev/null || continue
        case "$n" in
            # b378: TASK_COMM_LEN is 16, so el5_filekey_manager (19 chars)
            # appears as el5_filekey_man in /proc/<pid>/comm.  Match the
            # truncated form; otherwise SA 8250's per-pid evidence is never
            # collected even when the service does start.
            distributeddata|huks_service|installs|el5_filekey_man|el5_filekey_man*)
                pid=${p#/proc/}
                st=$(proc_start "$pid")
                [ -n "$st" ] || continue
                stream_pid_start "$n" "$pid" "$st"
                ;;
        esac
    done
    monitor_streams
    i=$((i+1))
    sleep 1
done
echo "uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null) collector exit" >> "$PIDLOG"
exit 0
