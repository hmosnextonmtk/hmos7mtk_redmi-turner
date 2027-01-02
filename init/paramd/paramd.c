/* Replacement parameter service for the K Pad HarmonyOS DSU port.
 *
 * init.ohos runs single-threaded here and never accepts on its parameter
 * socket, so every param write fails and samgr cannot publish its boot event,
 * which is what keeps foundation from ever reaching the SA manager.
 *
 * The server listens on two paths:
 *   - /dev/unix/socket/kpad_paramsv : where the patched client libraries dial
 *   - /dev/unix/socket/paramservice : the stock path, for anything unpatched
 *
 * Wire format (startup_init_lite):
 *   ParamMessage    { u32 type; u32 msgSize; u32 id; char key[96]; char data[]; }
 *   ParamMsgContent { u8 type; u8 rev; u16 contentSize; char content[]; }
 * The client reuses its send buffer for the reply and reads a u32 result at
 * offset sizeof(ParamMessage) == 108.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

/* Ported PJZ110 compatibility rules: service registry identity and the
 * 0x28000000|pid native-token generator, shared with libop13compat.so and
 * /system/bin/op13compat_registry instead of being duplicated here. */
#include "../op13compat/op13compat_ops.h"

#define KPAD_BUILD_ID "b425"
#define PATH_MAIN "/dev/unix/socket/kpad_paramsv"
#define PATH_ALT  "/dev/unix/socket/paramservice"
#define PATH_EVENT "/dev/unix/socket/kpad_evnt1"
#define PATH_EVENT_OLD "/dev/unix/socket/hisysevent"
#define STORE     "/dev/kpadparams.store"
/* This ROM's libbegetutil ParamMessage is {type, msgSize, id, key[100]}, so
 * the data area and ParamResponseMessage.result start at byte 112.  b346 (and
 * earlier) used key[96] / offset 108 from the older OpenHarmony layout; a
 * client with key[100] then read the result word from the zero-filled reply
 * tail (success by accident for SET) and rejected the echoed request type of
 * WAIT (1) as PARAM_CODE_INVALID_PARAM (100).  That made every
 * SystemWaitParameter() fail in render_service (bootevent.samgr.ready) and
 * aborted RSRenderService::Init. */
#define KEY_LEN 100
#define HDR_LEN 112
#define RECV_MAX 1024
#define MAX_FDS 4

enum { MSG_SET_PARAM, MSG_WAIT_PARAM, MSG_ADD_WATCHER, MSG_DEL_WATCHER, MSG_NOTIFY_PARAM };
enum { CT_PARAM_NAME, CT_PARAM_VALUE, CT_PARAM_LABEL, CT_WAIT_TIMEOUT, CT_NAME_VALUE };

static int kfd = -1;

static long mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

/* /dev/kmsg writes are rate limited, so every line also lands in a file that
 * collect_dev_logs mirrors to /metadata for reading from Android.
 *
 * b353-data-logs: /dev is a tmpfs whose default size is half of RAM, but this
 * guest historically accumulated renderer/HDF/hilog dumps there.  The big
 * files moved to /data/harmony-logs; /dev/paramd.log stays as a small,
 * always-available file.  Its writes are now checked (a stdio fprintf would
 * silently return ENOSPC and make the whole log stop mid-boot): on
 * ENOSPC/EIO/EROFS the line is retried in /data/paramd.log and a diagnostic
 * line records the switch.  The file is truncated at 256 KiB, with the tail
 * appended to /data/harmony-logs/paramd.log.tail, so /dev cannot grow
 * without bound even if /data becomes unavailable. */
#define KPAD_LOG_DIR "/data/harmony-logs"
#define KLOG_DEV "/dev/paramd.log"
#define KLOG_DATA "/data/paramd.log"
#define KLOG_ROTATE_BYTES (256 * 1024)
#define KLOG_ROTATE_KEEP (192 * 1024)
#define KLOG_TAIL KPAD_LOG_DIR "/paramd.log.tail"

static int klog_fd = -2;          /* -2: not opened, -1: failed, >=0: file */
static int klog_on_data;
static int klog_switch_noted;

static int klog_open_path(const char *path)
{
    return open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
}

static void klog_ensure_open(void)
{
    if (klog_fd >= 0)
        return;
    if (!klog_on_data) {
        klog_fd = klog_open_path(KLOG_DEV);
        if (klog_fd >= 0)
            return;
    }
    klog_fd = klog_open_path(KLOG_DATA);
    if (klog_fd >= 0)
        klog_on_data = 1;
}

static const char *klog_active_path(void)
{
    klog_ensure_open();
    return klog_on_data ? KLOG_DATA : KLOG_DEV;
}

static void klog_kmsg_raw(const char *fmt, ...)
{
    char buf[460];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if (kfd < 0)
        kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kfd >= 0 && write(kfd, buf, (size_t)n) < 0) { }
}

static void klog_switch_to_data(int err)
{
    if (klog_fd >= 0)
        close(klog_fd);
    klog_fd = -1;
    klog_on_data = 1;
    klog_fd = klog_open_path(KLOG_DATA);
    if (!klog_switch_noted) {
        klog_switch_noted = 1;
        char note[320];
        int n = snprintf(note, sizeof note,
                         "kpad-paramd: t=%ld klog: %s write failed errno=%d; "
                         "switching to %s\n", mono_sec(), KLOG_DEV, err, KLOG_DATA);
        if (klog_fd >= 0 && n > 0 && write(klog_fd, note, (size_t)n) < 0) { }
        klog_kmsg_raw("%s", n > 0 ? note : "");
    }
    if (klog_fd < 0)
        klog_fd = -2;          /* try again on the next call */
}

static void klog(const char *fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    char line[460];
    int n = snprintf(line, sizeof line, "kpad-paramd: t=%ld %s\n", mono_sec(), buf);
    if (n <= 0)
        return;
    klog_kmsg_raw("%s", line);

    klog_ensure_open();
    if (klog_fd < 0)
        return;
    ssize_t w = write(klog_fd, line, (size_t)n);
    if (w == n)
        return;
    int e = w < 0 ? errno : ENOSPC;
    if (!klog_on_data) {
        klog_switch_to_data(e);
        if (klog_fd >= 0 && write(klog_fd, line, (size_t)n) != n)
            klog_fd = -2;
    } else {
        close(klog_fd);
        klog_fd = -2;          /* reopen next time, never stop logging silently */
    }
}

/* b377: never let the kernel suspend while the DSU boots and installs.
 * HarmonyOS powermgr suspends through /sys/power/wakeup_count + /sys/power/state
 * (powermgr.cfg chmods wakeup_count to 0664).  A name held in
 * /sys/power/wake_lock is an active kernel wakeup_source: it makes the
 * wakeup_count read block and a direct suspend abort with "wakeup pending".
 * PID 1's dsu_init_kpad writes "kpad_boot" before init.ohos starts; paramd
 * re-writes and verifies the same name every second (the kernel coalesces by
 * name, so re-writing is idempotent) and reports the active list every 10 s.
 * The display is dead and there is no input, so this is the only way the
 * device can stay awake for the whole boot/install. */
#define KPAD_WAKE_LOCK_NAME "kpad_boot"
#define WAKE_LOCK_PERIOD_SEC 1
#define WAKE_LOCK_LOG_SEC 10

static long wake_lock_next_tick;
static long wake_lock_next_log;
static int wake_lock_writes;
static int wake_lock_ok = -1;         /* 1 = held, 0 = interface unusable */
static int wake_lock_err;
static int wake_lock_err_logged = -999;
static int wake_lock_warned_listed;

static int wake_read_path(const char *path, char *out, size_t cap)
{
    if (!cap)
        return -EINVAL;
    out[0] = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    ssize_t n = read(fd, out, cap - 1);
    int e = errno;
    close(fd);
    if (n < 0) {
        out[0] = 0;
        return -e;
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = 0;
    return 0;
}

static int wake_name_listed(const char *list, const char *name)
{
    size_t nl = strlen(name);
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        const char *q = p;
        while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r')
            q++;
        if ((size_t)(q - p) == nl && !memcmp(p, name, nl))
            return 1;
        p = q;
    }
    return 0;
}

/* 0 = name accepted, -1 = failed (wake_lock_err holds the errno). */
static int wake_lock_write(void)
{
    static const char line[] = KPAD_WAKE_LOCK_NAME "\n";
    int fd = open("/sys/power/wake_lock", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        wake_lock_err = errno;
        return -1;
    }
    ssize_t n = write(fd, line, sizeof line - 1);
    wake_lock_err = n < 0 ? errno
                          : (n == (ssize_t)(sizeof line - 1) ? 0 : ENOSPC);
    close(fd);
    if (wake_lock_err)
        return -1;
    wake_lock_writes++;
    return 0;
}

static const char *wake_autosleep(char *buf, size_t cap)
{
    return wake_read_path("/sys/power/autosleep", buf, cap) == 0 ? buf : "absent";
}

static void wake_lock_tick(long now)
{
    if (!wake_lock_next_tick)
        wake_lock_next_tick = now;
    if (now >= wake_lock_next_tick) {
        wake_lock_next_tick = now + WAKE_LOCK_PERIOD_SEC;
        int rc = wake_lock_write();
        char active[512] = "", as[32] = "";
        int ra = wake_read_path("/sys/power/wake_lock", active, sizeof active);
        int listed = ra == 0 && wake_name_listed(active, KPAD_WAKE_LOCK_NAME);
        if (rc == 0) {
            if (wake_lock_ok != 1) {
                char states[96] = "";
                wake_read_path("/sys/power/state", states, sizeof states);
                klog("wake_lock: acquired name=%s listed=%d active=[%s] writes=%d "
                     "autosleep=%s states=[%s]",
                     KPAD_WAKE_LOCK_NAME, listed, ra == 0 ? active : "?",
                     wake_lock_writes, wake_autosleep(as, sizeof as), states);
                wake_lock_ok = 1;
                wake_lock_err_logged = 0;
                wake_lock_warned_listed = 0;
            } else if (!listed && !wake_lock_warned_listed) {
                klog("wake_lock: warning name=%s write ok but not in active=[%s]",
                     KPAD_WAKE_LOCK_NAME, ra == 0 ? active : "?");
                wake_lock_warned_listed = 1;
            }
            if (listed)
                wake_lock_warned_listed = 0;
        } else if (wake_lock_err_logged != wake_lock_err) {
            klog("wake_lock: write name=%s errno=%d (%s) path=/sys/power/wake_lock; "
                 "wake lock NOT held, suspend stays possible",
                 KPAD_WAKE_LOCK_NAME, wake_lock_err, strerror(wake_lock_err));
            wake_lock_err_logged = wake_lock_err;
            wake_lock_ok = 0;
        }
    }
    if (!wake_lock_next_log)
        wake_lock_next_log = now + WAKE_LOCK_LOG_SEC;
    if (now >= wake_lock_next_log) {
        wake_lock_next_log = now + WAKE_LOCK_LOG_SEC;
        char active[512] = "", as[32] = "";
        int ra = wake_read_path("/sys/power/wake_lock", active, sizeof active);
        klog("wake_lock: hold name=%s state=%s listed=%d writes=%d active=[%s] autosleep=%s",
             KPAD_WAKE_LOCK_NAME, wake_lock_ok == 1 ? "held" :
             (wake_lock_ok == 0 ? "NOT_HELD" : "probe"),
             ra == 0 && wake_name_listed(active, KPAD_WAKE_LOCK_NAME),
             wake_lock_writes, ra == 0 ? active : "?", wake_autosleep(as, sizeof as));
    }
}


/* b378: cross-boot death heartbeat.  dsu_init_kpad builds the header before
 * it resets the log directory; paramd appends one line every 10 s so the next
 * boot can tell a stopped log mirror from a stopped system.  The file itself
 * is bounded (64 KiB) and rewritten with the same header on rotation. */
#define CAUSE_PATH "/metadata/gsi/dsu/last-boot-cause.txt"
#define CAUSE_MARKER "# ---- heartbeats ----\n"
#define CAUSE_MAX (64 * 1024)
#define CAUSE_PERIOD_SEC 10
#define CAUSE_KMSG "/metadata/gsi/dsu/harmony-kmsg.txt"

static int cause_fd = -1;
static char cause_header[12288];
static size_t cause_header_len;
static char cause_last_line[1024];
static char cause_boot[9] = "?";
static long cause_next;
static int cause_err_logged;

static ssize_t cause_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n <= 0) return n;
        off += (size_t)n;
    }
    return (ssize_t)off;
}

static void cause_set_boot_id(void) {
    char id[64] = "";
    if (wake_read_path("/proc/sys/kernel/random/boot_id", id, sizeof id) == 0) {
        memcpy(cause_boot, id, 8);
        cause_boot[8] = 0;
    }
}

static void cause_init(void) {
    if (cause_fd >= 0) return;
    cause_set_boot_id();
    int fd = open(CAUSE_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (cause_err_logged != errno) {
            cause_err_logged = errno;
            klog("last-boot-cause: open failed errno=%d (%s)", errno, strerror(errno));
        }
        return;
    }
    (void)fchmod(fd, 0644);
    char *buf = malloc(CAUSE_MAX + 1);
    if (!buf) { close(fd); return; }
    ssize_t n = 0;
    off_t off = 0;
    while (off < CAUSE_MAX) {
        ssize_t r = read(fd, buf + off, CAUSE_MAX - (size_t)off);
        if (r <= 0) break;
        off += r;
    }
    n = off;
    buf[n] = 0;
    const char *marker = strstr(buf, CAUSE_MARKER);
    if (marker) {
        size_t hl = (size_t)(marker - buf) + strlen(CAUSE_MARKER);
        if (hl > sizeof cause_header) hl = sizeof cause_header;
        memcpy(cause_header, buf, hl);
        cause_header_len = hl;
    } else {
        /* init could not write its summary (space/inode); keep a usable header
         * rather than letting the heartbeat file grow without a boot id. */
        int hn = snprintf(cause_header, sizeof cause_header,
                          "# kpad last-boot-cause v1 (paramd fallback)\n"
                          "# this boot id=%s\n"
                          "# ---- heartbeats ----\n", cause_boot);
        if (hn < 0) hn = 0;
        if ((size_t)hn > sizeof cause_header) hn = (int)sizeof cause_header;
        cause_header_len = (size_t)hn;
        if (ftruncate(fd, 0) == 0) {
            (void)lseek(fd, 0, SEEK_SET);
            (void)cause_write_all(fd, cause_header, cause_header_len);
            (void)fsync(fd);
        }
    }
    /* Remember the last heartbeat so a rotation keeps one anchor line. */
    cause_last_line[0] = 0;
    const char *p = buf, *last = NULL;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len >= 2 && p[0] == 't' && p[1] == '=') { last = p; }
        if (!e) break;
        p = e + 1;
    }
    if (last) {
        const char *e = strchr(last, '\n');
        size_t len = e ? (size_t)(e - last) : strlen(last);
        if (len >= sizeof cause_last_line) len = sizeof cause_last_line - 1;
        memcpy(cause_last_line, last, len);
        cause_last_line[len] = 0;
    }
    free(buf);
    if (lseek(fd, 0, SEEK_END) < 0) {
        close(fd);
        return;
    }
    cause_fd = fd;
}

/* Read the newest non-empty line of the small kernel mirror.  The mirror is
 * a segment ring; its end is always the most recent kernel output. */
static void cause_kmsg_tail(char *out, size_t outsz) {
    if (!outsz) return;
    out[0] = 0;
    int fd = open(CAUSE_KMSG, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) { close(fd); return; }
    off_t start = end > 1024 ? end - 1024 : 0;
    if (lseek(fd, start, SEEK_SET) != start) { close(fd); return; }
    char buf[1025];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    const char *last = NULL;
    const char *p = buf;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len) last = p;
        if (!e) break;
        p = e + 1;
    }
    if (!last) return;
    const char *e = strchr(last, '\n');
    size_t len = e ? (size_t)(e - last) : strlen(last);
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < outsz; i++) {
        unsigned char c = (unsigned char)last[i];
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        else if (c < 0x20 || c > 0x7e) c = '.';
        out[j++] = (char)c;
    }
    out[j] = 0;
    while (j && out[j - 1] == ' ') out[--j] = 0;
}

static void cause_append(const char *line, size_t len) {
    if (cause_fd < 0) return;
    struct stat st;
    if (fstat(cause_fd, &st) == 0 &&
            st.st_size + (off_t)len + 1 > CAUSE_MAX) {
        if (ftruncate(cause_fd, 0) != 0) {
            if (cause_err_logged != errno) {
                cause_err_logged = errno;
                klog("last-boot-cause: rotate failed errno=%d", errno);
            }
            return;
        }
        (void)lseek(cause_fd, 0, SEEK_SET);
        if (cause_header_len)
            (void)cause_write_all(cause_fd, cause_header, cause_header_len);
        if (cause_last_line[0]) {
            (void)cause_write_all(cause_fd, cause_last_line, strlen(cause_last_line));
            (void)cause_write_all(cause_fd, "\n", 1);
        }
    }
    if (lseek(cause_fd, 0, SEEK_END) < 0) return;
    if (cause_write_all(cause_fd, line, len) != (ssize_t)len ||
            cause_write_all(cause_fd, "\n", 1) != 1) {
        if (cause_err_logged != errno) {
            cause_err_logged = errno;
            klog("last-boot-cause: append failed errno=%d (%s)", errno, strerror(errno));
        }
        return;
    }
    if (len >= sizeof cause_last_line) len = sizeof cause_last_line - 1;
    memcpy(cause_last_line, line, len);
    cause_last_line[len] = 0;
    (void)fdatasync(cause_fd);
}

static unsigned long long proc_uptime_sec(void) {
    char buf[64];
    int fd = open("/proc/uptime", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    unsigned long long v = 0;
    if (sscanf(buf, "%llu", &v) != 1) return 0;
    return v;
}

static void cause_tick(long now, int force) {
    if (!force) {
        if (!cause_next) cause_next = now + 2;
        if (now < cause_next) return;
    }
    cause_next = now + CAUSE_PERIOD_SEC;
    if (cause_fd < 0) cause_init();
    if (cause_fd < 0) return;

    char active[512] = "", kmsg[512] = "";
    int ra = wake_read_path("/sys/power/wake_lock", active, sizeof active);
    int listed = ra == 0 && wake_name_listed(active, KPAD_WAKE_LOCK_NAME);
    const char *wake = ra != 0 ? "unknown" : (listed ? "held" : "NOT_HELD");
    cause_kmsg_tail(kmsg, sizeof kmsg);
    unsigned long long free_kb = 0;
    struct statvfs sv;
    int have_free = statvfs("/metadata/gsi/dsu", &sv) == 0;
    if (have_free) free_kb = (unsigned long long)sv.f_bavail * sv.f_frsize / 1024;
    char line[1200];
    char freebuf[48];
    if (have_free) snprintf(freebuf, sizeof freebuf, "%lluKB", free_kb);
    else snprintf(freebuf, sizeof freebuf, "?");
    unsigned long long uptime = proc_uptime_sec();
    int n = snprintf(line, sizeof line,
                     "t=%ld uptime=%llu boot=%s wake=%s active=[%s] free=%s kmsg_tail=\"%s\"",
                     now, uptime, cause_boot, wake, ra == 0 ? active : "?", freebuf, kmsg);
    if (n <= 0) return;
    if ((size_t)n >= sizeof line) n = (int)sizeof line - 1;
    cause_append(line, (size_t)n);
}

/* Keep /dev/paramd.log below 256 KiB: copy the last 192 KiB to
 * /data/harmony-logs/paramd.log.tail, then truncate.  If the copy fails the
 * live file is left untouched (no evidence is discarded). */
static void klog_rotate_if_needed(long now)
{
    if (klog_fd < 0)
        return;
    struct stat st;
    if (fstat(klog_fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= KLOG_ROTATE_BYTES)
        return;
    long keep = KLOG_ROTATE_KEEP;
    if (keep > (long)st.st_size)
        keep = (long)st.st_size;
    char *buf = malloc((size_t)keep);
    if (!buf)
        return;
    if (lseek(klog_fd, st.st_size - keep, SEEK_SET) != st.st_size - keep) {
        free(buf);
        return;
    }
    ssize_t got = 0;
    while (got < keep) {
        ssize_t r = read(klog_fd, buf + got, (size_t)(keep - got));
        if (r <= 0)
            break;
        got += r;
    }
    if (got <= 0) {
        free(buf);
        return;
    }
    int hfd = open(KLOG_TAIL, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    int ok = 0;
    if (hfd >= 0) {
        char head[160];
        int hn = snprintf(head, sizeof head,
                          "\n==== paramd.log rotated at t=%ld: %ld bytes, saved %zd ====\n",
                          now, (long)st.st_size, got);
        long written = 0;
        if (hn > 0 && write(hfd, head, (size_t)hn) == hn)
            written = hn;
        ssize_t off = 0;
        while (written == hn && off < got) {
            ssize_t k = write(hfd, buf + off, (size_t)(got - off));
            if (k <= 0)
                break;
            off += k;
        }
        ok = off == got;
        close(hfd);
    }
    free(buf);
    if (!ok) {
        klog("klog: rotate failed errno=%d (log kept in place)", errno);
        return;
    }
    if (ftruncate(klog_fd, 0) == 0) {
        (void)lseek(klog_fd, 0, SEEK_END);
        klog("klog: rotated %ld bytes, tail saved to %s", (long)st.st_size, KLOG_TAIL);
    }
}

/* Big diagnostic logs live in the 12 GB DSU userdata, not in /dev (tmpfs).
 * The /dev path remains as a fallback for a boot where /data is not writable. */
static int open_log_file(const char *name, int truncate)
{
    char p[192];
    int flags = O_CREAT | O_WRONLY | (truncate ? O_TRUNC : O_APPEND) | O_CLOEXEC;
    snprintf(p, sizeof p, "%s/%s", KPAD_LOG_DIR, name);
    int fd = open(p, flags, 0666);
    if (fd < 0) {
        snprintf(p, sizeof p, "/dev/%s", name);
        fd = open(p, flags, 0666);
    }
    return fd;
}

/* Init mounts its own /dev; helpers forked before exec keep the bridge's older
 * mount namespace, where the same path lives on another filesystem. */
static void join_init_ns(void)
{
    int fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        klog("setns open failed errno=%d", errno);
        return;
    }
    if (setns(fd, CLONE_NEWNS) != 0)
        klog("setns failed errno=%d", errno);
    else
        klog("joined init mount namespace");
    close(fd);
}

/* Has this parameter been set through us yet? The store file is the record. */
static int param_is_set(const char *name)
{
    FILE *f = fopen(STORE, "r");
    if (!f)
        return 0;
    char line[512];
    size_t nlen = strlen(name);
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char *sp = strchr(line, ' ');
        if (!sp)
            continue;
        char *eq = strchr(sp + 1, '=');
        if (!eq)
            continue;
        if ((size_t)(eq - (sp + 1)) == nlen && strncmp(sp + 1, name, nlen) == 0) {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

/* Wait until the parameter really exists. Answering immediately made init
 * believe every boot event had already happened, so services such as
 * foundation were started before samgr was ready and gave up at once. */
static int wait_until_set(const char *name, int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        if (param_is_set(name)) {
            klog("wait %s satisfied after %dms", name, waited);
            return 1;
        }
        struct timespec ts = { 0, 5 * 1000 * 1000 };
        nanosleep(&ts, NULL);
        waited += 5;
    }
    klog("wait %s timed out after %dms", name, timeout_ms);
    return 0;
}

static void store_line(const char *name, const char *value)
{
    int fd = open(STORE, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    char line[512];
    int n = snprintf(line, sizeof line, "%ld %s=%s\n", mono_sec(), name, value);
    if (write(fd, line, (size_t)n) < 0) { }
    close(fd);
}

/* b418: last value of a parameter from the store ("none" if absent).  The
 * init bootevent list is driven by the parameter service: when all
 * bootevents of /system/etc/init.cfg are true, init itself sets
 * bootevent.boot.completed.  This port's param service is paramd, which never
 * ran that init side (b414: all ten events were true by t=420 yet
 * completed=0), so paramd now evaluates the same list and writes the final
 * parameter once every event is really true. */
static int param_value(const char *name, char *out, size_t n)
{
    FILE *f = fopen(STORE, "r");
    int found = 0;
    if (out && n) out[0] = 0;
    if (!f)
        return 0;
    char line[512];
    size_t nlen = strlen(name);
    while (fgets(line, sizeof line, f)) {
        char *sp = strchr(line, ' ');
        if (!sp) continue;
        char *eq = strchr(sp + 1, '=');
        if (!eq) continue;
        if ((size_t)(eq - (sp + 1)) == nlen && strncmp(sp + 1, name, nlen) == 0) {
            if (out && n) snprintf(out, n, "%s", eq + 1);
            if (out && n) { char *nl = strchr(out, '\n'); if (nl) *nl = 0; }
            found = 1;
        }
    }
    fclose(f);
    return found;
}

static int param_true(const char *name)
{
    char v[64];
    if (!param_value(name, v, sizeof v))
        return 0;
    return strcmp(v, "true") == 0 || strcmp(v, "1") == 0;
}

static void bootevent_complete_check(void)
{
    static const char *const ev[] = {
        "bootevent.hdf_devmgr.ready", "bootevent.appspawn.started",
        "bootevent.renderservice.ready", "bootevent.bms.main.bundles.ready",
        "bootevent.appfwk.ready", "bootevent.account.ready",
        "bootevent.wms.ready", "bootevent.lockscreen.ready",
        "bootevent.launcher.ready", "bootevent.bootanimation.ready",
    };
    if (param_true("bootevent.boot.completed"))
        return;
    for (unsigned i = 0; i < sizeof ev / sizeof ev[0]; i++)
        if (!param_true(ev[i]))
            return;
    store_line("bootevent.boot.completed", "true");
    klog("bootevent: all %u init.cfg bootevents true -> set bootevent.boot.completed=true (b418)",
         (unsigned)(sizeof ev / sizeof ev[0]));
}

/* b418: parameter change notifications.  Clients register SystemWatchParameter
 * watchers with MSG_ADD_WATCHER; the stock param service sends MSG_NOTIFY_PARAM
 * when a matching parameter changes (init uses those messages for its
 * "param:..." jobs such as param:bootevent.boot.completed=true).  The b414
 * port only acknowledged the registration and never notified, so every such
 * job stayed dormant.  Each watcher connection now polls the store and pushes
 * a notify when a matching name's value changes (plus the current values when
 * the watcher is added, like init's SendLocalChange). */
struct kparam_watch { char prefix[KEY_LEN + 1]; uint32_t id; };
#define MAX_WATCH 64
struct kparam_pv { char name[KEY_LEN + 1]; char val[160]; };
#define MAX_PV 256

static int watch_match(const char *prefix, const char *name)
{
    size_t pl = strlen(prefix);
    if (pl == 0)
        return 1;
    if (prefix[pl - 1] == '*' || prefix[pl - 1] == '.')
        return strncmp(name, prefix, pl - 1) == 0;
    return strcmp(name, prefix) == 0;
}

static int send_notify(int fd, uint32_t id, const char *name, const char *value)
{
    unsigned char out[256];
    size_t vlen = strlen(value) + 1;
    if (vlen > 150)
        vlen = 150;
    uint32_t alen = (uint32_t)((vlen + 3u) & ~3u);
    uint32_t msglen = (uint32_t)HDR_LEN + 4u + alen;
    if (msglen > sizeof out)
        return -1;
    memset(out, 0, sizeof out);
    uint32_t type = MSG_NOTIFY_PARAM;
    memcpy(out, &type, 4);
    memcpy(out + 4, &msglen, 4);
    memcpy(out + 8, &id, 4);
    snprintf((char *)out + 12, KEY_LEN, "%s", name);
    unsigned char *c = out + HDR_LEN;
    c[0] = CT_PARAM_VALUE;
    c[1] = 0;
    uint16_t cs = (uint16_t)vlen;
    memcpy(c + 2, &cs, 2);
    memcpy(c + 4, value, vlen);
    return (int)send(fd, out, msglen, 0);
}

static int any_watch_matches(const struct kparam_watch *w, int nw, const char *name)
{
    for (int j = 0; j < nw; j++)
        if (watch_match(w[j].prefix, name))
            return 1;
    return 0;
}

static int send_to_watcher(int fd, int peer, struct kparam_watch *w, const char *name,
                           const char *value, int *sent)
{
    if (!watch_match(w->prefix, name))
        return 0;
    if (send_notify(fd, w->id, name, value) <= 0)
        return 0;
    (*sent)++;
    if (*sent <= 12)
        klog("watcher notify pid=%d id=%u %s=%s", peer, w->id, name, value);
    return 1;
}

/* b421: the stock param service never replays its history on ADD_WATCHER.
 * The watcher service already does the local-change delivery to its clients;
 * for a direct watcher (init) send the *current* value of each matching
 * parameter once.  The b418 poller replayed every historical line for every
 * watcher, which could run param: jobs with stale values.  `only_id` limits
 * the initial delivery to the watcher just registered on this connection. */
static void watchers_poll(int fd, int peer, struct kparam_watch *w, int nw,
                          struct kparam_pv *pv, int *npv, int initial, uint32_t only_id)
{
    if (nw <= 0)
        return;
    FILE *f = fopen(STORE, "r");
    if (!f)
        return;
    char line[512];
    int sent = 0;
    while (fgets(line, sizeof line, f)) {
        if (!initial && sent >= 128)
            break;
        char *sp = strchr(line, ' ');
        if (!sp)
            continue;
        char *eq = strchr(sp + 1, '=');
        if (!eq)
            continue;
        *eq = 0;
        const char *name = sp + 1;
        const char *val = eq + 1;
        char *nl = strchr((char *)val, '\n');
        if (nl)
            *nl = 0;
        if (!any_watch_matches(w, nw, name))
            continue;
        int idx = -1;
        for (int i = 0; i < *npv; i++)
            if (!strcmp(pv[i].name, name)) { idx = i; break; }
        int changed = 1;
        if (idx >= 0 && !strcmp(pv[idx].val, val))
            changed = 0;
        if (idx < 0 && *npv < MAX_PV) {
            idx = (*npv)++;
            snprintf(pv[idx].name, sizeof pv[idx].name, "%s", name);
            pv[idx].val[0] = 0;
        }
        if (idx < 0)
            continue;   /* pv table full: drop, never re-notify forever */
        if (!changed)
            continue;
        snprintf(pv[idx].val, sizeof pv[idx].val, "%s", val);
        if (initial)
            continue;   /* delivered once below, after the whole store is read */
        for (int j = 0; j < nw; j++)
            (void)send_to_watcher(fd, peer, &w[j], name, val, &sent);
    }
    fclose(f);
    if (!initial)
        return;
    for (int i = 0; i < *npv && sent < MAX_PV; i++) {
        for (int j = 0; j < nw; j++) {
            if (only_id != 0 && w[j].id != only_id)
                continue;
            if (!watch_match(w[j].prefix, pv[i].name))
                continue;
            (void)send_to_watcher(fd, peer, &w[j], pv[i].name, pv[i].val, &sent);
            if (only_id != 0)
                break;   /* one delivery per current value to the new watcher */
        }
    }
}

/* Reply exactly like the stock param service: a 112-byte ParamMessage header
 * followed by ParamResponseMessage.result, type set to the reply type the
 * client's ProcessRecvMsg accepts (MSG_SET_PARAM=0 / MSG_SAVE_PARAM=5, or
 * MSG_NOTIFY_PARAM=4 for a wait notification), not the request type.
 * ReadMessage() ignores anything <= sizeof(ParamMessage), so the reply is
 * always 116 bytes. */
static void reply(int fd, const unsigned char *req, uint32_t msg_size,
                  uint32_t reply_type, uint32_t result)
{
    static unsigned char out[RECV_MAX];
    uint32_t len = HDR_LEN + 4;
    memset(out, 0, len);
    memcpy(out, req, msg_size < HDR_LEN ? msg_size : HDR_LEN);
    memcpy(out, &reply_type, sizeof reply_type);
    memcpy(out + 4, &len, sizeof len);
    memcpy(out + HDR_LEN, &result, sizeof result);
    ssize_t w = send(fd, out, len, 0);
    if (w != (ssize_t)len)
        klog("reply send len=%u wrote=%d errno=%d", len, (int)w, errno);
}

static void handle(int fd, int peer)
{
    unsigned char buf[RECV_MAX];
    struct kparam_watch watches[MAX_WATCH];
    struct kparam_pv pv[MAX_PV];
    int nw = 0, npv = 0;
    for (;;) {
        if (nw > 0) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 500);
            if (pr == 0) {
                watchers_poll(fd, peer, watches, nw, pv, &npv, 0, 0);
                continue;
            }
            if (pr < 0) {
                if (errno == EINTR) continue;
                return;
            }
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
                return;
        }
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n < (ssize_t)HDR_LEN)
            return;
        uint32_t type = 0, msg_size = 0, req_id = 0;
        memcpy(&type, buf, 4);
        memcpy(&msg_size, buf + 4, 4);
        memcpy(&req_id, buf + 8, 4);
        char key[KEY_LEN + 1];
        memcpy(key, buf + 12, KEY_LEN);
        key[KEY_LEN] = 0;
        char val[256] = "";
        uint32_t off = HDR_LEN;
        while (off + 4 <= (uint32_t)n) {
            uint8_t ctype = buf[off];
            uint16_t clen = 0;
            memcpy(&clen, buf + off + 2, 2);
            if (clen == 0 || off + 4 + clen > (uint32_t)n)
                break;
            if (ctype == CT_PARAM_VALUE || ctype == CT_NAME_VALUE) {
                uint32_t l = clen < sizeof val - 1 ? clen : (uint32_t)sizeof val - 1;
                memcpy(val, buf + off + 4, l);
                val[l] = 0;
            }
            off += 4 + ((clen + 3u) & ~3u);
        }
        switch (type) {
            case MSG_SET_PARAM:
                klog("pid=%d set %s=%s", peer, key, val);
                store_line(key, val);
                if (strncmp(key, "bootevent.", 10) == 0)
                    bootevent_complete_check();
                reply(fd, buf, msg_size, type, 0);
                if (nw > 0)
                    watchers_poll(fd, peer, watches, nw, pv, &npv, 0, 0);
                break;
            case MSG_WAIT_PARAM: {
                /* The stock server answers a satisfied wait with
                 * MSG_NOTIFY_PARAM(4) + PARAM_VALUE; ProcessRecvMsg also takes
                 * a MSG_SET_PARAM(0) ack and reads .result at byte 112, so an
                 * ack keeps this synchronous waiter simple.  The wait is done
                 * before replying, so success is only sent once the name is
                 * in STORE. */
                int ok = wait_until_set(key, 25000);
                klog("pid=%d wait %s -> %s", peer, key, ok ? "ok" : "timeout");
                reply(fd, buf, msg_size, MSG_SET_PARAM, ok ? 0 : 105);
                break;
            }
            case MSG_ADD_WATCHER: {
                klog("pid=%d watcher %s type=%u id=%u", peer, key, type, req_id);
                int had = 0;
                for (int i = 0; i < nw; i++)
                    if (!strcmp(watches[i].prefix, key)) { watches[i].id = req_id; had = 1; }
                if (!had && nw < MAX_WATCH) {
                    snprintf(watches[nw].prefix, sizeof watches[nw].prefix, "%s", key);
                    watches[nw].id = req_id;
                    nw++;
                }
                reply(fd, buf, msg_size, type, 0);
                if (nw > 0)
                    watchers_poll(fd, peer, watches, nw, pv, &npv, 1, req_id);
                break;
            }
            case MSG_DEL_WATCHER:
                klog("pid=%d watcher %s type=%u id=%u", peer, key, type, req_id);
                for (int i = 0; i < nw; i++) {
                    if (!strcmp(watches[i].prefix, key)) {
                        watches[i] = watches[nw - 1];
                        nw--;
                        break;
                    }
                }
                reply(fd, buf, msg_size, type, 0);
                break;
            default:
                klog("pid=%d msg type=%u key=%s", peer, type, key);
                reply(fd, buf, msg_size, type, 0);
                break;
        }
    }
}

/* hisysevent clients use a datagram socket: a stream listener answers their
 * write with EPROTOTYPE ("Protocol wrong type"). */
static int bind_path_dgram(const char *path)
{
    mkdir("/dev/unix/socket", 0777);
    chmod("/dev/unix/socket", 0777);
    unlink(path);
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0)
        return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        close(s);
        return -1;
    }
    chmod(path, 0666);
    return s;
}

static int bind_path(const char *path)
{
    mkdir("/dev/unix/socket", 0777);
    chmod("/dev/unix/socket", 0777);
    unlink(path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0)
        return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 32) != 0) {
        close(s);
        return -1;
    }
    chmod(path, 0666);
    return s;
}

static void hang_watchdog_off(void)
{
    static const char *paths[] = {
        "/proc/sys/kernel/hung_task_panic",
        "/proc/sys/kernel/hung_task_timeout_secs",
    };
    for (int i = 0; i < 2; i++) {
        int fd = open(paths[i], O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (write(fd, "0", 1) < 0) { }
            close(fd);
        }
    }
}

/* init.ohos chowns/chmods /dev/access_token_id before loading native tokens;
 * the image root is read-only erofs, so create the node on the runtime /dev. */
static void seed_token_node(void)
{
    /* Present the token node as a character device backed by /dev/null: any
     * process that opens it gets a usable fd, writes are accepted and dropped.
     * The ioctl semantics are covered by the init-side shim. */
    (void)unlink("/dev/access_token_id");
    if (mknod("/dev/access_token_id", S_IFCHR | 0666, ((dev_t)((1 & 0xfff) << 8) | (3 & 0xff) | 0u)) != 0) {
        int fd = open("/dev/access_token_id", O_CREAT | O_RDWR | O_CLOEXEC, 0666);
        if (fd < 0)
            return;
        close(fd);
    }
    (void)chmod("/dev/access_token_id", 0666);
    (void)chown("/dev/access_token_id", 0, 0);
    klog("paramd: token node seeded (chr 1:3)");
}

/* op13compat tick (60 s): register every live known DSU service in
 * /metadata/gsi/dsu/op13compat/native-services-v2.tsv, then regenerate
 * /data/service/el0/access_token/nativetoken.json from the verified registry
 * with the OnePlus 13 rule (tokenId = 0x28000000|pid, uid = 0, APL = 3,
 * version = 1, array root). Neither step is fatal: paramd has to keep the
 * parameter socket alive even before /data and /metadata are mounted, and the
 * tick retries on the next minute. */
/* The root scan matches services through dsu_known_service(pid, name); after
 * SAFWK rewrites argv to the service name alone it still works, but the
 * init-started account service (uid 3058) is too important to depend on that
 * probe.  Register it explicitly: exe sa_main[.real], all four UIDs 3058, and
 * a current-boot registry row is added if missing.  dsu_process_epoch() now
 * admits exactly this process, so the root write succeeds and every caller
 * can validate its synthetic token from the world-readable registry. */
static void register_accountmgr_service(void)
{
    DIR *proc = opendir("/proc");
    if (!proc) return;
    struct dirent *e;
    while ((e = readdir(proc)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        int pid = atoi(e->d_name);
        char p[64], ex[256];
        snprintf(p, sizeof p, "/proc/%d/exe", pid);
        ssize_t n = readlink(p, ex, sizeof ex - 1);
        if (n <= 0) continue;
        ex[n] = 0;
        if (strcmp(ex, "/system/bin/sa_main") &&
            strcmp(ex, "/system/bin/sa_main.real")) continue;
        snprintf(p, sizeof p, "/proc/%d/status", pid);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        unsigned r = ~0U, ee = ~0U, ss = ~0U, fs = ~0U;
        char line[256];
        int got = 0;
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "Uid: %u %u %u %u", &r, &ee, &ss, &fs) == 4) {
                got = 1; break;
            }
        fclose(f);
        if (!got || r != 3058 || ee != 3058 || ss != 3058 || fs != 3058) continue;
        char have[64] = {0};
        if (dsu_registered_service(pid, have) && !strcmp(have, "accountmgr")) break;
        if (dsu_register_child(pid, "accountmgr")) break;
    }
    closedir(proc);
}

/* b372: mirror the current-boot native-service registry and the app-token
 * rows to /data/local/tmp/hmos7-display.  Services such as accountmgr and
 * foundation do not necessarily see the /metadata mount of PID 1/paramd
 * (accountmgr uid 3058 reported ENOENT there), while /data/local/tmp is
 * readable.  The token bridge falls back to these copies. */
static void mirror_compat_registry(void)
{
    static long last_mtime, last_size = -1;
    const char *src = "/metadata/gsi/dsu/op13compat/native-services-v2.tsv";
    const char *dir = "/data/local/tmp/hmos7-display";
    const char *dst = "/data/local/tmp/hmos7-display/native-services-v2.tsv";
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) return;
    if ((long)st.st_mtime == last_mtime && (long)st.st_size == last_size) return;
    (void)mkdir(dir, 0755);
    (void)chmod(dir, 0755);
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) { close(in); return; }
    char buf[4096];
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { if (errno == EINTR) continue; break; }
            off += w;
        }
        if (off < n) break;
    }
    close(in);
    close(out);
    (void)chmod(dst, 0644);
    last_mtime = (long)st.st_mtime;
    last_size = (long)st.st_size;
    /* Update the app-token mirror as well if it already exists; the installer
     * keeps it current, this only repairs a lost /data/local/tmp copy. */
    const char *appsrc = "/metadata/gsi/dsu/op13compat/app-tokens.tsv";
    const char *appdst = "/data/local/tmp/hmos7-display/app-tokens.tsv";
    struct stat ast;
    if (stat(appsrc, &ast) == 0 && S_ISREG(ast.st_mode)) {
        int ai = open(appsrc, O_RDONLY | O_CLOEXEC);
        int ao = open(appdst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (ai >= 0 && ao >= 0) {
            while ((n = read(ai, buf, sizeof buf)) > 0) {
                ssize_t off = 0;
                while (off < n) {
                    ssize_t w = write(ao, buf + off, (size_t)(n - off));
                    if (w <= 0) { if (errno == EINTR) continue; break; }
                    off += w;
                }
                if (off < n) break;
            }
        }
        if (ai >= 0) close(ai);
        if (ao >= 0) { close(ao); (void)chmod(appdst, 0644); }
    }
}

static void op13compat_tick(void)
{
    static int last_added;
    static int last_tokens = -2;
    char note[200];
    int added = op13compat_scan_register(note, sizeof note);
    register_accountmgr_service();
    mirror_compat_registry();
    if (added > 0 && added != last_added)
        klog("op13compat: registered %d service(s): %s", added, note);
    else if (added < 0 && strcmp(note, "not a DSU boot"))
        klog("op13compat: registry tick skipped (%s)", note);
    last_added = added > 0 ? added : 0;
    int tokens = op13compat_write_tokens(note, sizeof note);
    if (tokens != last_tokens) {
        if (tokens >= 0) {
            struct stat tst;
            if (stat("/data/service/el0/access_token/nativetoken.json", &tst) == 0)
                klog("op13compat: nativetoken.json regenerated with %d token(s) owner=%u:%u mode=%04o",
                     tokens, (unsigned)tst.st_uid, (unsigned)tst.st_gid,
                     (unsigned)(tst.st_mode & 0777));
            else
                klog("op13compat: nativetoken.json regenerated with %d token(s) stat errno=%d",
                     tokens, errno);
        } else if (strcmp(note, "not a DSU boot") && strncmp(note, "no /data", 8))
            klog("op13compat: nativetoken.json skipped (%s)", note);
        last_tokens = tokens;
    }
}

/* b367: init's access_token plugin (AtlibInit/SaveTokenIdToCfg) reads or
 * rewrites /data/service/el0/access_token/nativetoken.json as root.  Its
 * atomic replacement is created root:root 0640, while AccessToken runs as uid
 * 3020, so AccessTokenInfoManager::Init's GetAllNativeTokenInfo fails and the
 * service later crashes on a null tokenMonitor_.  Watch the file once per
 * second so any owner regression is repaired long before the service starts
 * (early-boot is ~53 s in this image) and after any later rewrite. */
static void ensure_nativetoken_owner(void)
{
    static long last;
    static unsigned last_uid = ~0U, last_gid = ~0U, last_mode = ~0U;
    const char *path = "/data/service/el0/access_token/nativetoken.json";
    long now = mono_sec();
    if (now == last) return;
    last = now;
    struct stat st;
    if (stat(path, &st) != 0) return;
    unsigned uid = (unsigned)st.st_uid, gid = (unsigned)st.st_gid;
    unsigned mode = (unsigned)(st.st_mode & 0777);
    if (uid == 0 && gid == 3020 && mode == 0640) return;
    int chowned = chown(path, 0, 3020) == 0;
    /* If the chown ever fails, fall back to group/other read so the uid-3020
     * AccessToken process can still parse the file.  The normal path is 0:3020
     * 0640 exactly like the donor/reference installer. */
    int chmoded = chmod(path, chowned ? 0640 : 0644) == 0;
    if (uid != last_uid || gid != last_gid || mode != last_mode)
        klog("op13compat: nativetoken.json owner/mode repaired %u:%u %04o chown=%d chmod=%d",
             uid, gid, mode, chowned, chmoded);
    last_uid = uid; last_gid = gid; last_mode = mode;
}

/* Create the /data directories the donor services expect: several SAs abort at
 * startup when their private directory is missing. */
static void apply_data_dirs(void)
{
    FILE *f = fopen("/system/etc/kpad-dirs.tsv", "r");
    if (!f) { klog("dirs: list missing"); return; }
    char line[512];
    int made = 0, created = 0, failed = 0;
    while (fgets(line, sizeof line, f)) {
        char *path = line, *mode = strchr(line, '\t');
        if (!mode) continue;
        *mode++ = 0;
        char *uid = strchr(mode, '\t'); if (!uid) continue; *uid++ = 0;
        char *gid = strchr(uid, '\t'); if (gid) *gid++ = 0;
        mode_t m = (mode_t)strtol(mode, 0, 8);
        struct stat before;
        int had = stat(path, &before) == 0;
        if (mkdir(path, m) && errno != EEXIST) {
            if (failed++ < 8)
                klog("dirs: mkdir %s failed errno=%d", path, errno);
        } else if (!had) {
            created++;
        }
        (void)chmod(path, m);
        (void)chown(path, (uid_t)atoi(uid), (gid_t)(gid ? atoi(gid) : 0));
        made++;
    }
    fclose(f);
    klog("dirs: applied %d entries (%d new, %d mkdir errors)", made, created, failed);
}

/* The account manager (uid 3058) cannot create its own private directories.
 * kpad-dirs.tsv normally covers them, but a boot where /data is late or a
 * directory was removed must not leave account 100 uncreatable.  These are
 * re-checked every minute: create only when absent, never chown a directory
 * a running service already owns. */
static void ensure_account_dirs(const char *why)
{
    static const struct {
        const char *path;
        mode_t mode;
        uid_t uid;
        gid_t gid;
    } need[] = {
        { "/data/service/el1/public/account", 0750, 3058, 3058 },
        { "/data/service/el1/public/for-all-app/account", 0755, 3058, 3058 },
        { "/data/local", 0751, 0, 0 },
        { "/data/local/tmp", 0771, 2000, 2000 },
        { "/data/service/el1/public/database/os_account_mgr_service", 02770, 3058, 3012 },
        { "/data/service/el1/public/database/app_account_manager_service", 02770, 3058, 3012 },
    };
    for (unsigned i = 0; i < sizeof need / sizeof need[0]; i++) {
        struct stat st;
        if (stat(need[i].path, &st) == 0)
            continue;
        int e = 0;
        if (mkdir(need[i].path, need[i].mode) && errno != EEXIST)
            e = errno;
        if (e) {
            klog("account: mkdir %s failed errno=%d (%s)", need[i].path, e, why);
            continue;
        }
        (void)chmod(need[i].path, need[i].mode);
        (void)chown(need[i].path, need[i].uid, need[i].gid);
        klog("account: created %s mode=%04o uid=%u gid=%u (%s)",
             need[i].path, (unsigned)need[i].mode, (unsigned)need[i].uid,
             (unsigned)need[i].gid, why);
    }
}

/* Last non-empty line of a small text file, for mirroring the account
 * bootstrap's own log into paramd.log (the file that is reliably collected). */
static int tail_line(const char *path, char *out, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return 0; }
    off_t start = st.st_size > 2047 ? st.st_size - 2047 : 0;
    if (lseek(fd, start, SEEK_SET) < 0) { close(fd); return 0; }
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    char *last = strrchr(buf, '\n');
    if (last) *last = 0;              /* drop the trailing newline */
    char *prev = strrchr(buf, '\n');
    char *line = prev ? prev + 1 : buf;
    if (!*line) return 0;
    snprintf(out, cap, "%s", line);
    return 1;
}

/* /proc/<pid>/cmdline is a NUL-separated vector.  strstr() stops at the end of
 * argv[0] ("/system/bin/sa_main.real"), so the accountmgr profile argument was
 * never found and procs stayed 0 even while accountmgr was alive. */
static int cmdline_contains(const char *buf, size_t len, const char *needle)
{
    size_t n = strlen(needle);
    if (!n || len < n) return 0;
    for (size_t i = 0; i + n <= len; i++)
        if (!memcmp(buf + i, needle, n)) return 1;
    return 0;
}

/* Account evidence in the one log that is always copied off the device:
 * directory, both account records, bootstrap markers, gate, and whether an
 * accountmgr sa_main is alive.  This is the definitive next-boot check. */
static void account_tick(void)
{
    ensure_account_dirs("tick");
    struct stat st, pst;
    int dir = stat("/data/service/el1/public/account", &st) == 0;
    unsigned mode = 0, uid = 0, gid = 0;
    if (dir) {
        mode = (unsigned)(st.st_mode & 07777);
        uid = (unsigned)st.st_uid;
        gid = (unsigned)st.st_gid;
    }
    int info0 = access("/data/service/el1/public/account/0/account_info.json", F_OK) == 0;
    int info100 = access("/data/service/el1/public/account/100/account_info.json", F_OK) == 0;
    int m0 = access("/data/local/tmp/dsu-account-0-created", F_OK) == 0;
    int m100 = access("/data/local/tmp/dsu-account-100-created", F_OK) == 0;
    int act = access("/data/local/tmp/dsu-account-activated", F_OK) == 0;
    int gate = access("/metadata/gsi/dsu/op13compat/account-activate", F_OK) == 0;
    int agate = access("/data/service/el1/public/account/.dsu-activate-gate", F_OK) == 0;
    int procs = 0;
    pid_t apid = 0;
    uid_t auid = 0;
    char acomm[32] = "-";
    DIR *pd = opendir("/proc");
    if (pd) {
        struct dirent *e;
        while ((e = readdir(pd)) != NULL) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            char p[96];
            snprintf(p, sizeof p, "/proc/%s/cmdline", e->d_name);
            int fd = open(p, O_RDONLY | O_CLOEXEC);
            char cb[512];
            ssize_t n = fd >= 0 ? read(fd, cb, sizeof cb) : -1;
            if (fd >= 0) close(fd);
            int matched = n > 0 && cmdline_contains(cb, (size_t)n, "accountmgr.json");
            if (!matched) {
                /* SAFWK rewrites argv to the service name alone (b359 logged
                 * procs=0 for a live accountmgr).  Match the init-assigned
                 * uid 3058 plus the sa_main[.real] executable instead. */
                char ep[96], ex[256];
                snprintf(ep, sizeof ep, "/proc/%s/exe", e->d_name);
                ssize_t en = readlink(ep, ex, sizeof ex - 1);
                if (en > 0) {
                    ex[en] = 0;
                    if (!strcmp(ex, "/system/bin/sa_main") ||
                        !strcmp(ex, "/system/bin/sa_main.real")) {
                        snprintf(p, sizeof p, "/proc/%s/status", e->d_name);
                        int sf = open(p, O_RDONLY | O_CLOEXEC);
                        if (sf >= 0) {
                            char sb[512];
                            ssize_t sn = read(sf, sb, sizeof sb - 1);
                            close(sf);
                            if (sn > 0) {
                                sb[sn] = 0;
                                unsigned r = ~0U, ee = ~0U, ss = ~0U, fs = ~0U;
                                char *u = strstr(sb, "Uid:");
                                if (u && sscanf(u, "Uid: %u %u %u %u",
                                                &r, &ee, &ss, &fs) == 4 &&
                                    r == 3058 && ee == 3058 &&
                                    ss == 3058 && fs == 3058)
                                    matched = 1;
                            }
                        }
                    }
                }
            }
            if (!matched) continue;
            procs++;
            if (!apid) {
                apid = (pid_t)atoi(e->d_name);
                snprintf(p, sizeof p, "/proc/%s", e->d_name);
                if (stat(p, &pst) == 0) auid = pst.st_uid;
                snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
                int cf = open(p, O_RDONLY | O_CLOEXEC);
                if (cf >= 0) {
                    ssize_t cn = read(cf, acomm, sizeof acomm - 1);
                    close(cf);
                    if (cn > 0) {
                        acomm[cn] = 0;
                        char *nl = strchr(acomm, '\n');
                        if (nl) *nl = 0;
                    }
                }
            }
        }
        closedir(pd);
    }
    klog("account: dir=%d mode=%04o uid=%u gid=%u info0=%d info100=%d "
         "m0=%d m100=%d act=%d gate=%d procs=%d pid=%d uid=%u comm=%s agate=%d",
         dir, mode, uid, gid, info0, info100, m0, m100, act, gate,
         procs, (int)apid, (unsigned)auid, acomm, agate);
    /* Boot-proof ownership and modes, for the uid-3058 readability check. */
    int dsu_dir = stat("/metadata/gsi/dsu", &pst) == 0;
    unsigned dsu_mode = dsu_dir ? (unsigned)(pst.st_mode & 07777) : 0;
    int booted = stat("/metadata/gsi/dsu/booted", &pst) == 0;
    unsigned booted_mode = booted ? (unsigned)(pst.st_mode & 07777) : 0;
    unsigned booted_uid = booted ? (unsigned)pst.st_uid : 0;
    int harmony = stat("/metadata/gsi/dsu/harmony_marker.txt", &pst) == 0;
    unsigned harmony_mode = harmony ? (unsigned)(pst.st_mode & 07777) : 0;
    unsigned harmony_uid = harmony ? (unsigned)pst.st_uid : 0;
    int proof = stat("/data/service/el1/public/account/.dsu-boot-proof", &pst) == 0;
    unsigned proof_mode = proof ? (unsigned)(pst.st_mode & 07777) : 0;
    klog("account: marker dir=%d mode=%04o booted=%d mode=%04o uid=%u "
         "harmony=%d mode=%04o uid=%u account_proof=%d mode=%04o",
         dsu_dir, dsu_mode, booted, booted_mode, booted_uid,
         harmony, harmony_mode, harmony_uid, proof, proof_mode);
    static char last_tail[240];
    char tail[240];
    if ((tail_line("/data/service/el1/public/account/account-bootstrap.log", tail, sizeof tail) ||
         tail_line("/data/local/tmp/account-bootstrap.log", tail, sizeof tail)) &&
        strcmp(last_tail, tail)) {
        snprintf(last_tail, sizeof last_tail, "%s", tail);
        klog("account: bootstrap: %s", tail);
    }
}

/* Publish the per-service permission table where the compat layer reads it. */
static void publish_token_configs(void)
{
    mkdir("/metadata/gsi/dsu/op13compat", 0755);
    const char *src = "/system/etc/kpad-token-configs.tsv";
    const char *dst = "/metadata/gsi/dsu/op13compat/native-service-configs.tsv";
    FILE *in = fopen(src, "r");
    if (!in) { klog("token configs: source missing"); return; }
    FILE *out = fopen(dst, "w");
    if (!out) { fclose(in); klog("token configs: dest unwritable"); return; }
    char buf[4096];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) { total += fwrite(buf, 1, n, out); }
    fclose(in); fclose(out);
    klog("token configs: published %zu bytes", total);
}

/* Install the SceneBoard bundle.  b374: the old fixed 150 s delay put the
 * whole install behind account creation and BMS boot preinstall.  The
 * installer itself now waits for appfwk.ready, releases the account gate as
 * soon as account 100 exists, and installs user 100 in parallel with that
 * creation.  Start it at 30 s; the installer's own readiness checks remain the
 * authority on when bm can run. */
static void schedule_desktop_install(void)
{
    pid_t pid = fork();
    if (pid != 0)
        return;
    sleep(30);
    setsid();
    mkdir("/metadata/gsi/dsu", 0755);
    int fd = open_log_file("desktop_install.log", 0);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
    klog("desktop install: starting");
    char *args[] = { "/system/bin/sh", "/system/bin/kpad_install_desktop.sh", NULL };
    execv(args[0], args);
    _exit(127);
}

/* b369: start the SA keepalive/loader daemon after we have joined init's
 * mount namespace.  It drives SAMGR's LoadSystemAbility for distributeddata
 * (1301, idle-unloaded before SceneBoard starts), locationhub (2802) and
 * wifi_manager_service (1120/1121), whose init services were "ondemand" and
 * never started, and for wallpaper/theme manager (3705/65846) which also
 * implement delayed unload.  Logs to /data/harmony-logs/sa_keepalive.log. */
static void schedule_sa_keepalive(void)
{
    pid_t pid = fork();
    if (pid != 0)
        return;
    sleep(2);
    setsid();
    int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
        if (fd > 2) close(fd);
    }
    /* b370: this child is dynamically linked (b369 built it -static, and
     * static musl answers "Dynamic loading not supported" for its dlopen of
     * libsamgr_proxy.z.so, leaving SA 1301/2802/1120/1121 without a driver).
     * Give it the reference launcher's full loader search list. */
    setenv("LD_LIBRARY_PATH",
           "/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:"
           "/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:"
           "/system/lib64/platformsdk:/system/lib:/vendor/lib", 1);
    char *args[] = { "/system/bin/kpad_sa_keepalive", NULL };
    execv(args[0], args);
    _exit(127);
}

/* b371: capture the whole boot hilog (plus targeted SAMGR/SAFWK/distributeddata
 * tags and one stream per distributeddata/huks_service pid) so the 132 s
 * distributeddata OnStart and its later exit are no longer missing from the
 * collected evidence.  The b370 install log only ever showed
 * "activation hilog stream: distributeddata pid=..." because the main script
 * was cut off before printing /data/local/tmp/act-data.log.  Runs as a detached
 * shell for 1500 s; the script itself bounds every hilog stream with timeout. */
static void schedule_boot_logs(void)
{
    pid_t pid = fork();
    if (pid != 0)
        return;
    setsid();
    pid_t pid2 = fork();
    if (pid2 != 0)
        _exit(0);
    sleep(1);
    int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
        if (fd > 2) close(fd);
    }
    char *args[] = { "/system/bin/sh", "/system/bin/kpad_boot_logs.sh", NULL };
    execv(args[0], args);
    _exit(127);
}

/* Start each boot with a fresh HDI probe log: the file is append-only and
 * stale lines from earlier boots were misleading. */
static void reset_hdi_log(void)
{
    int fd = open_log_file("hdi.log", 1);
    if (fd >= 0) { (void)write(fd, "hdi-kpad: log reset\n", 20); close(fd); }
}

/* The reference port's bridge mounts selinuxfs and writes enforce=0 during
 * bring-up; do the same so display/service registration is not blocked. */
/* b407: /data/harmony-logs is root-owned 0755, so MMI (uid 6696) could not
 * create libkpad_input_compat's log (b406: maps_match=4 but no file).  Create
 * the file 0666 here and keep the directory searchable/writable. */
static void ensure_input_compat_log(void)
{
    static int done;
    if (done) return;
    done = 1;
    (void)mkdir("/data/harmony-logs", 0755);
    (void)chmod("/data/harmony-logs", 0777);
    int fd = open("/data/harmony-logs/input_compat.log", O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
    if (fd >= 0) {
        (void)fchmod(fd, 0666);
        close(fd);
        klog("input_compat: log pre-created 0666 (/data/harmony-logs/input_compat.log)");
    } else {
        klog("input_compat: pre-create failed errno=%d", errno);
    }
}

/* b408: the guest /dev is a tmpfs without devtmpfs/ueventd, so even a loaded
 * module's class device has no node.  Create the peripheral nodes the HDF
 * vibrator/sensor hosts open (/dev/haptics, /dev/ar, /dev/hf_manager,
 * /dev/sensorhub, /dev/motionhub) from /sys/class/<name>/<name>/dev. */
static void read_attr(const char *path, char *out, size_t n);

static void periph_nodes_tick(void)
{
    static long next;
    long now = mono_sec();
    if (now < next) return;
    next = now + 5;
    static const char *const names[] = { "haptics", "ar", "hf_manager", "sensorhub", "motionhub",
                                         "hdf_misc_vibrator" };
    if (access("/dev/video0", F_OK) != 0) {
        for (int vi = 0; vi < 16; vi++) {
            char vp[96], vd[32], vn[64];
            snprintf(vp, sizeof vp, "/sys/class/video4linux/video%d/dev", vi);
            read_attr(vp, vd, sizeof vd);
            if (!vd[0]) continue;
            unsigned vmaj = 0, vmin = 0;
            if (sscanf(vd, "%u:%u", &vmaj, &vmin) != 2) continue;
            snprintf(vn, sizeof vn, "/dev/video%d", vi);
            if (mknod(vn, S_IFCHR | 0666, makedev(vmaj, vmin)) == 0) {
                (void)chmod(vn, 0666);
                klog("periph-node: %s created %u:%u 0666 (video4linux)", vn, vmaj, vmin);
            }
        }
    }
    /* b409: audio — /sys/class/sound/<name>/dev -> /dev/snd/<name> */
    DIR *sd = opendir("/sys/class/sound");
    if (sd) {
        struct dirent *se;
        while ((se = readdir(sd)) != NULL) {
            if (se->d_name[0] == '.') continue;
            char sp2[192], dev3[64], node2[128];
            snprintf(sp2, sizeof sp2, "/sys/class/sound/%s/dev", se->d_name);
            read_attr(sp2, dev3, sizeof dev3);
            if (!dev3[0]) continue;
            unsigned maj = 0, min = 0;
            if (sscanf(dev3, "%u:%u", &maj, &min) != 2) continue;
            snprintf(node2, sizeof node2, "/dev/snd/%s", se->d_name);
            if (access(node2, F_OK) == 0) continue;
            (void)mkdir("/dev/snd", 0755);
            if (mknod(node2, S_IFCHR | 0666, makedev(maj, min)) == 0) {
                (void)chmod(node2, 0666);
                klog("periph-node: %s created %u:%u 0666 (sound)", node2, maj, min);
            }
        }
        closedir(sd);
    }
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        char node[96], sp[160], dev[64];
        snprintf(node, sizeof node, "/dev/%s", names[i]);
        if (access(node, F_OK) == 0) continue;
        snprintf(sp, sizeof sp, "/sys/class/%s/%s/dev", names[i], names[i]);
        read_attr(sp, dev, sizeof dev);
        if (!dev[0]) {
            snprintf(sp, sizeof sp, "/sys/class/%s/dev", names[i]);
            read_attr(sp, dev, sizeof dev);
        }
        if (!dev[0]) continue;
        unsigned maj = 0, min = 0;
        if (sscanf(dev, "%u:%u", &maj, &min) != 2) continue;
        if (mknod(node, S_IFCHR | 0666, makedev(maj, min)) == 0) {
            (void)chown(node, 0, 0);
            (void)chmod(node, 0666);
            klog("periph-node: %s created %u:%u 0666 (%s)", node, maj, min, sp);
        }
    }
    /* b411: HDF sensor opens /dev/sensorhub and /dev/motionhub; MTK exposes
     * /dev/hf_manager.  Point the HDF names at the MTK node when absent. */
    if (access("/dev/hf_manager", F_OK) == 0 && access("/dev/sensorhub", F_OK) != 0) {
        if (symlink("/dev/hf_manager", "/dev/sensorhub") == 0)
            klog("periph-node: /dev/sensorhub -> /dev/hf_manager symlink");
    }
    if (access("/dev/hf_manager", F_OK) == 0 && access("/dev/motionhub", F_OK) != 0) {
        if (symlink("/dev/hf_manager", "/dev/motionhub") == 0)
            klog("periph-node: /dev/motionhub -> /dev/hf_manager symlink");
    }
    /* b424: Wi-Fi / Bluetooth device nodes.  The guest /dev is a tmpfs with no
     * devtmpfs/ueventd, so even a loaded MTK module has no node.  Source the
     * major:minor from sysfs and create them 0666 (the net/bt services run as
     * their own uids).  libbt_vendor.z.so opens /dev/hwbt; point it at
     * btmtk_uart_unify's /dev/stpbt (simple H4 UART transport). */
    {
        static const struct { const char *sys; const char *node; } extra[] = {
            { "/sys/class/wmtWifi/wmtWifi/dev", "/dev/wmtWifi" },
            { "/sys/class/stpbt/stpbt/dev", "/dev/stpbt" },
            { "/sys/class/fw_log_bt/fw_log_bt/dev", "/dev/fw_log_bt" },
        };
        for (unsigned i = 0; i < sizeof extra / sizeof extra[0]; i++) {
            if (access(extra[i].node, F_OK) == 0) continue;
            char d[64] = "";
            read_attr(extra[i].sys, d, sizeof d);
            unsigned maj = 0, min = 0;
            if (!d[0] || sscanf(d, "%u:%u", &maj, &min) != 2) continue;
            if (mknod(extra[i].node, S_IFCHR | 0666, makedev(maj, min)) == 0) {
                (void)chmod(extra[i].node, 0666);
                klog("periph-node: %s created %u:%u 0666 (%s)", extra[i].node, maj, min, extra[i].sys);
            }
        }
    }
    if (access("/dev/rfkill", F_OK) != 0) {
        char d[64] = "";
        read_attr("/sys/class/misc/rfkill/dev", d, sizeof d);
        unsigned maj = 0, min = 0;
        if (d[0] && sscanf(d, "%u:%u", &maj, &min) == 2) {
            if (mknod("/dev/rfkill", S_IFCHR | 0666, makedev(maj, min)) == 0) {
                (void)chmod("/dev/rfkill", 0666);
                klog("periph-node: /dev/rfkill created %u:%u 0666 (/sys/class/misc/rfkill/dev)", maj, min);
            }
        }
    }
    if (access("/dev/stpbt", F_OK) == 0 && access("/dev/hwbt", F_OK) != 0) {
        if (symlink("/dev/stpbt", "/dev/hwbt") == 0)
            klog("periph-node: /dev/hwbt -> /dev/stpbt symlink (libbt_vendor opens /dev/hwbt)");
    }
}

static void relax_selinux(void)
{
    (void)mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL);
    int fd = open("/sys/fs/selinux/enforce", O_WRONLY | O_CLOEXEC);
    if (fd < 0) { klog("selinux: cannot open enforce"); return; }
    ssize_t n = write(fd, "0", 1);
    int werr = errno;
    close(fd);
    int rf = open("/sys/fs/selinux/enforce", O_RDONLY | O_CLOEXEC);
    char v[8] = {0};
    if (rf >= 0) { (void)read(rf, v, sizeof v - 1); close(rf); }
    klog("selinux: enforce write %zd errno=%d, enforce now=%s", n, werr, v[0] ? v : "?");
}

/* ------------------------------------------------------------------------
 * Controlled HDF display stack.
 *
 * composer_host and allocator_host used to be started by system init.  The
 * init log has "Child process composer_host(pid ...) exit with signal : 9"
 * three times, ~2.5 s after each start, while render_service's on-restart job
 * in /system/etc/init/graphic.cfg runs "reset allocator_host" and
 * "reset composer_host" (init's `reset` is stop+start, SIGKILL after the stop
 * timeout).  The build strips the two services from
 * /chip_prod/etc/init/hdf_devhost.cfg, so init no longer owns them.  This
 * supervisor owns them instead: it forks /vendor/bin/hdf_devhost, keeps it
 * alive, and records every exit with its signal so an external SIGKILL can be
 * told apart from a self-inflicted crash.
 * ------------------------------------------------------------------------ */
#define HDFSUP_DEVHOST "/vendor/bin/hdf_devhost"
static void setup_display_heaps(void);   /* b383, defined near mali_node_tick */
#define HDFSUP_LDPATH "/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:" \
                      "/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:" \
                      "/vendor/lib64/passthrough/indirect"
#define HDFSUP_SLOTS 2

struct hdfsup_slot {
    const char *name;
    const char *id;
    pid_t pid;
    long started;
    long next_try;
    int restarts;
    int last_signal;
    int last_code;
};

static struct hdfsup_slot hdfsup_slots[HDFSUP_SLOTS] = {
    { "allocator_host", "9", 0, 0, 0, 0, 0, 0 },
    { "composer_host",  "8", 0, 0, 0, 0, 0, 0 },
};
static int hdfsup_gate = -1;
static long hdfsup_gate_at;
static long hdfsup_next_tick;
static long hdfsup_next_foreign;
static long hdfsup_next_heartbeat;
static int hdfsup_foreign[HDFSUP_SLOTS];

static int proc_comm_present(const char *want)
{
    DIR *d = opendir("/proc");
    if (!d)
        return 0;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && !found) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        char path[300], comm[64];
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, comm, sizeof comm - 1);
        close(fd);
        if (n <= 0)
            continue;
        comm[n] = 0;
        char *nl = strchr(comm, '\n');
        if (nl)
            *nl = 0;
        if (!strcmp(comm, want))
            found = 1;
    }
    closedir(d);
    return found;
}

/* Any process that is not one of ours whose cmdline contains `name`?  Used to
 * prove whether init still has its own instance alive next to a supervised one. */
static int proc_foreign_cmdline(const char *name, int *ppid, pid_t skip_a, pid_t skip_b)
{
    DIR *d = opendir("/proc");
    if (!d)
        return 0;
    int found = 0;
    struct dirent *e;
    size_t nlen = strlen(name);
    while ((e = readdir(d)) != NULL && !found) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        char path[300], args[512];
        snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, args, sizeof args);
        close(fd);
        if (n <= 0 || (size_t)n < nlen)
            continue;
        if (!memmem(args, (size_t)n, name, nlen))
            continue;
        int pid = atoi(e->d_name);
        if (pid == (int)skip_a || pid == (int)skip_b)
            continue;
        snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char line[512];
            ssize_t m = read(fd, line, sizeof line - 1);
            close(fd);
            if (m > 0) {
                line[m] = 0;
                char *rp = strrchr(line, ')');
                char state = 0;
                unsigned pp = 0;
                if (rp && sscanf(rp + 2, "%c %u", &state, &pp) == 2)
                    *ppid = (int)pp;
            }
        }
        found = pid;
    }
    closedir(d);
    return found;
}

static int proc_foreign_host(const char *name, int *ppid)
{
    return proc_foreign_cmdline(name, ppid, hdfsup_slots[0].pid, hdfsup_slots[1].pid);
}

static void hdfsup_state_write(void)
{
    long now = mono_sec();
    char b[400];
    int n = snprintf(b, sizeof b,
        "build=%s gate=%d alloc=%d:up=%ld:restarts=%d:last=%d/%d "
        "composer=%d:up=%ld:restarts=%d:last=%d/%d foreign=%d/%d\n",
        KPAD_BUILD_ID, hdfsup_gate,
        (int)hdfsup_slots[0].pid,
        hdfsup_slots[0].pid ? now - hdfsup_slots[0].started : -1,
        hdfsup_slots[0].restarts, hdfsup_slots[0].last_signal, hdfsup_slots[0].last_code,
        (int)hdfsup_slots[1].pid,
        hdfsup_slots[1].pid ? now - hdfsup_slots[1].started : -1,
        hdfsup_slots[1].restarts, hdfsup_slots[1].last_signal, hdfsup_slots[1].last_code,
        hdfsup_foreign[0], hdfsup_foreign[1]);
    if (n < 0)
        return;
    if (n > (int)sizeof b - 1)
        n = (int)sizeof b - 1;
    int fd = open("/dev/hdfsup.state", O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        if (write(fd, b, (size_t)n) < 0) { }
        close(fd);
    }
}

/* On an unexplained SIGKILL look for the OOM killer's own words, which state
 * the victim and the reason; other kill paths leave no kernel record. */
static void hdfsup_kmsg_scan(const char *name)
{
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        klog("hdfsup: kmsg unreadable errno=%d", errno);
        return;
    }
    char rec[1024];
    int records = 0, hits = 0;
    for (; records < 4096; records++) {
        ssize_t n = read(fd, rec, sizeof rec - 1);
        if (n <= 0)
            break;
        rec[n] = 0;
        if (strstr(rec, "Killed process") || strstr(rec, "Out of memory") ||
            strstr(rec, "out of memory") || strstr(rec, "oom-kill") ||
            strstr(rec, "Memory cgroup out of memory")) {
            if (hits++ < 3) {
                char *nl = strchr(rec, '\n');
                if (nl)
                    *nl = 0;
                char *body = strchr(rec, ';');
                klog("hdfsup: kmsg oom hit %s: %.160s", name, body ? body + 1 : rec);
            }
        }
    }
    close(fd);
    klog("hdfsup: kmsg scan %s records=%d oom_hits=%d", name, records, hits);
}

static pid_t hdfsup_spawn(struct hdfsup_slot *s)
{
    pid_t pid = fork();
    if (pid < 0) {
        klog("hdfsup: fork %s failed errno=%d", s->name, errno);
        return -1;
    }
    if (pid == 0) {
        /* Own session: init's service cgroup and process group no longer
         * contain us, so a group kill aimed at init's old instance misses. */
        setsid();
        char log[96];
        snprintf(log, sizeof log, "hdf-%s.log", s->name);
        int fd = open_log_file(log, 0);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        /* Same search path the reference private HDF stack gives its hosts:
         * chipset-sdk-sp holds libhdi_base/libhdf_ipc_adapter, /system/lib64
         * holds libhdf_host, /vendor/lib64 holds the HDI service libraries. */
        setenv("LD_LIBRARY_PATH", HDFSUP_LDPATH, 1);
        setenv("PATH", "/system/bin:/vendor/bin:/bin", 1);
        /* b384: only the display-buffer allocator gets the heap tracer.  It
         * logs the donor gralloc's /dev/system_heap2 open and the exact
         * DMA_HEAP_IOCTL_ALLOC heap_flags/return to a collected file, and
         * normalizes heap_flags to 0 as a fallback for the VDI patch. */
        if (!strcmp(s->name, "allocator_host") &&
            access("/system/lib64/libheaptrace.so", R_OK) == 0)
            setenv("LD_PRELOAD", "/system/lib64/libheaptrace.so", 1);
        execl(HDFSUP_DEVHOST, "hdf_devhost", "-i", s->id, "-n", s->name, NULL);
        perror("exec hdf_devhost");
        _exit(127);
    }
    s->pid = pid;
    s->started = mono_sec();
    klog("hdfsup: started %s pid=%d (-i %s)", s->name, (int)pid, s->id);
    return pid;
}

static void hdfsup_tick(void)
{
    long now = mono_sec();
    if (!hdfsup_next_tick)
        hdfsup_next_tick = now;
    if (now < hdfsup_next_tick)
        return;
    hdfsup_next_tick = now + 1;

    /* 1. reap the two hosts, record how they ended */
    for (int i = 0; i < HDFSUP_SLOTS; i++) {
        struct hdfsup_slot *s = &hdfsup_slots[i];
        if (s->pid <= 0)
            continue;
        int st = 0;
        pid_t r = waitpid(s->pid, &st, WNOHANG);
        if (r == 0)
            continue;
        if (r < 0 && errno != ECHILD) {
            klog("hdfsup: waitpid %s pid=%d errno=%d", s->name, (int)s->pid, errno);
            continue;
        }
        pid_t dead = s->pid;
        s->pid = 0;
        long life = now - s->started;
        if (r == dead && WIFSIGNALED(st)) {
            int sig = WTERMSIG(st);
            s->last_signal = sig;
            s->last_code = -1;
            /* paramd never signals these processes, so a fatal signal is
             * either the process's own crash (4/6/7/8/11) or an external kill
             * (9).  Say which one explicitly. */
            const char *origin = "unknown_sender";
            if (sig == 9)
                origin = "EXTERNAL(not paramd)";
            else if (sig == 11 || sig == 4 || sig == 6 || sig == 7 || sig == 8)
                origin = "self_crash";
            klog("hdfsup: %s pid=%d died signal=%d life=%lds kill_origin=%s",
                 s->name, (int)dead, sig, life, origin);
            if (sig == 9)
                hdfsup_kmsg_scan(s->name);
        } else if (r == dead) {
            s->last_signal = 0;
            s->last_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            klog("hdfsup: %s pid=%d exited code=%d life=%lds",
                 s->name, (int)dead, s->last_code, life);
        } else {
            klog("hdfsup: %s pid=%d vanished (no child)", s->name, (int)dead);
        }
        s->restarts++;
        /* Fast deaths back off (kills every 2.5 s are not helped by an
         * immediate respawn), long lives restart at once. */
        long wait = 1;
        if (life < 5) {
            wait = s->restarts < 6 ? 2 * s->restarts : 30;
            if (wait > 30)
                wait = 30;
        }
        s->next_try = now + wait;
        hdfsup_state_write();
    }

    /* 2. ready gate: init's HDF manager and samgr are up.  /vendor must be
     * bound (hdf_devhost executable) and both processes visible.  The bridge's
     * /metadata/gsi/dsu/handoff file is logged for orientation only: init
     * remounts /metadata, so a missing marker must not stall the hosts. */
    int handoff = access("/metadata/gsi/dsu/handoff", F_OK) == 0;
    int have_bin = access(HDFSUP_DEVHOST, X_OK) == 0;
    int devmgr = proc_comm_present("hdf_devmgr");
    int samgr = proc_comm_present("samgr");
    int gate = have_bin && devmgr && samgr;
    static int last_handoff = -1;
    if (gate != hdfsup_gate || handoff != last_handoff) {
        last_handoff = handoff;
        if (gate != hdfsup_gate)
            hdfsup_gate = gate;
        if (gate)
            hdfsup_gate_at = now;
        klog("hdfsup: gate=%d handoff=%d devhost=%d devmgr=%d samgr=%d",
             gate, handoff, have_bin, devmgr, samgr);
        hdfsup_state_write();
    }
    if (!gate)
        return;
    if (hdfsup_gate_at && now < hdfsup_gate_at + 3)
        return;   /* let hdf_devmgr finish publishing its HDI services */

    /* 3. is init's own instance still around?  Logged on change only. */
    if (now >= hdfsup_next_foreign) {
        hdfsup_next_foreign = now + 20;
        for (int i = 0; i < HDFSUP_SLOTS; i++) {
            int ppid = 0;
            int fp = proc_foreign_host(hdfsup_slots[i].name, &ppid);
            if (fp != hdfsup_foreign[i]) {
                hdfsup_foreign[i] = fp;
                if (fp)
                    klog("hdfsup: FOREIGN %s pid=%d ppid=%d still running",
                         hdfsup_slots[i].name, fp, ppid);
                else
                    klog("hdfsup: no foreign %s any more", hdfsup_slots[i].name);
                hdfsup_state_write();
            }
        }
    }

    /* 4. start what is missing: allocator first, composer once it has lived 1 s */
    for (int i = 0; i < HDFSUP_SLOTS; i++) {
        struct hdfsup_slot *s = &hdfsup_slots[i];
        if (s->pid > 0 || now < s->next_try)
            continue;
        if (i == 1 && (hdfsup_slots[0].pid <= 0 ||
                       now - hdfsup_slots[0].started < 1))
            continue;
        if (i == 0)
            setup_display_heaps();   /* retry if the heap module appeared after startup */
        join_init_ns();
        if (hdfsup_spawn(s) < 0)
            s->next_try = now + 5;
        else
            hdfsup_state_write();
    }

    /* 5. heartbeat with uptime so a silent-but-alive host is visible too */
    if (now >= hdfsup_next_heartbeat) {
        hdfsup_next_heartbeat = now + 30;
        klog("hdfsup: alive allocator=%d up=%lds restarts=%d composer=%d up=%lds restarts=%d",
             (int)hdfsup_slots[0].pid,
             hdfsup_slots[0].pid ? now - hdfsup_slots[0].started : -1,
             hdfsup_slots[0].restarts,
             (int)hdfsup_slots[1].pid,
             hdfsup_slots[1].pid ? now - hdfsup_slots[1].started : -1,
             hdfsup_slots[1].restarts);
        hdfsup_state_write();
    }
}

/* ------------------------------------------------------------------------
 * Renderer owned directly by paramd (OnePlus 13 approach).
 *
 * init starts render_service inside its sandbox: a tmpfs root with /system
 * bound piecewise.  Adding the missing /system/variant + framework/resource
 * binds let the renderer read graphic_config.xml, but it still cannot reach
 * HiLog there and exits with code 0 four times in a row without ever showing
 * a display connection.  The reference port does not use init's sandbox for
 * its core services at all: a root probe execs each SA directly with the
 * compatibility preloads.  paramd does the same for the renderer: 60 s after
 * boot, once /system is mounted and the hdfsup gate is open (composer_host
 * and allocator_host alive), it forks the real renderer outside any sandbox
 * as root with LD_PRELOAD=bridge:op13compat:atokenhook and its stdout/stderr
 * in /data/harmony-logs/render-direct.log (collected to
 * /metadata/gsi/dsu/logs/render-direct.log by collect_dev_logs; /dev is only
 * the fallback).  Since
 * b344 the preload chain starts with libsegvguard.so: a fatal signal writes
 * PC/LR/SP/FP, the pc/lr/sp/fp maps lines and an FP backtrace to
 * /data/harmony-logs/render-crash.log (collected too) and exits 195 instead of letting
 * OHOS musl's sigchain rethrow it.  Since b345 the guard no longer exports
 * sigaction(): libcrypto's OPENSSL_cpuid_setup() installs a temporary SIGILL
 * probe handler and the b344 kernel-level SIGILL override exited 195 about a
 * second after every renderer start.  SIGSEGV/SIGBUS/SIGABRT stay at kernel
 * level, SIGILL is only in the OHOS sigchain user slot.
 *
 * init must not start its own sandboxed renderer next to this one.  The build
 * sets both "disabled": 1 and "start-mode": "condition" on the render_service
 * definition in /system/etc/init/graphic.cfg.  disabled alone is not enough:
 * this init ignores it on boot services (hiview is start-mode boot + disabled
 * 1 and init still executes it; render_service itself was executed four times
 * while disabled=1), while start-mode condition is only entered by an explicit
 * "start".  Side effect: that definition's on-restart job
 * (services:restartrender_service -> "reset foundation") no longer fires;
 * foundation is started by foundation.cfg, and the hdfsup gate stays the only
 * readiness condition.  A foreign render_service is still reported every 20 s
 * on change, so another launch path shows up in the log instead of silently
 * fighting the one paramd owns.
 * ------------------------------------------------------------------------ */
#define RENDSUP_BIN "/system/bin/render_service.real"
/* libsegvguard.so is first: it captures the renderer's fatal signal
 * (SIGSEGV/SIGBUS/SIGABRT at kernel level, SIGILL through the sigchain user
 * slot so libcrypto's CPU probe still works) into /data/harmony-logs/render-crash.log and
 * exits 195, so the crash PC/LR/backtrace is recorded before OHOS musl's
 * sigchain rethrows the signal.  The three compatibility layers follow
 * unchanged. */
#define RENDSUP_PRELOAD "/system/lib64/libgpumapfix.so:" \
                        "/system/lib64/libsegvguard.so:" \
                        "/system/lib64/libsamgr_desktop_bridge.so:" \
                        "/system/lib64/libop13compat.so:" \
                        "/system/lib64/libatokenhook.so"
/* Same search path the reference probe gives its renderer: the chipset-sdk
 * dirs hold the display/EGL side libraries, /system/lib64/platformsdk the
 * platform ones. */
#define RENDSUP_LDPATH "/system/lib64/chipset-sdk-sp:/system/lib64/chipset-sdk:" \
                       "/system/lib64/chipset-pub-sdk:/system/lib64:/vendor/lib64:" \
                       "/system/lib64/platformsdk"
#define RENDSUP_LOG KPAD_LOG_DIR "/render-direct.log"
/* Written by libsegvguard.so (preload), copied by collect_dev_logs. */
#define RENDSUP_CRASH_LOG KPAD_LOG_DIR "/render-crash.log"
#define RENDSUP_ARM_SECONDS 60
#define RENDSUP_GATE_WAIVER 180

struct rendsup_slot {
    pid_t pid;
    long started;
    long next_try;
    long last_life;
    int restarts;
    int last_signal;
    int last_code;
    int gate_waived;
    long last_dump;
};
static struct rendsup_slot rendsup;
static long rendsup_boot_at;
static long rendsup_next_tick;
static long rendsup_next_foreign;
static long rendsup_next_heartbeat;
static int rendsup_foreign;
static int rendsup_ready = -1;
/* b349-logprobe: live renderer log size/tail mirrored into paramd.log. */
static long rendsup_probe_next;
static long rendsup_probe_size = -1;
static long rendsup_probe_beat;
static char rendsup_probe_tail[240];

/* b419: Mesa Panfrost safety gate.  -1 = EGL probe not run yet, 0 = failed or
 * skipped, 1 = offscreen EGL/GLES probe passed.  The renderer only gets the
 * Panfrost environment when this is 1 AND no soft/no_gpu override is present. */
static int gpu_egl_ok = -1;
static char gpu_fallback_reason[80];

/* ------------------------------------------------------------------------
 * HiLog health (b341-hilog).
 *
 * "HiLogBase: Can't connect to server. Errno: 111" was not a dead hilogd.
 * init's hilogd (pid 437) was alive and serving; the thief was hdfprobe's
 * run_and_log("hilogd", ...) probe, which exec'd a second /system/bin/hilogd
 * without the OHOS_SOCKET_* fds init passes.  hilogd's SocketServer then
 * unlinked and rebound all four /dev/unix/socket/hilog* paths, and
 * run_and_log SIGKILLed it after 6 s, leaving stale socket files behind:
 * every later connect() got ECONNREFUSED.  hdfprobe no longer launches
 * hilogd.  This probe records the four socket files, whether /proc/net/unix
 * still has them bound, and a real connect() errno, so any regression shows
 * up in paramd.log.  Because hilogd.cfg is "once": 1, init would never
 * restart it after a death; if the socket probe stays broken for 30 s with no
 * hilogd process at all, paramd starts a standalone hilogd (its SocketServer
 * creates the four sockets itself when OHOS_SOCKET_* is absent).
 * ------------------------------------------------------------------------ */
#define HILOG_DIR "/dev/unix/socket"
#define HILOG_FALLBACK_BIN "/system/bin/hilogd"

static long hilog_next_tick;
static long hilog_next_beat;
static int hilog_bad_streak;
static char hilog_last_line[1024];
static pid_t hilog_own_pid;
static int hilog_own_restarts;

static int hilog_unix_bound(const char *path)
{
    FILE *f = fopen("/proc/net/unix", "r");
    if (!f)
        return -1;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, path)) {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

/* Exactly what HiLogBase does: AF_UNIX/SOCK_DGRAM to hilogInput. */
static int hilog_connect_errno(void)
{
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return -errno;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s/hilogInput", HILOG_DIR);
    errno = 0;
    int rc = connect(s, (struct sockaddr *)&sa, sizeof sa);
    int e = rc ? errno : 0;
    close(s);
    return rc ? -e : 0;
}

static int hilog_probe(char *out, size_t cap, int *procs)
{
    static const char *names[4] = { "hilogInput", "hilogOutput",
                                    "hilogControl", "hilogControlPub" };
    int n = 0, healthy = 1;
    struct stat d;
    errno = 0;
    if (stat(HILOG_DIR, &d) == 0)
        n += snprintf(out + n, cap - (size_t)n, "hilog: dir=%04o",
                      (unsigned)(d.st_mode & 07777));
    else {
        n += snprintf(out + n, cap - (size_t)n, "hilog: dir=MISSING(%d)", errno);
        healthy = 0;
    }
    for (int i = 0; i < 4; i++) {
        char p[160];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", HILOG_DIR, names[i]);
        errno = 0;
        if (stat(p, &st) != 0) {
            n += snprintf(out + n, cap - (size_t)n, " %s=MISSING(%d)", names[i], errno);
            healthy = 0;
            continue;
        }
        int bound = hilog_unix_bound(p);
        n += snprintf(out + n, cap - (size_t)n,
                      " %s=%04o:%u:%u:sock%u:nlink%u:ino%lu:bound%d",
                      names[i], (unsigned)(st.st_mode & 07777),
                      (unsigned)st.st_uid, (unsigned)st.st_gid,
                      S_ISSOCK(st.st_mode) ? 1u : 0u, (unsigned)st.st_nlink,
                      (unsigned long)st.st_ino, bound);
        if (!S_ISSOCK(st.st_mode) || bound != 1)
            healthy = 0;
    }
    int ce = hilog_connect_errno();
    n += snprintf(out + n, cap - (size_t)n, " connect=%d(errno=%d)", ce,
                  ce < 0 ? -ce : 0);
    if (ce != 0)
        healthy = 0;
    int ppid = 0;
    int hp = proc_foreign_cmdline("hilogd", &ppid, 0, 0);
    n += snprintf(out + n, cap - (size_t)n, " hilogd=%d(ppid=%d)", hp, hp ? ppid : 0);
    if (!hp)
        healthy = 0;
    if (procs)
        *procs = hp;
    return healthy;
}

static void hilog_spawn_fallback(void)
{
    if (hilog_own_pid > 0)
        return;
    pid_t pid = fork();
    if (pid < 0) {
        klog("hilog: fallback fork failed errno=%d", errno);
        return;
    }
    if (pid == 0) {
        setsid();
        int fd = open_log_file("hilogd.log", 0);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        int nfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (nfd >= 0) {
            dup2(nfd, 0);
            if (nfd > 0)
                close(nfd);
        }
        /* No inherited fds: let hilogd create /dev/unix/socket/hilog*. */
        unsetenv("OHOS_SOCKET_hilogInput");
        unsetenv("OHOS_SOCKET_hilogOutput");
        unsetenv("OHOS_SOCKET_hilogControl");
        unsetenv("OHOS_SOCKET_hilogControlPub");
        execl(HILOG_FALLBACK_BIN, "/system/bin/hilogd", (char *)NULL);
        dprintf(2, "hilog: fallback exec %s failed errno=%d\n", HILOG_FALLBACK_BIN, errno);
        _exit(127);
    }
    hilog_own_pid = pid;
    hilog_own_restarts++;
    klog("hilog: started standalone hilogd pid=%d (no init instance)", (int)pid);
}

static void hilog_tick(void)
{
    long now = mono_sec();
    if (!hilog_next_tick)
        hilog_next_tick = now + 20;
    if (now < hilog_next_tick)
        return;
    hilog_next_tick = now + 10;

    if (hilog_own_pid > 0) {
        int st = 0;
        pid_t r = waitpid(hilog_own_pid, &st, WNOHANG);
        if (r == hilog_own_pid || (r < 0 && errno == ECHILD)) {
            klog("hilog: standalone hilogd pid=%d exited code=%d signal=%d restarts=%d",
                 (int)hilog_own_pid, WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                 WIFSIGNALED(st) ? WTERMSIG(st) : 0, hilog_own_restarts);
            hilog_own_pid = 0;
        }
    }

    char line[1024];
    int procs = 0;
    int healthy = hilog_probe(line, sizeof line, &procs);
    if (strcmp(line, hilog_last_line) != 0 || now >= hilog_next_beat) {
        klog("%s", line);
        snprintf(hilog_last_line, sizeof hilog_last_line, "%s", line);
        hilog_next_beat = now + 120;
    }

    long elapsed = rendsup_boot_at ? now - rendsup_boot_at : 0;
    if (!healthy && procs == 0 && hilog_own_pid <= 0 && elapsed >= 45) {
        if (++hilog_bad_streak >= 3) {
            hilog_bad_streak = 0;
            hilog_spawn_fallback();
        }
    } else {
        hilog_bad_streak = 0;
    }
}

/* Append this renderer's own HiLog lines to render-direct.log.  The renderer
 * logs through libhilog, so its initialisation/EGL errors land in hilogd's
 * ring, not on stderr; "hilog -x -P <pid>" pulls exactly those lines out. */
static pid_t rendsup_dump_pid;
/* b349-logprobe: dump accounting for the log probe line in paramd.log. */
static unsigned rendsup_dump_runs;
static unsigned rendsup_dump_skips;

static void rendsup_reap_dump(void)
{
    if (rendsup_dump_pid > 0) {
        int st = 0;
        pid_t r = waitpid(rendsup_dump_pid, &st, WNOHANG);
        if (r == rendsup_dump_pid || (r < 0 && errno == ECHILD))
            rendsup_dump_pid = 0;
    }
}

static void rendsup_dump_hilog(pid_t pid, const char *why)
{
    if (pid <= 0)
        return;
    rendsup_reap_dump();
    if (rendsup_dump_pid > 0) {
        rendsup_dump_skips++;
        return;
    }
    int ce = hilog_connect_errno();
    if (ce != 0) {
        klog("rendsup: hilog dump pid=%d skipped (connect errno=%d)", (int)pid, -ce);
        return;
    }
    pid_t p = fork();
    if (p < 0) {
        klog("rendsup: hilog dump fork failed errno=%d", errno);
        return;
    }
    if (p == 0) {
        alarm(10);
        int fd = open_log_file("render-direct.log", 0);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        int nfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (nfd >= 0) {
            dup2(nfd, 0);
            if (nfd > 0)
                close(nfd);
        }
        char ps[32];
        snprintf(ps, sizeof ps, "%d", (int)pid);
        /* The exit dump used to end mid-line, so run it once more after the
         * renderer is fully gone: the tail line then has time to flush. */
        int tries = (why && why[0] == 'e') ? 2 : 1;
        for (int i = 0; i < tries; i++) {
            if (i) {
                sleep(2);
                dprintf(1, "\n==== rendsup: hilog dump pid=%d (exit retry) ====\n", (int)pid);
            } else {
                dprintf(1, "\n==== rendsup: hilog dump pid=%d (%s) ====\n", (int)pid, why);
            }
            pid_t q = fork();
            if (q == 0) {
                execl("/system/bin/hilog", "hilog", "-x", "-P", ps, (char *)NULL);
                dprintf(2, "rendsup: hilog exec failed errno=%d (%s)\n", errno, strerror(errno));
                _exit(127);
            }
            if (q > 0) {
                int qs;
                waitpid(q, &qs, 0);
            } else {
                dprintf(1, "rendsup: hilog retry fork failed errno=%d\n", errno);
                break;
            }
        }
        _exit(0);
    }
    rendsup_dump_pid = p;
    rendsup_dump_runs++;
}

/* ----------------------------------------------------------------------
 * Live renderer log probe (b349-logprobe).
 *
 * The metadata copy of /data/harmony-logs/render-direct.log is the only full renderer log,
 * but collect_dev_logs used to run from the poll-timeout branch only and a
 * busy parameter socket starved it: the file froze at the last idle window
 * (12:41:19.424 in the b347 boot, in the middle of the first hilog dump)
 * while the renderer kept running.  The collector now runs every second, and
 * this probe mirrors the *live* /dev file's size and last two lines straight
 * into paramd.log (i.e. /dev/kmsg), so the renderer's latest state is
 * readable even when the metadata copy is stale, capped or out of space.
 * ---------------------------------------------------------------------- */
static void rendsup_tail_summary(const char *path, char *out, size_t cap, long *size_out)
{
    out[0] = 0;
    if (size_out)
        *size_out = -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        long size = (long)st.st_size;
        if (size_out)
            *size_out = size;
        long want = size < 768 ? size : 768;
        if (lseek(fd, size - want, SEEK_SET) == size - want) {
            char buf[769];
            ssize_t n = read(fd, buf, (size_t)want);
            if (n > 0) {
                buf[n] = 0;
                ssize_t e = n;
                while (e > 0 && (buf[e - 1] == '\n' || buf[e - 1] == '\r' ||
                                 buf[e - 1] == ' ' || buf[e - 1] == '\t'))
                    e--;
                ssize_t s = e;
                int lines = 0;
                while (s > 0) {
                    if (buf[s - 1] == '\n' && ++lines == 2)
                        break;
                    s--;
                }
                size_t o = 0;
                for (ssize_t i = s; i < e && o + 1 < cap; i++) {
                    unsigned char c = (unsigned char)buf[i];
                    char show = (c == '\n' || c == '\r' || c == '\t') ? ' ' : (char)c;
                    if ((unsigned char)show < 0x20 || show == 0x7f)
                        show = '.';
                    if (o == 0 && show == ' ')
                        continue;
                    out[o++] = show;
                }
                out[o] = 0;
            }
        }
    }
    close(fd);
}

static void rendsup_probe_tick(long now)
{
    if (rendsup.pid <= 0) {
        rendsup_probe_next = 0;
        return;
    }
    if (!rendsup_probe_next)
        rendsup_probe_next = now + 3;
    if (now < rendsup_probe_next)
        return;
    rendsup_probe_next = now + 10;
    long dsize = -1, csize = -1;
    char tail[240];
    rendsup_tail_summary(RENDSUP_LOG, tail, sizeof tail, &dsize);
    struct stat cst;
    if (stat(RENDSUP_CRASH_LOG, &cst) == 0)
        csize = (long)cst.st_size;
    long delta = (rendsup_probe_size >= 0 && dsize >= rendsup_probe_size)
                     ? dsize - rendsup_probe_size : dsize;
    if (dsize != rendsup_probe_size || strcmp(tail, rendsup_probe_tail) ||
        now >= rendsup_probe_beat + 60) {
        klog("rendsup: logprobe pid=%d up=%lds direct=%ld(+%ld) crash=%ld "
             "dumps=%u skip=%u tail=\"%s\"",
             (int)rendsup.pid, now - rendsup.started, dsize, delta, csize,
             rendsup_dump_runs, rendsup_dump_skips, tail);
        rendsup_probe_size = dsize;
        rendsup_probe_beat = now;
        snprintf(rendsup_probe_tail, sizeof rendsup_probe_tail, "%s", tail);
    }
}

/* What the renderer is doing right now, without relying on its own logs:
 * main-thread state/wchan, the thread list (names + wchan) and whether it
 * holds /dev/dri/card0 open.  RSUniRenderThread in task/<tid>/comm means it
 * got past RenderProcessManagerInit; a blocked thread shows in its wchan. */
static void rendsup_proc_probe(long now)
{
    static long next;
    if (rendsup.pid <= 0) {
        next = 0;
        return;
    }
    if (!next)
        next = now + 8;
    if (now < next)
        return;
    next = now + 20;
    int pid = (int)rendsup.pid;
    char p[80], state = '?';
    snprintf(p, sizeof p, "/proc/%d/stat", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char sbuf[2048];
        ssize_t n = read(fd, sbuf, sizeof sbuf - 1);
        close(fd);
        if (n > 0) {
            sbuf[n] = 0;
            char *rp = strrchr(sbuf, ')');
            if (rp && rp[1] == ' ')
                state = rp[2];
        }
    }
    int threads = -1;
    long rss = -1;
    snprintf(p, sizeof p, "/proc/%d/status", pid);
    FILE *f = fopen(p, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "Threads:", 8))
                threads = atoi(line + 8);
            else if (!strncmp(line, "VmRSS:", 6))
                rss = atol(line + 6);
        }
        fclose(f);
    }
    char wchan[64] = "-";
    snprintf(p, sizeof p, "/proc/%d/wchan", pid);
    fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, wchan, sizeof wchan - 1);
        close(fd);
        if (n > 0) {
            wchan[n] = 0;
            char *nl = strpbrk(wchan, "\r\n");
            if (nl)
                *nl = 0;
        } else {
            wchan[0] = 0;
        }
    }
    char th[300];
    th[0] = 0;
    snprintf(p, sizeof p, "/proc/%d/task", pid);
    DIR *d = opendir(p);
    int tcount = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && tcount < 8) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9')
                continue;
            int tid = atoi(e->d_name);
            char comm[32] = "?";
            char tw[48] = "-";
            char q[96];
            snprintf(q, sizeof q, "/proc/%d/task/%d/comm", pid, tid);
            int cf = open(q, O_RDONLY | O_CLOEXEC);
            if (cf >= 0) {
                ssize_t n = read(cf, comm, sizeof comm - 1);
                close(cf);
                if (n > 0) {
                    comm[n] = 0;
                    char *nl = strpbrk(comm, "\r\n");
                    if (nl)
                        *nl = 0;
                }
            }
            snprintf(q, sizeof q, "/proc/%d/task/%d/wchan", pid, tid);
            int wf = open(q, O_RDONLY | O_CLOEXEC);
            if (wf >= 0) {
                ssize_t n = read(wf, tw, sizeof tw - 1);
                close(wf);
                if (n > 0) {
                    tw[n] = 0;
                    char *nl = strpbrk(tw, "\r\n");
                    if (nl)
                        *nl = 0;
                }
            }
            size_t o = strlen(th);
            snprintf(th + o, sizeof th - o, "%s%d:%s:%s", o ? "," : "",
                     tid, comm, tw);
            tcount++;
        }
        closedir(d);
    }
    int dri = 0, total = 0;
    snprintf(p, sizeof p, "/proc/%d/fd", pid);
    d = opendir(p);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.')
                continue;
            char q[320], tgt[160];
            snprintf(q, sizeof q, "/proc/%d/fd/%s", pid, e->d_name);
            ssize_t n = readlink(q, tgt, sizeof tgt - 1);
            if (n <= 0)
                continue;
            tgt[n] = 0;
            total++;
            if (strstr(tgt, "card0") || strstr(tgt, "/dri"))
                dri++;
        }
        closedir(d);
    }
    klog("rendsup: procinfo pid=%d state=%c threads=%d rss=%ldKB wchan=%s "
         "dri_fds=%d fds=%d", pid, state, threads, rss, wchan, dri, total);
    klog("rendsup: threads pid=%d %s", pid, th);
}

static void rendsup_state_write(void)
{
    long now = mono_sec();
    char b[512];
    int n = snprintf(b, sizeof b,
        "build=%s elapsed=%lds gate=%d pid=%d up=%lds restarts=%d "
        "last=%d/%d last_life=%lds foreign=%d log=%s\n",
        KPAD_BUILD_ID,
        rendsup_boot_at ? now - rendsup_boot_at : -1,
        hdfsup_gate,
        (int)rendsup.pid,
        rendsup.pid ? now - rendsup.started : -1,
        rendsup.restarts, rendsup.last_signal, rendsup.last_code,
        rendsup.last_life, rendsup_foreign, RENDSUP_LOG);
    if (n < 0)
        return;
    if (n > (int)sizeof b - 1)
        n = (int)sizeof b - 1;
    int fd = open("/dev/rendsup.state", O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        if (write(fd, b, (size_t)n) < 0) { }
        close(fd);
    }
}

#define KPAD_MESA_SOFT_FLAG "/data/service/el1/public/kpad/mesa_soft"
#define KPAD_MESA26_1_DIR "/system/lib64/kpad-mesa-26.1"
#define KPAD_MESA26_3_DIR "/system/lib64/kpad-mesa-26.3"

static int
gpu_panfrost_ready(void)
{
    const char *e;

    if (gpu_egl_ok != 1)
        return 0;
    if (access(KPAD_MESA_SOFT_FLAG, F_OK) == 0)
        return 0;
    if (access("/data/service/el1/public/kpad/no_gpu", F_OK) == 0)
        return 0;
    if (access("/dev/mali0", R_OK | W_OK) != 0)
        return 0;
    if (access(KPAD_MESA26_3_DIR "/libEGL_impl.so", R_OK) != 0)
        return 0;
    e = getenv("OHOS_MESA_SOFTWARE");
    if (e && *e && strcmp(e, "0") != 0)
        return 0;
    return 1;
}

static const char *
gpu_soft_reason(void)
{
    const char *e;
    if (access(KPAD_MESA_SOFT_FLAG, F_OK) == 0)
        return "mesa_soft";
    if (access("/data/service/el1/public/kpad/no_gpu", F_OK) == 0)
        return "no_gpu";
    e = getenv("OHOS_MESA_SOFTWARE");
    if (e && *e && strcmp(e, "0") != 0)
        return "OHOS_MESA_SOFTWARE";
    if (access(KPAD_MESA26_3_DIR "/libEGL_impl.so", R_OK) != 0)
        return "mesa26.3_missing";
    if (access("/dev/mali0", R_OK | W_OK) != 0)
        return "mali0_not_openable";
    if (gpu_fallback_reason[0])
        return gpu_fallback_reason;
    if (gpu_egl_ok == 0)
        return "egl_probe_failed";
    return "egl_probe_not_run";
}

/* Apply the Mesa environment for one child.  soft=1 is the old b412..b418
 * softpipe/kms_swrast mode; soft=0 is Mesa 26.3 Panfrost over /dev/mali0. */
static void
gpu_mesa_env(int soft)
{
    if (soft) {
        setenv("OHOS_MESA_SOFTWARE", "1", 1);
        unsetenv("OHOS_MESA_PANFROST");
        unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
        unsetenv("PAN_KMOD_RESTRICT_TO_BACKENDS");
        unsetenv("PANFROST_KBASE_DEVICE");
        unsetenv("PANVK_KBASE_DEVICE");
        unsetenv("PANFROST_KBASE_DVFS");
        unsetenv("PANVK_KBASE_DVFS");
    } else {
        unsetenv("OHOS_MESA_SOFTWARE");
        setenv("OHOS_MESA_PANFROST", "1", 1);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "panfrost", 1);
        setenv("PAN_KMOD_RESTRICT_TO_BACKENDS", "kbase", 1);
        setenv("PANFROST_KBASE_DEVICE", "/dev/mali0", 1);
        setenv("PANVK_KBASE_DEVICE", "/dev/mali0", 1);
        setenv("PANFROST_KBASE_DVFS", "off", 1);
        unsetenv("PANVK_KBASE_DVFS");
    }
    unsetenv("GALLIUM_DRIVER");
    unsetenv("LIBGL_ALWAYS_SOFTWARE");
}

static pid_t rendsup_spawn(void)
{
    int soft = !gpu_panfrost_ready();
    const char *why = soft ? gpu_soft_reason() : "egl_probe_panfrost";
    pid_t pid = fork();
    if (pid < 0) {
        klog("rendsup: fork failed errno=%d", errno);
        return -1;
    }
    if (pid == 0) {
        /* Own session: init's process group and its sandbox process do not
         * contain us, so a group kill aimed at init's old instance misses. */
        setsid();
        int fd = open(RENDSUP_LOG, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        int nfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (nfd >= 0) {
            dup2(nfd, 0);
            if (nfd > 0)
                close(nfd);
        }
        setenv("LD_PRELOAD", RENDSUP_PRELOAD, 1);
        /* b420: dual Mesa.  soft -> top-level old 26.1 (kms_swrast softpipe);
         * panfrost -> 26.3 dir first in LD_LIBRARY_PATH (the OHOS libEGL.so
         * wrapper dlopens libEGL_impl.so by bare name, so LD path selects it). */
        gpu_mesa_env(soft);
        if (soft)
            setenv("LD_LIBRARY_PATH", RENDSUP_LDPATH, 1);
        else
            setenv("LD_LIBRARY_PATH", KPAD_MESA26_3_DIR ":" RENDSUP_LDPATH, 1);
        setenv("PATH", "/system/bin:/vendor/bin:/bin", 1);
        dprintf(2, "\n==== rendsup: direct %s pid=%d uid=%d euid=%d preload=%s "
                   "ldpath=%s crashlog=%s gpu=%s mesa=%s reason=%s ====\n",
                RENDSUP_BIN, (int)getpid(), (int)getuid(), (int)geteuid(),
                RENDSUP_PRELOAD, soft ? RENDSUP_LDPATH : KPAD_MESA26_3_DIR ":" RENDSUP_LDPATH,
                RENDSUP_CRASH_LOG, soft ? "softpipe" : "panfrost",
                soft ? "26.1" : "26.3", why);
        {
            const char *v[] = { "phone", "tablet", "default" };
            for (unsigned i = 0; i < 3; i++) {
                char pth[160];
                snprintf(pth, sizeof pth,
                         "/system/variant/%s/base/etc/graphic/graphic_config.xml", v[i]);
                int rc = access(pth, R_OK);
                dprintf(2, "rendsup: variant probe %s rc=%d errno=%d\n",
                        pth, rc, rc ? errno : 0);
            }
        }
        execl(RENDSUP_BIN, "/system/bin/render_service", NULL);
        dprintf(2, "rendsup: exec %s failed errno=%d (%s)\n",
                RENDSUP_BIN, errno, strerror(errno));
        _exit(127);
    }
    rendsup.pid = pid;
    rendsup.started = mono_sec();
    rendsup.last_dump = 0;
    rendsup_probe_next = 0;
    rendsup_probe_size = -1;
    rendsup_probe_tail[0] = 0;
    if (soft)
        klog("rendsup: gpu fallback -> mesa26.1 softpipe reason=%s", why);
    else
        klog("rendsup: gpu mode=mesa26.3-panfrost reason=%s", why);
    klog("rendsup: started render_service pid=%d direct %s gpu=%s mesa=%s (root, outside init's sandbox)",
         (int)pid, RENDSUP_BIN, soft ? "softpipe" : "panfrost", soft ? "26.1" : "26.3");
    return pid;
}

static void rendsup_tick(void)
{
    long now = mono_sec();
    if (!rendsup_next_tick)
        rendsup_next_tick = now;
    if (now < rendsup_next_tick)
        return;
    rendsup_next_tick = now + 1;
    rendsup_reap_dump();

    /* 1. reap every second: exit code/signal, lifetime, restart counter */
    if (rendsup.pid > 0) {
        int st = 0;
        pid_t r = waitpid(rendsup.pid, &st, WNOHANG);
        if (r == 0) {
            /* Alive: pull the renderer's own HiLog lines out of the ring
             * early and often enough that its first initialisation lines are
             * not evicted before the 21 s exit. */
            long dump_period = (now - rendsup.started < 60) ? 8 : 20;
            if (now - rendsup.started >= 3 &&
                (rendsup.last_dump == 0 || now - rendsup.last_dump >= dump_period)) {
                rendsup.last_dump = now;
                rendsup_dump_hilog(rendsup.pid, "running");
            }
        } else if (r < 0 && errno != ECHILD) {
            klog("rendsup: waitpid pid=%d errno=%d", (int)rendsup.pid, errno);
        } else {
            pid_t dead = rendsup.pid;
            long life = now - rendsup.started;
            rendsup.pid = 0;
            rendsup.last_life = life;
            rendsup.restarts++;
            if (r == dead && WIFSIGNALED(st)) {
                int sig = WTERMSIG(st);
                rendsup.last_signal = sig;
                rendsup.last_code = -1;
                const char *origin = "unknown_sender";
                if (sig == 9)
                    origin = "EXTERNAL(not paramd)";
                else if (sig == 11 || sig == 4 || sig == 6 || sig == 7 || sig == 8)
                    origin = "self_crash";
                klog("rendsup: render_service pid=%d died signal=%d life=%lds "
                     "restarts=%d kill_origin=%s",
                     (int)dead, sig, life, rendsup.restarts, origin);
                /* b419: a Panfrost self-crash must not crash-loop the UI. */
                if (gpu_egl_ok == 1 &&
                    (sig == 4 || sig == 6 || sig == 7 || sig == 8 || sig == 11)) {
                    gpu_egl_ok = 0;
                    snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason,
                             "renderer_self_crash_sig%d", sig);
                    klog("rendsup: gpu fallback -> mesa26.1 softpipe reason=%s",
                         gpu_fallback_reason);
                }
                if (sig == 9)
                    hdfsup_kmsg_scan("render_service");
            } else if (r == dead) {
                rendsup.last_signal = 0;
                rendsup.last_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
                klog("rendsup: render_service pid=%d exited code=%d life=%lds restarts=%d",
                     (int)dead, rendsup.last_code, life, rendsup.restarts);
                if (rendsup.last_code == 195)
                    klog("rendsup: render_service pid=%d exited 195 = segvguard "
                         "captured a fatal signal; report in %s (collected to "
                         "/metadata/gsi/dsu/logs/render-crash.log)",
                         (int)dead, RENDSUP_CRASH_LOG);
                if (gpu_egl_ok == 1 &&
                    (rendsup.last_code == 195 ||
                     (rendsup.last_code != 0 && life < 60))) {
                    gpu_egl_ok = 0;
                    snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason,
                             "renderer_exit_%d", rendsup.last_code);
                    klog("rendsup: gpu fallback -> mesa26.1 softpipe reason=%s "
                         "(code=%d life=%lds)", gpu_fallback_reason,
                         rendsup.last_code, life);
                }
            } else {
                klog("rendsup: render_service pid=%d vanished (no child) restarts=%d",
                     (int)dead, rendsup.restarts);
            }
            /* Last look at the dead renderer's HiLog lines. */
            rendsup_dump_hilog(dead, "exit");
            /* Short lives back off 2 s -> 30 s; anything that lived 5 s was
             * past its startup phase and is restarted at once. */
            long wait = 1;
            if (life < 5) {
                wait = 2L * rendsup.restarts;
                if (wait > 30)
                    wait = 30;
            }
            rendsup.next_try = now + wait;
            klog("rendsup: next start in %lds", wait);
            rendsup_state_write();
        }
    }

    /* 2. arm: /system mounted (renderer + preloads visible), 60 s since
     * paramd started and the hdfsup gate open (composer/allocator alive).
     * If the gate never opens, start anyway after RENDSUP_GATE_WAIVER so the
     * renderer's own stderr records what is missing instead of silence. */
    long elapsed = rendsup_boot_at ? now - rendsup_boot_at : 0;
    int have_bin = access(RENDSUP_BIN, X_OK) == 0;
    int have_preload = access("/system/lib64/libsegvguard.so", R_OK) == 0 &&
                       access("/system/lib64/libsamgr_desktop_bridge.so", R_OK) == 0 &&
                       access("/system/lib64/libop13compat.so", R_OK) == 0 &&
                       access("/system/lib64/libatokenhook.so", R_OK) == 0;
    int gate_open = hdfsup_gate == 1;
    int ready = have_bin && have_preload && elapsed >= RENDSUP_ARM_SECONDS &&
                (gate_open || elapsed >= RENDSUP_GATE_WAIVER);
    if (ready != rendsup_ready) {
        rendsup_ready = ready;
        rendsup.gate_waived = ready && !gate_open;
        klog("rendsup: ready=%d bin=%d preload=%d elapsed=%lds hdfsup_gate=%d gate_waived=%d",
             ready, have_bin, have_preload, elapsed, gate_open, rendsup.gate_waived);
        rendsup_state_write();
    }
    if (!ready)
        return;

    /* 3. is init's own (sandboxed) instance still around?  Logged on change. */
    if (now >= rendsup_next_foreign) {
        rendsup_next_foreign = now + 20;
        int ppid = 0;
        int fp = proc_foreign_cmdline("render_service", &ppid, rendsup.pid, 0);
        if (fp != rendsup_foreign) {
            rendsup_foreign = fp;
            if (fp)
                klog("rendsup: FOREIGN render_service pid=%d ppid=%d still running (init instance?)",
                     fp, ppid);
            else
                klog("rendsup: no foreign render_service any more");
            rendsup_state_write();
        }
    }

    /* 4. start what is missing and not backing off */
    if (rendsup.pid <= 0 && now >= rendsup.next_try) {
        join_init_ns();
        if (rendsup_spawn() < 0)
            rendsup.next_try = now + 5;
        else
            rendsup_state_write();
    }

    /* 5. heartbeat: uptime makes a silent-but-alive renderer visible too */
    if (now >= rendsup_next_heartbeat) {
        rendsup_next_heartbeat = now + 30;
        klog("rendsup: alive pid=%d up=%lds restarts=%d last=%d/%d foreign=%d log=%s",
             (int)rendsup.pid,
             rendsup.pid ? now - rendsup.started : -1,
             rendsup.restarts, rendsup.last_signal, rendsup.last_code,
             rendsup_foreign, RENDSUP_LOG);
        rendsup_state_write();
    }

    /* 6. mirror the live renderer log into paramd.log (see probe above) */
    rendsup_probe_tick(now);
    rendsup_proc_probe(now);
}

/* b365: /dev is a tmpfs and ueventd creates (and recreates) its nodes after
 * PID1's one-shot chmod.  ueventd crashes on this kernel before applying
 * /system/etc/ueventd.config, so every new node is born 0600 root:root and the
 * AppSpawn children get EACCES on open("/dev/urandom").  Re-apply the safe
 * modes every tick; record the first state and every repair so the next boot
 * proves that the nodes really change behind our back. */
static void dev_perms_tick(void)
{
    static const char *nodes[] = { "/dev/null", "/dev/zero", "/dev/full",
                                   "/dev/random", "/dev/urandom", "/dev/tty" };
    static int first_ok[6], missing_logged[6];
    static long next_missing_log[6];
    long now = mono_sec();
    for (size_t i = 0; i < sizeof nodes / sizeof nodes[0]; i++) {
        struct stat st;
        if (stat(nodes[i], &st)) {
            if (!missing_logged[i] || now >= next_missing_log[i]) {
                klog("dev_perms: %s stat failed errno=%d", nodes[i], errno);
                missing_logged[i] = 1;
                next_missing_log[i] = now + 60;
            }
            continue;
        }
        missing_logged[i] = 0;
        unsigned old = (unsigned)(st.st_mode & 07777);
        unsigned old_uid = (unsigned)st.st_uid, old_gid = (unsigned)st.st_gid;
        if (old == 0666 && old_uid == 0 && old_gid == 0) {
            if (!first_ok[i]) {
                klog("dev_perms: %s mode=%04o uid=%u gid=%u ok (first tick)",
                     nodes[i], old, old_uid, old_gid);
                first_ok[i] = 1;
            }
            continue;
        }
        int crc = 0, mrc = 0, c_errno = 0, m_errno = 0;
        if (old_uid != 0 || old_gid != 0) {
            if (chown(nodes[i], 0, 0)) { crc = -1; c_errno = errno; }
        }
        if (old != 0666) {
            if (chmod(nodes[i], 0666)) { mrc = -1; m_errno = errno; }
        }
        struct stat after;
        int arc = stat(nodes[i], &after);
        klog("dev_perms: %s mode=%04o uid=%u gid=%u repaired chown=%d(%d) chmod=%d(%d) "
             "after=%s mode=%04o uid=%u gid=%u",
             nodes[i], old, old_uid, old_gid, crc, c_errno, mrc, m_errno,
             arc ? "stat-failed" : "ok",
             arc ? 0 : (unsigned)(after.st_mode & 07777), arc ? 0 : (unsigned)after.st_uid,
             arc ? 0 : (unsigned)after.st_gid);
    }
}

/* b420: MTK GPU node.  b417 used (10 << 8) | 283, which is the legacy
 * 8-bit dev_t encoding: minor 283 is 0x11b, so that produces 11:27 and open()
 * returns ENXIO.  Use makedev(10, 283), and once per 5 s verify the node
 * against /sys/class/misc/mali0/dev (kbase may be loaded by the host kernel);
 * rebuild it if the minor/major differ. */
static void mali_node_tick(void)
{
    static long next;
    static int logged_ok;
    long now = mono_sec();
    if (now < next)
        return;
    next = now + 5;

    unsigned maj = 10, min = 283;
    const char *src = "default";
    FILE *f = fopen("/sys/class/misc/mali0/dev", "r");
    if (f) {
        unsigned a = 0, b = 0;
        if (fscanf(f, "%u:%u", &a, &b) == 2) {
            maj = a;
            min = b;
            src = "sysfs";
        }
        fclose(f);
    }

    struct stat st;
    int have = (stat("/dev/mali0", &st) == 0);
    dev_t want = makedev(maj, min);
    if (have && S_ISCHR(st.st_mode) && st.st_rdev == want) {
        if ((st.st_mode & 0777) != 0666)
            (void)chmod("/dev/mali0", 0666);
        if (!logged_ok) {
            klog("mali0: node %u:%u matches %s", maj, min, src);
            logged_ok = 1;
        }
        return;
    }
    int omaj = have ? (int)major(st.st_rdev) : -1;
    int omin = have ? (int)minor(st.st_rdev) : -1;
    if (have && unlink("/dev/mali0") != 0) {
        klog("mali0: unlink failed errno=%d (old=%d:%d want=%u:%u)",
             errno, omaj, omin, maj, min);
        return;
    }
    if (mknod("/dev/mali0", S_IFCHR | 0666, want) != 0) {
        klog("mali0: mknod %u:%u failed errno=%d (old=%d:%d)",
             maj, min, errno, omaj, omin);
        return;
    }
    (void)chmod("/dev/mali0", 0666);
    logged_ok = 1;
    klog("mali0: node %u:%u created/rebuilt from %s (old=%d:%d)",
         maj, min, src, omaj, omin);
}

/* b383: the donor display-buffer gralloc backend opens its DMA-BUF heaps by
 * Huawei names.  Its default is "system_heap" (/dev/dma_heap/system_heap) and
 * the "system heap right" path special-cases "system_heap2" by opening
 * /dev/system_heap2 directly.  Neither name exists in this kernel, which only
 * registers system, system-uncached, mtk_mm, mtk_mm-uncached and mtk_slc.
 * Every AllocMem therefore failed (BufferQueue AllocBuffer 50007000 / Fail to
 * map Buffer[1880 3008] -> Mesa could not dequeue the screen window buffer ->
 * SwapBuffers EGL_BAD_SURFACE -> CreateLayer consume buffer failed -> the
 * composer never got a layer).  Alias those names onto the kernel's normal
 * system heap before paramd starts allocator_host. */
static int heap_dev_from_file(const char *path, int *maj, int *min)
{
    FILE *f = fopen(path, "r");
    int a = 0, b = 0;
    if (!f)
        return -1;
    int n = fscanf(f, "%d:%d", &a, &b);
    fclose(f);
    if (n != 2)
        return -1;
    *maj = a;
    *min = b;
    return 0;
}

static void ensure_heap_node(const char *path, int maj, int min)
{
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISCHR(st.st_mode))
            return;
        (void)unlink(path);
    }
    if (mknod(path, S_IFCHR | 0666, makedev(maj, min)) == 0)
        (void)chmod(path, 0666);
    else
        klog("dma_heap: mknod %s failed errno=%d", path, errno);
}

/* b404/b405: dump every input device's identity, properties and ABS table by
 * opening /dev/input/eventN and asking the kernel (EVIOCGNAME/PHYS/UNIQ/GID/
 * PROP/BIT/ABS).  b404 read sysfs, but this kernel exposes neither "absinfo"
 * nor "capabilities/prop", so min/max and INPUT_PROP_DIRECT were unknown.
 * The ioctl dump prints prop bits (0x1 = INPUT_PROP_DIRECT) and per-axis
 * min/max/fuzz/res; it is the same table libkpad_input_compat.so sees. */
struct kpad_abs_line { char buf[384]; int len; };

static void abs_append(struct kpad_abs_line *l, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int room = (int)sizeof l->buf - l->len - 1;
    if (room > 8) {
        int n = vsnprintf(l->buf + l->len, (size_t)room, fmt, ap);
        if (n > 0) l->len += n < room ? n : room - 1;
    }
    va_end(ap);
}

static void input_ioctl_caps(const char *node, const char *evname)
{
    int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        klog("input-cap: %s open failed errno=%d", evname, errno);
        return;
    }
    char name[96] = {0}, phys[96] = {0}, uniq[64] = {0};
    struct input_id id;
    memset(&id, 0, sizeof id);
    uint8_t props[((INPUT_PROP_MAX / 8) + 1)];
    uint8_t absbits[((ABS_MAX / 8) + 1)];
    uint8_t keybits[((KEY_MAX / 8) + 1)];
    memset(props, 0, sizeof props);
    memset(absbits, 0, sizeof absbits);
    memset(keybits, 0, sizeof keybits);
    (void)ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
    (void)ioctl(fd, EVIOCGPHYS(sizeof phys - 1), phys);
    (void)ioctl(fd, EVIOCGUNIQ(sizeof uniq - 1), uniq);
    (void)ioctl(fd, EVIOCGID, &id);
    (void)ioctl(fd, EVIOCGPROP(sizeof props), props);
    (void)ioctl(fd, EVIOCGBIT(EV_ABS, sizeof absbits), absbits);
    (void)ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybits), keybits);
    /* b406 (WP4, read-only): which key codes this node reports.  event0 is
     * gpio-keys (volume down 114 etc.), event1 mtk-pmic-keys (power 116). */
    if (strcmp(evname, "event2") == 0 || strcmp(evname, "event3") == 0 ||
        strcmp(evname, "event4") == 0 || strcmp(evname, "event5") == 0) {
        /* only the touch/pen nodes also have EV_KEY (BTN_TOUCH etc.) */
    }
    int nkeys = 0;
    for (unsigned k = 0; k <= KEY_MAX; k++)
        if ((keybits[k / 8] >> (k % 8)) & 1) nkeys++;
    klog("input-cap: %s keys=%d vol_down(114)=%d vol_up(115)=%d power(116)=%d",
         evname, nkeys,
         (keybits[114 / 8] >> (114 % 8)) & 1,
         (keybits[115 / 8] >> (115 % 8)) & 1,
         (keybits[116 / 8] >> (116 % 8)) & 1);
    unsigned long pmask = 0;
    for (unsigned i = 0; i < sizeof props * 8; i++)
        if ((props[i / 8] >> (i % 8)) & 1) pmask |= 1UL << i;
    klog("input-cap: %s node=%s name=%s phys=%s uniq=%s id=%04x:%04x:%04x:%04x props=0x%lx direct=%d",
         evname, node, name[0] ? name : "?", phys[0] ? phys : "-", uniq[0] ? uniq : "-",
         id.bustype, id.vendor, id.product, id.version, pmask,
         (pmask & (1UL << INPUT_PROP_DIRECT)) ? 1 : 0);
    struct kpad_abs_line line;
    memset(&line, 0, sizeof line);
    for (unsigned code = 0; code <= ABS_MAX; code++) {
        if (!((absbits[code / 8] >> (code % 8)) & 1)) continue;
        struct input_absinfo ai;
        memset(&ai, 0, sizeof ai);
        if (ioctl(fd, EVIOCGABS(code), &ai) != 0) {
            abs_append(&line, " 0x%x:ERR(%d)", code, errno);
            continue;
        }
        abs_append(&line, " 0x%x[%d..%d f%d r%d]", code, ai.minimum, ai.maximum, ai.fuzz, ai.resolution);
    }
    klog("input-cap: %s abs:%s", evname, line.len ? line.buf : " (none)");
    close(fd);
}

static void input_caps_tick(void)
{
    static int done;
    long now = mono_sec();
    if (done || now < 8) return;
    DIR *d = opendir("/dev/input");
    if (!d) return;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "event", 5) || e->d_name[5] < '0' || e->d_name[5] > '9') continue;
        if (n >= 8) break;
        char node[96];
        snprintf(node, sizeof node, "/dev/input/%s", e->d_name);
        input_ioctl_caps(node, e->d_name);
        n++;
    }
    closedir(d);
    if (n) done = 1;
}

/* b393: /dev is a tmpfs and ueventd crashes before applying ueventd.config, so
 * MMI (uid 6696, gid input) never sees the touchscreen.  Only the key nodes the
 * kernel/devtmpfs left behind exist in /dev/input; every input device the
 * driver registered is visible only in /sys/class/input/eventN.  MMI's
 * HotplugDetector walks /dev/input and hands each node to
 * libinput_path_add_device, so recreating the nodes from the sysfs "dev" and
 * "name" files -- with the mode ueventd.config specifies
 * (/dev/input/event* 0660 0 input, input gid 6696) -- lets the touch device be
 * picked up.  Run before MMI starts and on every tick for late devices. */
static void input_name_of(const char *path, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    if (fgets(out, (int)n, f)) {
        size_t l = strlen(out);
        while (l && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' '))
            out[--l] = 0;
    }
    fclose(f);
}

static void dev_input_tick(void)
{
    static long fail_log_at;
    static int last_ready = -1, last_created = -1, last_repaired = -1;
    long now = mono_sec();
    if (mkdir("/dev/input", 0755) && errno != EEXIST) {
        if (now >= fail_log_at) {
            klog("dev/input: mkdir failed errno=%d", errno);
            fail_log_at = now + 30;
        }
        return;
    }
    struct stat dst;
    if (stat("/dev/input", &dst) == 0 &&
        (dst.st_uid != 0 || dst.st_gid != 6696 || (dst.st_mode & 07777) != 0755)) {
        (void)chown("/dev/input", 0, 6696);
        (void)chmod("/dev/input", 0755);
    }
    DIR *sd = opendir("/sys/class/input");
    if (!sd) {
        if (now >= fail_log_at) {
            klog("dev/input: /sys/class/input unreadable errno=%d", errno);
            fail_log_at = now + 30;
        }
        return;
    }
    int ready = 0, created = 0, repaired = 0, failed = 0;
    struct dirent *de;
    while ((de = readdir(sd)) != NULL) {
        if (strncmp(de->d_name, "event", 5) || de->d_name[5] < '0' || de->d_name[5] > '9')
            continue;
        char devfile[128], namefile[128], node[128], name[96];
        snprintf(devfile, sizeof devfile, "/sys/class/input/%s/dev", de->d_name);
        snprintf(namefile, sizeof namefile, "/sys/class/input/%s/name", de->d_name);
        snprintf(node, sizeof node, "/dev/input/%s", de->d_name);
        int maj = 0, min = 0;
        if (heap_dev_from_file(devfile, &maj, &min) != 0)
            continue;
        input_name_of(namefile, name, sizeof name);
        if (!name[0]) {
            /* b395: /sys/class/input/eventN/name does not exist on this
             * kernel; the device name lives one level down.  The node is
             * created from dev either way, but the log should say
             * NVTCapacitiveTouchScreen instead of name=?. */
            char devname[160];
            snprintf(devname, sizeof devname, "/sys/class/input/%s/device/name", de->d_name);
            input_name_of(devname, name, sizeof name);
        }
        struct stat st;
        if (stat(node, &st) != 0) {
            if (mknod(node, S_IFCHR | 0666, makedev(maj, min)) == 0) {
                (void)chown(node, 0, 6696);
                (void)chmod(node, 0666);
                klog("dev/input: %s=%d:%d name=%s created 0666 0:6696",
                     de->d_name, maj, min, name[0] ? name : "?");
                created++;
                ready++;
            } else {
                failed++;
                if (now >= fail_log_at)
                    klog("dev/input: %s mknod %d:%d failed errno=%d", de->d_name, maj, min, errno);
            }
            continue;
        }
        if (!S_ISCHR(st.st_mode)) {
            (void)unlink(node);
            if (mknod(node, S_IFCHR | 0666, makedev(maj, min)) == 0) {
                (void)chown(node, 0, 6696);
                (void)chmod(node, 0666);
                klog("dev/input: %s=%d:%d name=%s recreated 0666 0:6696",
                     de->d_name, maj, min, name[0] ? name : "?");
                created++;
                ready++;
            } else {
                failed++;
            }
            continue;
        }
        if ((st.st_mode & 07777) != 0666 || st.st_uid != 0 || st.st_gid != 6696) {
            (void)chown(node, 0, 6696);
            (void)chmod(node, 0666);
            repaired++;
            if (now >= fail_log_at)
                klog("dev/input: %s=%d:%d name=%s repaired %04o %u:%u -> 0666 0:6696",
                     de->d_name, maj, min, name[0] ? name : "?",
                     (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid, (unsigned)st.st_gid);
        }
        ready++;
    }
    closedir(sd);
    if (failed && now >= fail_log_at)
        fail_log_at = now + 30;
    if (ready != last_ready || created != last_created || repaired != last_repaired) {
        klog("dev/input: %d nodes ready (%d created, %d repaired, %d failed) in /dev/input",
             ready, created, repaired, failed);
        last_ready = ready;
        last_created = created;
        last_repaired = repaired;
    }
}

/* b394: keep the desktop visible.  b393's composer frames alternate between
 * the SceneBoard home (full 1880x3008 wallpaper) and a black frame whose only
 * non-black pixels are a 230x230 square at x=833..1046, y=2497..2710.  The
 * only full-screen window launched at that point is
 * com.huawei.hmos.hwstartupguide (SceneBoard OobeService: SetApplicationEnabled
 * + RequestSceneSessionActivation at t=270 s); appspawn logged 27 distinct
 * .hwstartupguide processes in 11 minutes (app-crash.log), i.e. the OOBE guide
 * crash-loops and its black window keeps covering the home screen.  The
 * guide never completes OOBE, so the loop never ends.  Kill the guide process
 * as soon as it appears after boot; opt out with
 * /data/service/el1/public/kpad/allow_startupguide (check the file each tick).
 * No other process is touched: the comm must be exactly .hwstartupguide or
 * hwstartupguide and its uid must be a normal app uid. */
static const char *const oobe_dbs[] = {
    "/data/app/el1/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db",
    "/data/app/el2/0/database/com.ohos.settingsdata/entry/rdb/settingsdata.db",
    "/data/app/el1/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db",
    "/data/app/el2/100/database/com.ohos.settingsdata/entry/rdb/settingsdata.db",
};

static int oobe_sqlite(const char *db, const char *sql, char *err, size_t errcap)
{
    int pfd[2];
    if (pipe(pfd) != 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[0]);
        close(pfd[1]);
        char *args[] = { "/system/bin/sqlite3", (char *)db, (char *)sql, NULL };
        execv(args[0], args);
        _exit(127);
    }
    close(pfd[1]);
    size_t n = 0;
    for (;;) {
        char tmp[256];
        ssize_t r = read(pfd[0], tmp, sizeof tmp);
        if (r <= 0)
            break;
        if (n + 1 < errcap) {
            size_t copy = (size_t)r;
            if (copy > errcap - 1 - n)
                copy = errcap - 1 - n;
            memcpy(err + n, tmp, copy);
            n += copy;
        }
    }
    err[n] = 0;
    close(pfd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid)
        return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

/* b422: the b421 boot logged exactly one backlight change from the renderer
 * side (RSScreen::SetScreenBacklight level 9762 -> 11263 at uptime 205 s) and
 * the user reports the panel going bright/dark again and again: that is the
 * automatic-brightness loop reacting to the ambient-light sensor.  The light
 * sensor path works now (hf_manager -> sensor HDI, sensors SA 3299 pings its
 * listeners), so the panel is only stable with the loop off.  This sampler
 * records every brightness change with its timestamp (which is what the
 * symptom needs: a writer + a cadence), and sets
 * settings.display.auto_screen_brightness=0 in SettingsData once per boot.
 * Re-enable with the Settings toggle or by creating
 * /data/service/el1/public/kpad/auto_brightness_on (then reboot).
 */
static int bright_read(int *out)
{
    static const char *const paths[] = {
        "/sys/class/leds/lcd-backlight/brightness",
        "/sys/class/backlight/lcd-backlight/brightness",
    };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        char b[64];
        read_attr(paths[i], b, sizeof b);
        if (b[0]) {
            *out = atoi(b);
            return 0;
        }
    }
    return -1;
}

static int bright_write_auto_off(char *dbout, size_t dbn)
{
    static const char *const tables[] = {
        "SETTINGSDATA", "USER_SETTINGSDATA_100", "USER_SETTINGSDATA_SECURE_100"
    };
    const char *db = NULL;
    for (size_t i = 0; i < sizeof(oobe_dbs) / sizeof(oobe_dbs[0]); i++) {
        if (access(oobe_dbs[i], R_OK | W_OK) == 0) { db = oobe_dbs[i]; break; }
    }
    if (!db) return -1;
    snprintf(dbout, dbn, "%s", db);
    for (size_t ti = 0; ti < sizeof tables / sizeof tables[0]; ti++) {
        char sql[1024];
        snprintf(sql, sizeof sql,
            "UPDATE %s SET VALUE='0' WHERE KEYWORD='settings.display.auto_screen_brightness' AND VALUE<>'0';"
            "INSERT INTO %s(KEYWORD,VALUE) SELECT 'settings.display.auto_screen_brightness','0' "
            "WHERE NOT EXISTS (SELECT 1 FROM %s WHERE KEYWORD='settings.display.auto_screen_brightness');",
            tables[ti], tables[ti], tables[ti]);
        char err[256] = "";
        if (oobe_sqlite(db, sql, err, sizeof err) != 0) {
            for (char *c = err; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
            klog("bright: auto_screen_brightness write failed on %s: %.120s", tables[ti], err);
            return -2;
        }
    }
    return 0;
}

static void brightness_tick(long now)
{
    static long next;
    static int last = -1, changes;
    static int policy_next, policy_state;    /* 0 = pending, 1 = done, -1 = skipped */
    static int attempts;
    if (now < 6) return;
    if (now < next) return;
    next = now + 1;
    int cur = -1;
    if (bright_read(&cur) == 0) {
        if (cur != last) {
            if (last >= 0) {
                changes++;
                klog("bright: backlight %d -> %d (delta %+d, change #%d) t=%ld "
                     "(writer: render_service RSScreen::SetScreenBacklight -> composer VDI -> %s)",
                     last, cur, cur - last, changes, now, "/sys/class/leds/lcd-backlight/brightness");
            } else {
                klog("bright: backlight start=%d (0..4095) t=%ld", cur, now);
            }
            last = cur;
        }
    }
    if (policy_state == 0 && now >= policy_next) {
        attempts++;
        policy_next = (int)now + (attempts > 30 ? 30 : 3);
        if (access("/data/service/el1/public/kpad/auto_brightness_on", F_OK) == 0) {
            policy_state = 1;
            klog("bright: auto brightness kept ON (auto_brightness_on present); "
                 "settings.display.auto_screen_brightness untouched");
        } else {
            char db[256] = "";
            int rc = bright_write_auto_off(db, sizeof db);
            if (rc == 0) {
                policy_state = 1;
                klog("bright: settings.display.auto_screen_brightness=0 written to %s "
                     "(SETTINGSDATA + USER_SETTINGSDATA_100 + USER_SETTINGSDATA_SECURE_100); "
                     "opt-out /data/service/el1/public/kpad/auto_brightness_on", db);
            } else if (rc == -1) {
                if (attempts <= 3) klog("bright: settingsdata.db not writable yet, retry");
                if (now > 600) policy_state = -1;
            } else if (attempts > 40) {
                policy_state = -1;
                klog("bright: giving up on the auto-brightness setting after %d attempts", attempts);
            }
        }
    }
}

/* b422: raw evdev stream for the NVT touchscreen.  The b421 boot proved the
 * kernel/libevdev side (input_compat rc=0 for fd=20, MMI 6 input fds) but the
 * user sees no touch at all; the open question is whether the panel produces
 * events.  This reads /dev/input/eventN directly (an evdev reader does not
 * steal events from MMI) and logs a summary only while events arrive:
 *   touch-raw: events=… abs=… syn=… btn_touch=… mt_x=[min..max] …
 * Opt-out: /data/service/el1/public/kpad/no_touch_raw
 */
static int touch_raw_fd = -2;
static char touch_raw_node[96] = "/dev/input/event2";
static char touch_raw_name[64] = "?";

static int touch_raw_pick(void)
{
    DIR *d = opendir("/sys/class/input");
    if (!d) return -1;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "event", 5) || e->d_name[5] < '0' || e->d_name[5] > '9') continue;
        char p[256], nm[96] = "";
        snprintf(p, sizeof p, "/sys/class/input/%s/device/name", e->d_name);
        read_attr(p, nm, sizeof nm);
        if (!nm[0]) continue;
        if (strstr(nm, "TouchScreen") || strstr(nm, "touchscreen") ||
            strstr(nm, "NVTCapacitiveTouchScreen")) {
            snprintf(touch_raw_node, sizeof touch_raw_node, "/dev/input/%s", e->d_name);
            snprintf(touch_raw_name, sizeof touch_raw_name, "%s", nm);
            found = 1;
            break;
        }
    }
    closedir(d);
    return found ? 0 : -1;
}

static void touch_raw_tick(long now)
{
    static long next, last_report;
    static int open_logged, err_logged, first_logged;
    static unsigned long long ev_tot, abs_tot, syn_tot, key_tot, btn_tot, win;
    static int xmin = 0x7fffffff, xmax = -1, ymin = 0x7fffffff, ymax = -1;
    static int axmin = 0x7fffffff, axmax = -1, aymin = 0x7fffffff, aymax = -1;
    static int lx = -1, ly = -1;
    if (now < 20) return;
    if (now < next) return;
    next = now + 1;
    if (access("/data/service/el1/public/kpad/no_touch_raw", F_OK) == 0) return;
    if (touch_raw_fd == -2) {
        if (touch_raw_pick() != 0) {
            if (!err_logged) {
                err_logged = 1;
                klog("touch-raw: no touchscreen node in /sys/class/input yet (will retry)");
            }
            return;
        }
        int fd = open(touch_raw_node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (!err_logged) {
                err_logged = 1;
                klog("touch-raw: open %s failed errno=%d", touch_raw_node, errno);
            }
            return;
        }
        touch_raw_fd = fd;
        if (!open_logged) {
            open_logged = 1;
            klog("touch-raw: reading %s (%s) raw input_event stream; a summary is logged only "
                 "while events arrive", touch_raw_node, touch_raw_name);
        }
        return;
    }
    struct input_event ev[64];
    for (;;) {
        ssize_t r = read(touch_raw_fd, ev, sizeof ev);
        if (r <= 0) break;
        int n = (int)(r / (ssize_t)sizeof(struct input_event));
        for (int i = 0; i < n; i++) {
            ev_tot++;
            win++;
            switch (ev[i].type) {
            case EV_SYN:
                syn_tot++;
                break;
            case EV_ABS:
                abs_tot++;
                if (ev[i].code == ABS_MT_POSITION_X || ev[i].code == ABS_X) {
                    if (ev[i].value < xmin) xmin = ev[i].value;
                    if (ev[i].value > xmax) xmax = ev[i].value;
                    lx = ev[i].value;
                } else if (ev[i].code == ABS_MT_POSITION_Y || ev[i].code == ABS_Y) {
                    if (ev[i].value < ymin) ymin = ev[i].value;
                    if (ev[i].value > ymax) ymax = ev[i].value;
                    ly = ev[i].value;
                }
                if (ev[i].code == ABS_X) {
                    if (ev[i].value < axmin) axmin = ev[i].value;
                    if (ev[i].value > axmax) axmax = ev[i].value;
                } else if (ev[i].code == ABS_Y) {
                    if (ev[i].value < aymin) aymin = ev[i].value;
                    if (ev[i].value > aymax) aymax = ev[i].value;
                }
                break;
            case EV_KEY:
                key_tot++;
                if (ev[i].code == BTN_TOUCH && ev[i].value) btn_tot++;
                break;
            default:
                break;
            }
            if (!first_logged && ev[i].type != EV_SYN) {
                first_logged = 1;
                klog("touch-raw: FIRST event t=%ld type=%d code=%d value=%d (%s)",
                     now, ev[i].type, ev[i].code, ev[i].value, touch_raw_node);
            }
        }
    }
    if (win && now - last_report >= 2) {
        last_report = now;
        klog("touch-raw: events=%llu (abs=%llu syn=%llu key=%llu btn_touch=%llu) "
             "mt_x=[%d..%d] mt_y=[%d..%d] abs_x=[%d..%d] abs_y=[%d..%d] last=(%d,%d) node=%s",
             ev_tot, abs_tot, syn_tot, key_tot, btn_tot, xmin, xmax, ymin, ymax,
             axmin, axmax, aymin, aymax, lx, ly, touch_raw_node);
        win = 0;
    }
}

/* b422: the OOBE read fix lives in libsettings (tools/patch_b422_oobe_settings.py);
 * this is the safety net the user asked for.  When SceneBoard still launches
 * com.huawei.hmos.hwstartupguide (the black window that flashes and dies),
 * disable the HAP once through bm so BMS refuses to start it, and log the
 * SceneBoard OobeService decision line so the next boot shows what it read.
 * Switches:
 *   /data/service/el1/public/kpad/disable_startupguide : disable immediately
 *   /data/service/el1/public/kpad/keep_startupguide    : never auto-disable
 * (the automatic disable fires after 8 killed guide processes; the
 * allow_startupguide opt-out that stops the watchdog also stops this).
 */
static int tail_grep_line(const char *path, const char *needle, char *out, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return 0; }
    const off_t win = 262144;
    off_t start = st.st_size > win ? st.st_size - win : 0;
    if (lseek(fd, start, SEEK_SET) < 0) { close(fd); return 0; }
    size_t n = 0;
    char *buf = malloc((size_t)win + 1);
    if (!buf) { close(fd); return 0; }
    for (;;) {
        ssize_t r = read(fd, buf + n, (size_t)win - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n >= (size_t)win) break;
    }
    close(fd);
    buf[n] = 0;
    char *hit = NULL, *p = buf;
    while ((p = strstr(p, needle)) != NULL) { hit = p; p++; }
    if (!hit) { free(buf); return 0; }
    char *nl = strchr(hit, '\n');
    if (nl) *nl = 0;
    char *ls = hit;
    while (ls > buf && ls[-1] != '\n') ls--;
    snprintf(out, cap, "%s", ls);
    free(buf);
    return 1;
}

static void guide_disable_hap(const char *why)
{
    static int tried;
    if (tried) return;
    tried = 1;
    klog("guide: disabling com.huawei.hmos.hwstartupguide via bm (%s)", why);
    pid_t pid = fork();
    if (pid != 0) return;
    int fd = open("/data/harmony-logs/guide-disable.log",
                  O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    char *a[] = { "/system/bin/bm", "disable", "-n", "com.huawei.hmos.hwstartupguide",
                  "-u", "100", NULL };
    execv(a[0], a);
    _exit(127);
}

static void oobe_probe_tick(long now)
{
    static long next;
    static int seen;
    static char last[256];
    if (now < next) return;
    next = now + 20;
    char line[300] = "";
    if (!tail_grep_line("/data/harmony-logs/hilog-boot-all.log", "SCBOobeManager", line, sizeof line) &&
        !tail_grep_line("/data/harmony-logs/hilog-boot-all.log", "OobeService", line, sizeof line) &&
        !tail_grep_line("/data/harmony-logs/hilog-boot-all.log", "hwstartupguide", line, sizeof line))
        return;
    if (!strcmp(line, last)) return;
    snprintf(last, sizeof last, "%s", line);
    seen++;
    if (seen <= 12)
        klog("oobe: SceneBoard/guide decision line: %.240s", line);
}

/* b425: bootanimation draws through render_service, but init started it at
 * t=22 - long before render_service/composer were up (the composer VDI only
 * loaded at t=43) - so the animation played to a dark panel and finished
 * exactly when the display came up (b424: bootanimation.started t=22,
 * finished t=43, "VDI library loaded" 43.139).  init no longer auto-starts it
 * (bootanimation.cfg start-mode=condition) and paramd launches it once the
 * composer VDI is loaded and render_service is alive, with a 6 s kill timer
 * so it can never hold the screen; the desktop is already drawn underneath.
 * Switches: /data/service/el1/public/kpad/no_bootanim (skip),
 *           bootevent.bootanimation.* are still written by bootanimation
 *           itself through paramd's param socket.
 */
static pid_t bootanim_pid;
static long bootanim_started_at;

static long proc_find_by_comm(const char *want, long *uid_out);

static void bootanim_tick(long now)
{
    static long next;
    static int done, wait_logged;
    if (done) return;
    if (now < 40) return;
    if (now < next) return;
    next = now + 1;
    if (access("/data/service/el1/public/kpad/no_bootanim", F_OK) == 0) {
        done = 1;
        klog("bootanim: skipped (no_bootanim)");
        return;
    }
    if (bootanim_pid > 0) {
        int st = 0;
        pid_t r = waitpid(bootanim_pid, &st, WNOHANG);
        if (r == bootanim_pid) {
            klog("bootanim: exited code=%d signal=%d after %lds",
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                 WIFSIGNALED(st) ? WTERMSIG(st) : 0, now - bootanim_started_at);
            bootanim_pid = 0;
            done = 1;
            return;
        }
        if (now - bootanim_started_at >= 6) {
            klog("bootanim: still running after %lds; killing so the desktop stays visible",
                 now - bootanim_started_at);
            (void)kill(bootanim_pid, SIGKILL);
            bootanim_pid = 0;
            done = 1;
        }
        return;
    }
    int vdi = access("/data/harmony-logs/composer-loaded", F_OK) == 0;
    long uid = -1;
    long rs = proc_find_by_comm("render_service", &uid);
    if (rs <= 1) rs = proc_find_by_comm("render_service.real", &uid);
    if (!vdi || rs <= 1) {
        if (!wait_logged) {
            wait_logged = 1;
            klog("bootanim: waiting for display (vdi_loaded=%d render_service_pid=%ld t=%ld)",
                 vdi, rs, now);
        }
        if (now > 120) {
            done = 1;
            klog("bootanim: display never became ready; giving up (no animation)");
        }
        return;
    }
    pid_t p = fork();
    if (p != 0) return;
    int fd = open("/data/harmony-logs/bootanimation.log", O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    char *a[] = { "/system/bin/bootanimation", NULL };
    execv(a[0], a);
    _exit(127);
    (void)p;
}

static void guide_tick(void)
{
    static long next;
    static int armed_logged, kills;
    long now = mono_sec();
    if (now < 150) return;
    if (now < next) return;
    next = now + 1;
    if (!armed_logged) {
        armed_logged = 1;
        klog("guide: watchdog armed (t>=150 kill .hwstartupguide; opt-out /data/service/el1/public/kpad/allow_startupguide)");
    }
    if (access("/data/service/el1/public/kpad/disable_startupguide", F_OK) == 0 &&
        access("/data/service/el1/public/kpad/keep_startupguide", F_OK) != 0)
        guide_disable_hap("disable_startupguide present");
    if (access("/data/service/el1/public/kpad/allow_startupguide", F_OK) == 0) return;
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char *end = NULL;
        long pid = strtol(e->d_name, &end, 10);
        if (!end || *end || pid <= 1) continue;
        char path[64], comm[32];
        snprintf(path, sizeof path, "/proc/%ld/comm", pid);
        int cf = open(path, O_RDONLY | O_CLOEXEC);
        if (cf < 0) continue;
        ssize_t n = read(cf, comm, sizeof comm - 1);
        close(cf);
        if (n <= 0) continue;
        while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == ' ')) n--;
        comm[n] = 0;
        if (strcmp(comm, ".hwstartupguide") && strcmp(comm, "hwstartupguide")) continue;
        snprintf(path, sizeof path, "/proc/%ld/status", pid);
        int sf = open(path, O_RDONLY | O_CLOEXEC);
        if (sf < 0) continue;
        char st[512];
        ssize_t sn = read(sf, st, sizeof st - 1);
        close(sf);
        if (sn <= 0) continue;
        st[sn] = 0;
        char *u = strstr(st, "\nUid:");
        if (!u) continue;
        long uid = strtol(u + 5, NULL, 10);
        if (uid < 10000) continue;      /* never a root/system helper */
        if (kill((pid_t)pid, SIGKILL) == 0) {
            kills++;
            if (kills <= 20 || kills % 50 == 0)
                klog("guide: killed pid=%ld comm=%s uid=%ld (kill #%d)", pid, comm, uid, kills);
            if (access("/data/service/el1/public/kpad/keep_startupguide", F_OK) != 0 && kills >= 8)
                guide_disable_hap("8+ killed guide processes");
        }
    }
    closedir(d);
}

/* b400: MMI (SA 3101) runs its one-shot init at boot.  b399's logs show the
 * clients' GetSystemAbility(180) failing for uptime 212-246 ("GetSaWrap
 * SA:180 not start" from multimodalinput every 1.2 s) while the fresh
 * `kpad_sa_keepalive --check 180` reported the SA present at 236/268 and no
 * client failed after 246; MMI's init gave up inside that window and never
 * retried, so /proc/<mmi>/fd has no /dev/input/event* even though the device
 * nodes exist.  Restart the multimodalinput process (init re-runs its
 * SA/init; SAMGR "Scheduler proc:multimodalinput is auto restart") once or
 * twice after t>=330 if it still has no input fd, so it inits with AMS
 * available.  Logs the fd count every 20 s either way.
 * Opt-out: /data/service/el1/public/kpad/keep_mmi
 */
static int mmi_count_input_fds(long pid)
{
    char dir[64];
    snprintf(dir, sizeof dir, "/proc/%ld/fd", pid);
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char lp[128], tgt[160];
        snprintf(lp, sizeof lp, "/proc/%ld/fd/%s", pid, e->d_name);
        ssize_t k = readlink(lp, tgt, sizeof tgt - 1);
        if (k <= 0) continue;
        tgt[k] = 0;
        if (strstr(tgt, "/dev/input/event")) n++;
    }
    closedir(d);
    return n;
}

static long proc_find_by_comm(const char *want, long *uid_out)
{
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *e;
    long found = -1;
    while ((e = readdir(d)) != NULL) {
        char *end = NULL;
        long pid = strtol(e->d_name, &end, 10);
        if (!end || *end || pid <= 1) continue;
        char path[64], comm[32];
        snprintf(path, sizeof path, "/proc/%ld/comm", pid);
        int cf = open(path, O_RDONLY | O_CLOEXEC);
        if (cf < 0) continue;
        ssize_t n = read(cf, comm, sizeof comm - 1);
        close(cf);
        if (n <= 0) continue;
        while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == ' ')) n--;
        comm[n] = 0;
        if (strcmp(comm, want)) continue;
        found = pid;
        if (uid_out) {
            snprintf(path, sizeof path, "/proc/%ld/status", pid);
            int sf = open(path, O_RDONLY | O_CLOEXEC);
            char st[512] = {0};
            if (sf >= 0) {
                ssize_t sn = read(sf, st, sizeof st - 1);
                close(sf);
                (void)sn;
                char *u = strstr(st, "\nUid:");
                if (u) *uid_out = strtol(u + 5, NULL, 10);
            }
        }
        break;
    }
    closedir(d);
    return found;
}

static long mmi_find_pid(long *uid_out)
{
    return proc_find_by_comm("multimodalinput", uid_out);
}

static int file_contains(const char *path, const char *needle, int maxbytes);

static void mmi_tick(void)
{
    static long next;
    static long mmi_probe_next;
    static int tries, logged, last_kill;
    long now = mono_sec();
    if (now < 330) return;
    if (now < next) return;
    next = now + 20;
    long uid = -1;
    long pid = mmi_find_pid(&uid);
    if (pid <= 1) {
        if (!logged) { logged = 1; klog("mmi: no multimodalinput process yet (t=%ld)", now); }
        return;
    }
    int nfd = mmi_count_input_fds(pid);
    if (now >= mmi_probe_next) {
        /* b420: MMI can start late or be restarted by mmi_tick; sample the
         * maps/environ/fd state repeatedly (t=330/360/390/420...), not only
         * once at t=330.  A 2048-byte maps read missed libkpad_input_compat;
         * read up to 1 MiB instead. */
        mmi_probe_next = now + 30;
        char p[96];
        long gid = -1;
        snprintf(p, sizeof p, "/proc/%ld/environ", pid);
        int pre = file_contains(p, "libkpad_input_compat.so", 256 * 1024);
        snprintf(p, sizeof p, "/proc/%ld/maps", pid);
        int maps = file_contains(p, "libkpad_input_compat.so", 1024 * 1024);
        snprintf(p, sizeof p, "/proc/%ld/status", pid);
        FILE *sf = fopen(p, "r");
        if (sf) {
            char sb[512];
            while (fgets(sb, sizeof sb, sf)) {
                if (!strncmp(sb, "Gid:", 4)) {
                    gid = strtol(sb + 4, NULL, 10);
                    break;
                }
            }
            fclose(sf);
        }
        klog("mmi: t=%ld pid=%ld uid=%ld gid=%ld ld_preload_has_input_compat=%d maps_has_input_compat=%d input_fds=%d",
             now, pid, uid, gid, pre, maps, nfd);
        logged = 1;
    }
    if (nfd > 0) {
        if (!logged) { logged = 1; klog("mmi: pid=%ld uid=%ld input_fds=%d (touch stack alive)", pid, uid, nfd); }
        return;
    }
    if (access("/data/service/el1/public/kpad/keep_mmi", F_OK) == 0) return;
    /* b406 (WP3): b404 killed MMI four times in 3 minutes while DataShare/the
     * settings extension was still broken, so it never got a chance to init.
     * Only restart after the SA 1301 gate is open and DataShare is quiet, at
     * most twice with a 180 s gap. */
    if (access("/data/service/el1/public/kpad/sa1301_go", F_OK) != 0) return;
    if (file_contains("/data/harmony-logs/hilog-boot-datashare.log", "ret:1050", 131072)) return;
    if (tries >= 2 || now - last_kill < 180) return;
    last_kill = (int)now;
    tries++;
    klog("mmi: pid=%ld uid=%ld has no /dev/input fd after SA 180; restarting it (try #%d)", pid, uid, tries);
    (void)kill((pid_t)pid, SIGKILL);
}


/* b401: fallback for the reference boot order.  keepalive now holds SA 1301
 * until the installer writes /data/service/el1/public/kpad/sa1301_go (BMS
 * ready) and SA 401 is present, so DataShare should come up with a working
 * BMS proxy.  If the DataShare service STILL logs
 * "GetBMSAndMetaDataStatus: CalledInfo failed! ret:1050" (E_BMS_NOT_READY)
 * after that, restart the distributeddata process so its DataShare service
 * re-resolves BMS (max 2 tries, 60 s apart); keepalive reloads SA 1301.
 * The DataShare hilog mirror is small (tens of KB in b399/b400), so this is
 * a cheap read every 20 s. */
static int file_contains(const char *path, const char *needle, int maxbytes)
{
    static char *buf;
    static size_t bufcap;
    if (maxbytes < 1) return 0;
    if ((size_t)maxbytes > bufcap) {
        char *nb = (char *)realloc(buf, (size_t)maxbytes + 1);
        if (!nb) return 0;
        buf = nb;
        bufcap = (size_t)maxbytes;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, (size_t)maxbytes);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return memmem(buf, (size_t)n, needle, strlen(needle)) != NULL;
}

static void datashare_tick(void)
{
    static long next;
    static int kills, logged, last_try;
    long now = mono_sec();
    if (now < 320) return;
    if (now < next) return;
    next = now + 20;
    if (access("/data/service/el1/public/kpad/sa1301_go", F_OK) != 0) return;
    const char *log = "/data/harmony-logs/hilog-boot-datashare.log";
    int bad = file_contains(log, "ret:1050", 131072) ||
              file_contains(log, "BMS or metaData not ready", 131072);
    if (!bad) {
        if (!logged) {
            logged = 1;
            klog("datashare: no BMS 1050 in %s (DataShare started after BMS ready)", log);
        }
        return;
    }
    if (kills >= 2 || now - last_try < 60) return;
    long uid = -1;
    long pid = proc_find_by_comm("distributeddata", &uid);
    if (pid <= 1) return;
    last_try = (int)now;
    kills++;
    klog("datashare: 1050 (BMS not ready) still present in %s; restarting distributeddata pid=%ld uid=%ld (try #%d)",
         log, pid, uid, kills);
    (void)kill((pid_t)pid, SIGKILL);
}


/* b406 (WP1): summary of the boot events.  The parameter store is a plain
 * text file written by this daemon (set requests); init/powermgr/nwebspawn wait
 * on these names.  Read-only. */
static int store_has(const char *name)
{
    return param_is_set(name);
}

static void bootevent_tick(void)
{
    static long next;
    long now = mono_sec();
    if (now < 60) return;
    if (now < next) return;
    next = now + (now < 420 ? 30 : 300);
    bootevent_complete_check();
    klog("bootevent: completed=%d bootanimation.started=%d ready=%d finished=%d "
         "bms.main.bundles.ready=%d appfwk.ready=%d wms.ready=%d lockscreen.ready=%d launcher.ready=%d",
         store_has("bootevent.boot.completed"),
         store_has("bootevent.bootanimation.started"),
         store_has("bootevent.bootanimation.ready"),
         store_has("bootevent.bootanimation.finished"),
         store_has("bootevent.bms.main.bundles.ready"),
         store_has("bootevent.appfwk.ready"),
         store_has("bootevent.wms.ready"),
         store_has("bootevent.lockscreen.ready"),
         store_has("bootevent.launcher.ready"));
}

/* b406 (WP2): /vendor_dlkm module inventory (read-only) and the two input /
 * audio modules the touch chain needs (aw8693x_vibrator, mt6681-accdet). */
static void modules_tick(void)
{
    static int done;
    long now = mono_sec();
    if (done || now < 45) return;
    done = 1;
    int loaded = 0;
    FILE *f = fopen("/proc/modules", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) loaded++;
        fclose(f);
    }
    int listed = 0, touch = 0, vibr = 0, accdet = 0;
    int has_load = access("/vendor_dlkm/lib/modules/modules.load", R_OK) == 0;
    int has_dep = access("/vendor_dlkm/lib/modules/modules.dep", R_OK) == 0;
    FILE *l = has_load ? fopen("/vendor_dlkm/lib/modules/modules.load", "r") : NULL;
    if (l) {
        char line[256];
        while (fgets(line, sizeof line, l)) {
            listed++;
            if (strstr(line, "nt36536e") || strstr(line, "xiaomi_touch") ||
                strstr(line, "nvt")) touch++;
            if (strstr(line, "aw8693")) vibr++;
            if (strstr(line, "mt6681-accdet") || strstr(line, "accdet")) accdet++;
        }
        fclose(l);
    }
    klog("modules: loaded=%d modules.load=%d dep=%d touch=%d aw8693x_vibrator=%d mt6681_accdet=%d",
         loaded, listed, has_dep, touch, vibr, accdet);
    /* b408: the guest /vendor_dlkm is an empty image, so modules.load is always
     * 0.  Count the peripherals in /proc/modules instead (the real ledger). */
    int m_vib = 0, m_hf = 0, m_sensorhub = 0, m_scp = 0, m_accdet = 0, m_et = 0;
    FILE *pf = fopen("/proc/modules", "r");
    if (pf) {
        char l2[512];
        while (fgets(l2, sizeof l2, pf)) {
            if (strstr(l2, "aw8693x_vibrator ")) m_vib = 1;
            if (strstr(l2, "hf_manager ")) m_hf = 1;
            if (strstr(l2, "sensorhub ")) m_sensorhub = 1;
            if (strstr(l2, "scp ")) m_scp = 1;
            if (strstr(l2, "mt6681_accdet ") || strstr(l2, "mt6681-accdet ")) m_accdet = 1;
            if (strstr(l2, "et7480 ")) m_et = 1;
        }
        fclose(pf);
    }
    klog("modules: proc_modules=%d vibrator=%d hf_manager=%d sensorhub=%d scp=%d accdet=%d et7480=%d",
         loaded, m_vib, m_hf, m_sensorhub, m_scp, m_accdet, m_et);
}

/* b417: run the kbase handshake probe once, after PID1 has loaded the GPU
 * module closure.  The renderer stays on softpipe; this is the P0 proof that
 * the guest can open /dev/mali0 and speak kbase UAPI 1.30. */
static void gpu_probe_run(void)
{
    if (access("/data/service/el1/public/kpad/no_gpu", F_OK) == 0) {
        klog("gpu-probe: skipped (no_gpu)");
        return;
    }
    if (access("/system/bin/kbase_probe", X_OK) != 0) {
        klog("gpu-probe: /system/bin/kbase_probe missing");
        return;
    }
    (void)mkdir(KPAD_LOG_DIR, 0777);
    const char *path = KPAD_LOG_DIR "/gpu-probe.log";
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        klog("gpu-probe: open %s failed errno=%d", path, errno);
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        klog("gpu-probe: fork failed errno=%d", errno);
        close(fd);
        return;
    }
    if (pid == 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
        alarm(15);
        execl("/system/bin/kbase_probe", "kbase_probe", (char *)NULL);
        _exit(127);
    }
    close(fd);
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) {
        klog("gpu-probe: waitpid failed errno=%d", errno);
        return;
    }
    if (WIFEXITED(st))
        klog("gpu-probe: exit=%d log=%s", WEXITSTATUS(st), path);
    else if (WIFSIGNALED(st))
        klog("gpu-probe: signal=%d log=%s", WTERMSIG(st), path);
    else
        klog("gpu-probe: status=0x%x log=%s", st, path);
}

static void gpu_probe_tick(long now)
{
    static int done;
    if (done || now < 30)
        return;
    done = 1;
    gpu_probe_run();
}

/* b419: offscreen EGL/GLES probe for Mesa 26.3 Panfrost.  It runs before the
 * renderer (t>=40, renderer arms at 60s) and gates the renderer environment:
 * only an exit 0 lets rendsup_spawn use Panfrost; otherwise the old softpipe
 * path is used.  Output is mirrored to /metadata by collect_dev_logs. */
static void gpu_egl_probe_run(void)
{
    if (access("/data/service/el1/public/kpad/no_gpu", F_OK) == 0) {
        klog("gpu-egl-probe: skipped (no_gpu)");
        return;
    }
    if (access(KPAD_MESA_SOFT_FLAG, F_OK) == 0) {
        klog("gpu-egl-probe: skipped (mesa_soft)");
        return;
    }
    if (access(KPAD_MESA26_3_DIR "/libEGL_impl.so", R_OK) != 0) {
        klog("gpu-egl-probe: skipped (mesa26.3_missing)");
        return;
    }
    {
        const char *se = getenv("OHOS_MESA_SOFTWARE");
        if (se && *se && strcmp(se, "0") != 0) {
            klog("gpu-egl-probe: skipped (OHOS_MESA_SOFTWARE=%s)", se);
            return;
        }
    }
    if (access("/dev/mali0", R_OK | W_OK) != 0) {
        klog("gpu-egl-probe: skipped (no /dev/mali0)");
        return;
    }
    if (access("/system/bin/egl_probe", X_OK) != 0) {
        klog("gpu-egl-probe: /system/bin/egl_probe missing");
        return;
    }
    (void)mkdir(KPAD_LOG_DIR, 0777);
    const char *path = KPAD_LOG_DIR "/gpu-egl-probe.log";
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        klog("gpu-egl-probe: open %s failed errno=%d", path, errno);
        return;
    }
    klog("gpu-egl-probe: starting lib=libEGL.so display=default gles=3 ldpath=%s log=%s",
         KPAD_MESA26_3_DIR ":" RENDSUP_LDPATH, path);
    pid_t pid = fork();
    if (pid < 0) {
        klog("gpu-egl-probe: fork failed errno=%d", errno);
        close(fd);
        return;
    }
    if (pid == 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
        alarm(30);
        gpu_mesa_env(0);
        setenv("LD_LIBRARY_PATH", KPAD_MESA26_3_DIR ":" RENDSUP_LDPATH, 1);
        setenv("PATH", "/system/bin:/vendor/bin:/bin", 1);
        execl("/system/bin/egl_probe", "egl_probe", "--lib", "libEGL.so",
              "--display", "default", "--gles", "3", "--no-kmsg",
              (char *)NULL);
        _exit(127);
    }
    close(fd);
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) {
        klog("gpu-egl-probe: waitpid failed errno=%d", errno);
        gpu_egl_ok = 0;
        snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason, "egl_probe_wait");
        return;
    }
    if (WIFEXITED(st)) {
        int code = WEXITSTATUS(st);
        int panfrost = file_contains(path, "(Panfrost)", 256 * 1024);
        int pass = file_contains(path, "RESULT egl=PASS", 256 * 1024);
        gpu_egl_ok = (code == 0 && panfrost && pass) ? 1 : 0;
        if (gpu_egl_ok == 1)
            gpu_fallback_reason[0] = 0;
        else if (code == 0 && !panfrost)
            snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason,
                     "egl_probe_no_panfrost");
        else
            snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason,
                     "egl_probe_exit_%d", code);
        klog("gpu-egl-probe: exit=%d ok=%d panfrost=%d pass=%d log=%s",
             code, gpu_egl_ok, panfrost, pass, path);
    } else if (WIFSIGNALED(st)) {
        gpu_egl_ok = 0;
        snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason,
                 "egl_probe_signal_%d", WTERMSIG(st));
        klog("gpu-egl-probe: signal=%d ok=0 panfrost=0 log=%s",
             WTERMSIG(st), path);
    } else {
        gpu_egl_ok = 0;
        snprintf(gpu_fallback_reason, sizeof gpu_fallback_reason,
                 "egl_probe_status");
        klog("gpu-egl-probe: status=0x%x ok=0 panfrost=0 log=%s", st, path);
    }
}

static void gpu_egl_probe_tick(long now)
{
    static int done;
    if (done || now < 40)
        return;
    done = 1;
    gpu_egl_probe_run();
}

static void read_attr(const char *path, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)n, f)) {
        size_t l = strlen(out);
        while (l && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) out[--l] = 0;
    }
    fclose(f);
}

/* b406 (WP2): read-only power_supply snapshot (battery/charging are user-
 * confirmed good; this only records what the kernel reports). */
/* b409: audio diagnostics (read-only): /proc/asound/cards, /dev/snd entries,
 * the audio_server/audio_host processes and whether audio_server crash files
 * exist. */
/* b412: the window/rotation knobs the framework reads.  The parameter store is
 * our plain-text ledger (/dev/kpadparams.store), so scan it directly. */
static void rotation_params_tick(void)
{
    static int done;
    if (done || mono_sec() < 90) return;
    done = 1;
    FILE *f = fopen("/dev/kpadparams.store", "r");
    int hits = 0;
    if (f) {
        char l[512];
        while (fgets(l, sizeof l, f)) {
            if (strstr(l, "rotate") || strstr(l, "rotation") || strstr(l, "orientation") ||
                strstr(l, "displaymode")) {
                klog("params: %s", l);
                lines_flush_stub: ;
                if (++hits >= 24) break;
            }
        }
        fclose(f);
    }
    klog("params: rotation-related entries=%d", hits);
}

static void audio_tick(void)
{
    static long next;
    static int shots;
    long now = mono_sec();
    if (shots >= 4 || now < 150) return;
    if (now < next) return;
    next = now + 150;
    shots++;
    int cards = 0;
    FILE *f = fopen("/proc/asound/cards", "r");
    if (f) {
        char l[256];
        while (fgets(l, sizeof l, f)) cards++;
        fclose(f);
    }
    int snd = 0;
    DIR *d = opendir("/dev/snd");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) if (e->d_name[0] != '.') snd++;
        closedir(d);
    }
    int as = 0, ah = 0;
    DIR *pd = opendir("/proc");
    if (pd) {
        struct dirent *e;
        while ((e = readdir(pd)) != NULL) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            char cp[64], cm[32] = "";
            snprintf(cp, sizeof cp, "/proc/%s/comm", e->d_name);
            read_attr(cp, cm, sizeof cm);
            if (!strcmp(cm, "audio_server")) as++;
            if (!strcmp(cm, "audio_host")) ah++;
        }
        closedir(pd);
    }
    klog("audio: asound_cards=%d dev_snd=%d audio_server=%d audio_host=%d (read-only)", cards, snd, as, ah);
}

/* b424: run a short command and capture its output (one line is enough). */
static int net_run(char *const args[], char *out, size_t cap)
{
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[0]);
        close(pfd[1]);
        execv(args[0], args);
        _exit(127);
    }
    close(pfd[1]);
    size_t n = 0;
    for (;;) {
        char tmp[256];
        ssize_t r = read(pfd[0], tmp, sizeof tmp);
        if (r <= 0) break;
        if (n + 1 < cap) {
            size_t c = (size_t)r;
            if (c > cap - 1 - n) c = cap - 1 - n;
            memcpy(out + n, tmp, c);
            n += c;
        }
    }
    out[n] = 0;
    close(pfd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
}

static int net_proc_named(const char *name)
{
    DIR *pd = opendir("/proc");
    int n = 0;
    if (!pd) return 0;
    size_t len = strlen(name);
    if (len > 15) len = 15;
    struct dirent *e;
    while ((e = readdir(pd)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char cp[64], cm[32] = "";
        snprintf(cp, sizeof cp, "/proc/%s/comm", e->d_name);
        read_attr(cp, cm, sizeof cm);
        if (!strncmp(cm, name, len)) n++;
    }
    closedir(pd);
    return n;
}

/* b424: Wi-Fi / Bluetooth L1 verification.  periph_nodes_tick() creates the
 * nodes; this reports the class devices, unblocks RFKill once and brings wlan0
 * up once so wifi_manager_service can scan.  It never creates a fake wlan0.
 * Opt-out: no_wifi_bt (PID1 skips the modules) or no_net_tick. */
static void net_tick(long now)
{
    static long next;
    static int unblocked, upped, first_wlan, first_hci, first_bt, first_rf, shots;
    static int last_mask = -1;
    if (now < 20) return;
    if (now < next) return;
    next = now + 5;
    if (shots >= 36) return;
    if (access("/data/service/el1/public/kpad/no_wifi_bt", F_OK) == 0) return;
    if (access("/data/service/el1/public/kpad/no_net_tick", F_OK) == 0) return;
    shots++;
    int wlan = access("/sys/class/net/wlan0", F_OK) == 0;
    int phy = access("/sys/class/ieee80211/phy0", F_OK) == 0;
    int rf = access("/dev/rfkill", F_OK) == 0;
    int wmt = access("/dev/wmtWifi", F_OK) == 0;
    int stp = access("/dev/stpbt", F_OK) == 0;
    int hwbt = access("/dev/hwbt", F_OK) == 0;
    int hci = access("/sys/class/bluetooth/hci0", F_OK) == 0;
    if (wlan && !first_wlan) {
        char addr[64] = "", op[32] = "";
        read_attr("/sys/class/net/wlan0/address", addr, sizeof addr);
        read_attr("/sys/class/net/wlan0/operstate", op, sizeof op);
        first_wlan = 1;
        klog("net: wlan0 present address=%s operstate=%s phy0=%d wifi_host=%d wifi_manager=%d",
             addr, op, phy, net_proc_named("wifi_host"), net_proc_named("wifi_manager_service"));
    }
    if (hci && !first_hci) {
        char addr[64] = "";
        read_attr("/sys/class/bluetooth/hci0/address", addr, sizeof addr);
        first_hci = 1;
        klog("net: hci0 present address=%s bluetooth_service=%d", addr, net_proc_named("bluetooth_service"));
    }
    if (stp && !first_bt) {
        first_bt = 1;
        klog("net: /dev/stpbt present hwbt=%d", hwbt);
    }
    if (rf && !first_rf) {
        first_rf = 1;
        klog("net: /dev/rfkill present; unblocking wlan/bluetooth once");
    }
    if (rf && !unblocked) {
        unblocked = 1;
        char out[256] = "", out2[256] = "";
        char *a1[] = { "/system/bin/rfkill", "unblock", "wlan", NULL };
        char *a2[] = { "/system/bin/rfkill", "unblock", "bluetooth", NULL };
        int r1 = net_run(a1, out, sizeof out);
        int r2 = net_run(a2, out2, sizeof out2);
        klog("net: rfkill unblock wlan rc=%d out=%s", r1, out[0] ? out : "(none)");
        klog("net: rfkill unblock bluetooth rc=%d out=%s", r2, out2[0] ? out2 : "(none)");
    }
    if (wlan && !upped) {
        upped = 1;
        char out[256] = "";
        char *a3[] = { "/system/bin/ip", "link", "set", "wlan0", "up", NULL };
        int r3 = net_run(a3, out, sizeof out);
        klog("net: ip link set wlan0 up rc=%d out=%s", r3, out[0] ? out : "(none)");
    }
    int mask = (wlan ? 1 : 0) | (phy ? 2 : 0) | (rf ? 4 : 0) | (wmt ? 8 : 0) |
               (stp ? 16 : 0) | (hwbt ? 32 : 0) | (hci ? 64 : 0);
    if (mask != last_mask) {
        last_mask = mask;
        klog("net: wlan0=%d phy0=%d /dev/rfkill=%d /dev/wmtWifi=%d /dev/stpbt=%d /dev/hwbt=%d hci0=%d "
             "procs wifi_host=%d wifi_manager=%d bluetooth=%d",
             wlan, phy, rf, wmt, stp, hwbt, hci, net_proc_named("wifi_host"),
             net_proc_named("wifi_manager_service"), net_proc_named("bluetooth_service"));
        if (rf) {
            for (int i = 0; i < 4; i++) {
                char p[128], nm[32] = "", ty[16] = "", st[8] = "", sf[8] = "", hd[8] = "";
                snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/name", i);
                read_attr(p, nm, sizeof nm);
                if (!nm[0]) continue;
                snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/type", i);
                read_attr(p, ty, sizeof ty);
                snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/state", i);
                read_attr(p, st, sizeof st);
                snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/soft", i);
                read_attr(p, sf, sizeof sf);
                snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/hard", i);
                read_attr(p, hd, sizeof hd);
                klog("net: rfkill%d name=%s type=%s state=%s soft=%s hard=%s", i, nm, ty, st, sf, hd);
            }
        }
    }
}

/* b424: the volume keys.  b406 input-cap showed event0 (gpio-keys) has
 * KEY_VOLUMEUP 115 and event1 (mtk-pmic-keys) has KEY_VOLUMEDOWN 114 +
 * KEY_POWER 116, while the touchscreen (event2) also advertises KEY_POWER.
 * Read the two key nodes independently (evdev allows multiple readers; MMI
 * keeps its own fd) and log every EV_KEY so the kernel half is provable.
 * The consumer half is audio_server's SubscribeKeyEvent: it succeeds only
 * after MMI SA 3101 is published (key_sub_tick records the hilog result).
 * Opt-out: /data/service/el1/public/kpad/no_key_raw. */
static void key_tick(long now)
{
    static long next, last_report;
    static int picked, nfds, fds[8];
    static char knodes[8][96];
    static unsigned long long total, volup, voldown, power, other, win;
    if (now < 8) return;
    if (now < next) return;
    next = now + 1;
    if (access("/data/service/el1/public/kpad/no_key_raw", F_OK) == 0) return;
    if (!picked) {
        picked = 1;
        DIR *d = opendir("/sys/class/input");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL && nfds < 8) {
                if (strncmp(e->d_name, "event", 5) || e->d_name[5] < '0' || e->d_name[5] > '9') continue;
                char p[256], nm[96] = "";
                snprintf(p, sizeof p, "/sys/class/input/%s/device/name", e->d_name);
                read_attr(p, nm, sizeof nm);
                if (!strstr(nm, "gpio-keys") && !strstr(nm, "pmic-keys") &&
                    !strstr(nm, "mtk-pmic")) continue;
                snprintf(p, sizeof p, "/dev/input/%s", e->d_name);
                int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd < 0) continue;
                fds[nfds] = fd;
                snprintf(knodes[nfds], sizeof knodes[0], "/dev/input/%s (%s)", e->d_name, nm);
                nfds++;
            }
            closedir(d);
        }
        klog("key-raw: reading %d key node(s) (gpio-keys / mtk-pmic-keys); volume up=115, down=114, power=116", nfds);
    }
    for (int i = 0; i < nfds; i++) {
        struct input_event ev[32];
        for (;;) {
            ssize_t r = read(fds[i], ev, sizeof ev);
            if (r <= 0) break;
            int n = (int)(r / (ssize_t)sizeof(struct input_event));
            for (int j = 0; j < n; j++) {
                if (ev[j].type != EV_KEY) continue;
                total++;
                win++;
                const char *kn = "OTHER";
                if (ev[j].code == 115) { volup++; kn = "VOLUMEUP"; }
                else if (ev[j].code == 114) { voldown++; kn = "VOLUMEDOWN"; }
                else if (ev[j].code == 116) { power++; kn = "POWER"; }
                else other++;
                klog("key-raw: KEY code=%d (%s) value=%d node=%s", ev[j].code, kn, ev[j].value, knodes[i]);
            }
        }
    }
    if (win && now - last_report >= 2) {
        last_report = now;
        klog("key-raw: events=%llu volup=%llu voldown=%llu power=%llu other=%llu nodes=%d",
             total, volup, voldown, power, other, nfds);
        win = 0;
    }
}

/* b424: evidence for the consumer half of the volume keys.  audio_server logs
 * "RegisterVolumeKeyInfo keyType: Volume ... Regist Success: true" only when
 * MMI SA 3101 is already published; its first attempt at ~t+3 s always loses
 * that race (b422) and the retry at ~t+7 s succeeds (b4xx hb.log).  Record the
 * counters and the last success/failure line. */
static void key_sub_tick(long now)
{
    static long next;
    static int done;
    if (done || now < 90) return;
    if (now < next) return;
    next = now + 30;
    FILE *f = fopen("/data/harmony-logs/hilog-boot-all.log", "r");
    if (!f) {
        klog("key-sub: hilog-boot-all.log not readable errno=%d", errno);
        return;
    }
    char line[512], lastok[220] = "", lastfail[220] = "";
    int first = 0, ok = 0, fail = 0;
    while (fgets(line, sizeof line, f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (strstr(line, "SubscribeVolumeKeyEvents: first time")) first++;
        else if (strstr(line, "RegisterVolumeKeyInfo keyType: Volume")) {
            if (strstr(line, "Regist Success: true")) {
                ok++;
                snprintf(lastok, sizeof lastok, "%s", line);
            } else {
                fail++;
                snprintf(lastfail, sizeof lastfail, "%s", line);
            }
        }
    }
    fclose(f);
    klog("key-sub: volume key subscribe attempts=%d ok=%d fail=%d", first, ok, fail);
    if (lastfail[0]) klog("key-sub: last fail: %s", lastfail);
    if (lastok[0]) klog("key-sub: last ok: %s", lastok);
    if (ok > 0) done = 1;
    else if (now > 400) done = 1;
}

static void battery_tick(void)
{
    static long next;
    static int shots;
    long now = mono_sec();
    if (shots >= 2 || now < 120) return;
    if (now < next) return;
    next = now + 240;
    shots++;
    DIR *d = opendir("/sys/class/power_supply");
    if (!d) { klog("battery: /sys/class/power_supply missing"); return; }
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d)) != NULL && n < 6) {
        if (e->d_name[0] == '.') continue;
        char dir[160], type[32] = "", present[16] = "", cap[16] = "", status[32] = "", health[32] = "";
        snprintf(dir, sizeof dir, "/sys/class/power_supply/%s", e->d_name);
        size_t n1 = strlen(dir);
        snprintf(dir + n1, sizeof dir - n1, "/type"); read_attr(dir, type, sizeof type);
        snprintf(dir + n1, sizeof dir - n1, "/present"); read_attr(dir, present, sizeof present);
        snprintf(dir + n1, sizeof dir - n1, "/capacity"); read_attr(dir, cap, sizeof cap);
        snprintf(dir + n1, sizeof dir - n1, "/status"); read_attr(dir, status, sizeof status);
        snprintf(dir + n1, sizeof dir - n1, "/health"); read_attr(dir, health, sizeof health);
        klog("battery: %s type=%s present=%s capacity=%s%% status=%s health=%s",
             e->d_name, type[0] ? type : "?", present[0] ? present : "-", cap[0] ? cap : "-",
             status[0] ? status : "-", health[0] ? health : "-");
        n++;
    }
    closedir(d);
    if (!n) klog("battery: no power_supply entries");
}

/* b397: SceneBoard's OobeService (SCBOobeManager) launches
 * com.huawei.hmos.hwstartupguide while settingsdata's user_setup_complete /
 * device_provisioned are not "1".  On this port the OOBE web app never
 * finishes: b394's guide_tick() watchdog kills it at t>=150, SceneBoard
 * immediately starts it again, and the user sees the guide's black window with
 * its rotating 214x214 loading square over and over ("斜向小方块→黑屏"), then
 * only the status bar.  The watchdog was only suppressing the symptom.
 *
 * SettingsData is a DataShare provider whose RDB file is plain SQLite:
 *   table SETTINGSDATA                    (KEYWORD,VALUE) shared
 *   table USER_SETTINGSDATA_100           (KEYWORD,VALUE) per user 100
 *   table USER_SETTINGSDATA_SECURE_100    (KEYWORD,VALUE) secure
 * (SettingsDataConfig.ets; the emulator branch in SettingsDBHelper.ets marks
 * OOBE complete with exactly device_provisioned=1 in SETTINGSDATA and
 * basic_statement_agreed/user_setup_complete/is_ota_finished=1 in the secure
 * table).  The DB lives in the SettingsData sandbox, so the real path is
 * /data/app/el{1,2}/{0,100}/database/com.ohos.settingsdata/entry/rdb/
 * settingsdata.db.  b396's logs show SettingsData first written in el1 (the
 * app picks EL1 when the el2 file is absent/short), so el1/0 is the expected
 * path; the other three are checked for safety.
 *
 * We run /system/bin/sqlite3 (shipped in the image) at t>=5, i.e. before
 * SettingsData is started on the normal boot.  INSERT/UPDATE is idempotent:
 * only missing keys are inserted and VALUE<>'1' rows are corrected.  Because
 * it is a direct DB write there is no DataShare notify; doing it before
 * SettingsData starts means SceneBoard's first read already sees "1".
 * /data/service/el1/public/kpad/allow_startupguide still opts out of both the
 * OOBE write and the watchdog (kept for the b394 regression path). */
static const char *const oobe_tables[] = {
    "SETTINGSDATA", "USER_SETTINGSDATA_100", "USER_SETTINGSDATA_SECURE_100"
};
static const char *const oobe_keys[] = {
    "user_setup_complete", "device_provisioned", "basic_statement_agreed", "is_ota_finished"
};
static void oobe_tick(long now)
{
    static long next;
    static int attempts, done, missing_logged;
    if (done)
        return;
    if (now < 5)
        return;
    if (now < next)
        return;
    attempts++;
    /* b399: back to the b397 cadence (2 s, then 10 s).  b398's 1 s sqlite3
     * write loop ran while SceneBoard/SettingsData were reading the same DB
     * and the boot ended black; the OOBE write did succeed in b397 at t=245
     * with this cadence. */
    next = now + (attempts > 20 ? 10 : 2);
    if (access("/data/service/el1/public/kpad/allow_startupguide", F_OK) == 0) {
        done = 1;
        klog("oobe: skipped (allow_startupguide present; watchdog also opt-out)");
        return;
    }
    const char *db = NULL;
    for (size_t i = 0; i < sizeof(oobe_dbs) / sizeof(oobe_dbs[0]); i++) {
        if (access(oobe_dbs[i], R_OK | W_OK) == 0) {
            db = oobe_dbs[i];
            break;
        }
    }
    if (!db) {
        if (!missing_logged) {
            missing_logged = 1;
            klog("oobe: settingsdata.db not found yet (el1/el2 x 0/100); will retry");
        }
        if (now > 600)
            done = 1;
        return;
    }
    int failed = 0;
    for (size_t ti = 0; ti < sizeof(oobe_tables) / sizeof(oobe_tables[0]); ti++) {
        char sql[4096];
        size_t used = (size_t)snprintf(sql, sizeof sql,
            "UPDATE %s SET VALUE='1' WHERE KEYWORD IN ('%s','%s','%s','%s') AND VALUE<>'1';",
            oobe_tables[ti], oobe_keys[0], oobe_keys[1], oobe_keys[2], oobe_keys[3]);
        for (size_t ki = 0; ki < sizeof(oobe_keys) / sizeof(oobe_keys[0]) && used < sizeof sql; ki++) {
            used += (size_t)snprintf(sql + used, sizeof sql - used,
                "INSERT INTO %s(KEYWORD,VALUE) SELECT '%s','1' WHERE NOT EXISTS "
                "(SELECT 1 FROM %s WHERE KEYWORD='%s');",
                oobe_tables[ti], oobe_keys[ki], oobe_tables[ti], oobe_keys[ki]);
        }
        char err[256] = "";
        if (oobe_sqlite(db, sql, err, sizeof err) != 0) {
            failed = 1;
            if (attempts <= 3 || attempts % 30 == 0) {
                for (char *c = err; *c; c++)
                    if (*c == '\n' || *c == '\r') *c = ' ';
                klog("oobe: %s still not writable (attempt #%d): %.180s", oobe_tables[ti], attempts, err);
            }
            break;
        }
    }
    if (!failed) {
        done = 1;
        klog("oobe: user_setup_complete/device_provisioned/basic_statement_agreed/is_ota_finished=1 "
             "in SETTINGSDATA + USER_SETTINGSDATA_100 + USER_SETTINGSDATA_SECURE_100 (%s)", db);
    } else if (now > 600) {
        done = 1;
        klog("oobe: giving up after %d attempts; OOBE mask may remain", attempts);
    }
}

/* b384: the decisive probe the b383 hilog ring could never give.
 *
 * The renderer's allocator_proxy and the host's GRALLOC lines are emitted in
 * the first second of the renderer's life, long before the first `hilog -x -P`
 * snapshot, and this image's hilog ring keeps well under a second of boot-time
 * traffic.  So neither "AllocMem failed" nor its absence proved anything.  In
 * the same mount namespace the HDF hosts inherit, open the alias exactly as
 * the donor gralloc does (O_RDONLY) and run DMA_HEAP_IOCTL_ALLOC for the
 * screen size with heap_flags 0 (what mainline accepts) and 0x41 (what the
 * donor's SelectHeapFlags computes for CPU_READ|MEM_DMA|MEM_FB = 0x49).
 * Expect 0 -> success and 0x41 -> EINVAL on an Android 6.6 dma-heap. */
struct dma_heap_alloc_req {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};
#define KPAD_DMA_HEAP_IOC_MAGIC 'H'
#define KPAD_DMA_HEAP_IOCTL_ALLOC _IOWR(KPAD_DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_alloc_req)
#define KPAD_SCREEN_HEAP_BYTES (1880ULL * 3008ULL * 4ULL)
_Static_assert(sizeof(struct dma_heap_alloc_req) == 24, "dma_heap_allocation_data layout");
_Static_assert(KPAD_DMA_HEAP_IOCTL_ALLOC == 0xc0184800UL, "DMA_HEAP_IOCTL_ALLOC number");

static void heap_selftest_alloc(const char *path, int want_maj, int want_min,
                                uint64_t len, uint64_t flags)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        klog("dma_heap: selftest %s stat errno=%d", path, errno);
        return;
    }
    int maj = (int)major(st.st_rdev), min = (int)minor(st.st_rdev);
    int rdev_ok = (maj == want_maj && min == want_min);
    errno = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int oerr = (fd < 0) ? errno : 0;
    struct dma_heap_alloc_req req;
    memset(&req, 0, sizeof req);
    req.len = len;
    req.fd_flags = (uint32_t)(O_RDWR | O_CLOEXEC);
    req.heap_flags = flags;
    errno = 0;
    int rc = (fd >= 0) ? ioctl(fd, KPAD_DMA_HEAP_IOCTL_ALLOC, &req) : -1;
    int e = errno;
    klog("dma_heap: selftest %s rdev=%d:%d%s mode=%04o open=%s(errno=%d) "
         "alloc[len=%llu flags=0x%llx]=%s(rc=%d errno=%d out_fd=%d)",
         path, maj, min, rdev_ok ? "" : " MISMATCH",
         (unsigned)(st.st_mode & 07777), fd >= 0 ? "ok" : "FAIL", oerr,
         (unsigned long long)len, (unsigned long long)flags,
         (fd >= 0 && rc == 0) ? "OK" : "FAIL", rc, e, req.fd);
    if (fd >= 0 && rc == 0)
        close((int)req.fd);
    if (fd >= 0)
        close(fd);
}

/* b387: a child process tests the two CPU-mapping paths the renderer's
 * kms_swrast uses.  The direct dma-buf fd is what libgpumapfix maps, and the
 * DRM prime-import + MAP_DUMB path is the one that SIGBUSed in b386.  A child
 * is used so a SIGBUS cannot kill paramd; the parent logs the outcome. */
static void mmap_selftest_child(const char *heap, int mode)
{
    alarm(5);
    int h = open(heap, O_RDONLY | O_CLOEXEC);
    if (h < 0)
        _exit(20);
    struct dma_heap_alloc_req req;
    memset(&req, 0, sizeof req);
    req.len = 23101440ULL;
    req.fd_flags = (uint32_t)(O_RDWR | O_CLOEXEC);
    req.heap_flags = 0;
    if (ioctl(h, KPAD_DMA_HEAP_IOCTL_ALLOC, &req) != 0)
        _exit(21);
    const size_t len = 23101440;
    void *p = MAP_FAILED;
    if (mode == 0) {
        p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, (int)req.fd, 0);
        if (p == MAP_FAILED)
            _exit(22);
    } else {
        int drm = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (drm < 0)
            _exit(23);
        struct drm_prime_handle ph;
        memset(&ph, 0, sizeof ph);
        ph.fd = (int32_t)req.fd;
        if (ioctl(drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) != 0)
            _exit(24);
        struct drm_mode_map_dumb md;
        memset(&md, 0, sizeof md);
        md.handle = ph.handle;
        if (ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0)
            _exit(25);
        p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, drm, (off_t)md.offset);
        if (p == MAP_FAILED)
            _exit(26);
    }
    volatile unsigned char *q = (volatile unsigned char *)p;
    q[0] = 0x5a;
    q[len / 2] = 0x3c;
    q[len - 1] = 0xa5;
    _exit(0);
}

static void mmap_selftest(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    static const struct { const char *name; int mode; } tests[] = {
        { "direct-dmabuf", 0 },
        { "drm-import-mapdumb", 1 },
    };
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            mmap_selftest_child("/dev/dma_heap/system_heap", tests[i].mode);
            _exit(29);
        }
        if (pid < 0) {
            klog("mmap selftest: %s fork failed errno=%d", tests[i].name, errno);
            continue;
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) {
            klog("mmap selftest: %s waitpid failed errno=%d", tests[i].name, errno);
            continue;
        }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            klog("mmap selftest: %s ok (len=23101440 first/mid/last written)",
                 tests[i].name);
        } else if (WIFSIGNALED(st)) {
            klog("mmap selftest: %s FAILED signal=%d", tests[i].name, WTERMSIG(st));
        } else {
            klog("mmap selftest: %s FAILED exit=%d", tests[i].name,
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        }
    }
}

static void heap_selftest(void)
{
    int maj = 0, min = 0;
    (void)heap_dev_from_file("/sys/class/dma_heap/system/dev", &maj, &min);
    heap_selftest_alloc("/dev/system_heap2", maj, min, 4096, 0);
    heap_selftest_alloc("/dev/system_heap2", maj, min, KPAD_SCREEN_HEAP_BYTES, 0);
    heap_selftest_alloc("/dev/system_heap2", maj, min, KPAD_SCREEN_HEAP_BYTES, 0x41);
    heap_selftest_alloc("/dev/dma_heap/system_heap", maj, min, KPAD_SCREEN_HEAP_BYTES, 0);
    heap_selftest_alloc("/dev/dma_heap/system_heap", maj, min, KPAD_SCREEN_HEAP_BYTES, 0x41);
    heap_selftest_alloc("/dev/dma_heap/system", maj, min, KPAD_SCREEN_HEAP_BYTES, 0);
    mmap_selftest();
}

static void setup_display_heaps(void)
{
    int maj = 0, min = 0;
    int have_system = (heap_dev_from_file("/sys/class/dma_heap/system/dev", &maj, &min) == 0);
    if (!have_system) {
        struct stat st;
        if (stat("/dev/dma_heap/system", &st) == 0 && S_ISCHR(st.st_mode)) {
            maj = (int)major(st.st_rdev);
            min = (int)minor(st.st_rdev);
            have_system = 1;
        }
    }
    (void)mkdir("/dev/dma_heap", 0755);
    (void)chmod("/dev/dma_heap", 0755);
    if (!have_system) {
        klog("dma_heap: no system heap in sysfs or /dev; display buffers stay broken");
        return;
    }
    ensure_heap_node("/dev/dma_heap/system", maj, min);
    const char *aliases[] = {
        "/dev/dma_heap/system_heap",   /* GrallocDmabufBackend default */
        "/dev/dma_heap/system_heap2",  /* same name through the dmabufheap helper */
        "/dev/system_heap2",           /* special case: open("/dev/system_heap2") */
    };
    for (unsigned i = 0; i < sizeof aliases / sizeof aliases[0]; i++)
        ensure_heap_node(aliases[i], maj, min);
    int mm_maj = 0, mm_min = 0;
    if (heap_dev_from_file("/sys/class/dma_heap/mtk_mm/dev", &mm_maj, &mm_min) == 0) {
        ensure_heap_node("/dev/dma_heap/cpa_heap", mm_maj, mm_min);
        ensure_heap_node("/dev/dma_heap/tiny_heap", mm_maj, mm_min);
    } else {
        ensure_heap_node("/dev/dma_heap/cpa_heap", maj, min);
        ensure_heap_node("/dev/dma_heap/tiny_heap", maj, min);
    }
    int un_maj = 0, un_min = 0;
    if (heap_dev_from_file("/sys/class/dma_heap/system-uncached/dev", &un_maj, &un_min) == 0)
        ensure_heap_node("/dev/dma_heap/protect_heap", un_maj, un_min);
    else
        ensure_heap_node("/dev/dma_heap/protect_heap", maj, min);
    klog("dma_heap: system=%d:%d aliased to /dev/system_heap2, system_heap, tiny_heap, cpa_heap, protect_heap",
         maj, min);
    heap_selftest();
}

/* Make a world-writable log directory so services running as graphics/bootanimation
 * can drop their stderr where the host can read it. */
/* The log directory is in the DSU userdata.  Files are created 0666 (the
 * directory 0777) because renderer/HDF/hilogd wrappers run as their own uids;
 * dsu_init_kpad truncates them at boot, this only repairs missing entries. */
static void ensure_harmony_logs(void)
{
    (void)mkdir(KPAD_LOG_DIR, 0777);
    (void)chmod(KPAD_LOG_DIR, 0777);
    static const char *files[] = {
        "paramd.log", "paramd.log.tail", "render-direct.log", "render-crash.log",
        "drm-probe.log", "hdf-composer-hilog.log", "hdf-composer_host.log",
        "hdf-allocator_host.log", "hilogd.log", "render-service.log",
        "bootanimation.log", "hook.log", "hdi.log", "desktop_install.log",
        "appspawn.log", "composer-loaded", "heap-trace.log",
        "init.log", "net-kmsg.log",
    };
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
        char p[192];
        snprintf(p, sizeof p, "%s/%s", KPAD_LOG_DIR, files[i]);
        int fd = open(p, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) {
            (void)fchmod(fd, 0666);
            close(fd);
        }
    }
    int fd = open(KLOG_DATA, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
    if (fd >= 0) {
        (void)fchmod(fd, 0666);
        close(fd);
    }
}

static void dsu_logs_dir(void)
{
    (void)mkdir("/metadata/gsi/dsu/logs", 0777);
    (void)chmod("/metadata/gsi/dsu/logs", 0777);
    (void)chmod("/dev", 0777);
    (void)chmod("/metadata/gsi/dsu", 0777);
    ensure_harmony_logs();
    klog("logs dir ready");
}

/* hilogd runs from init at pre-init, before paramd is reached, and its own
 * startup needs both directories to exist and to be usable by uid logd.  The
 * DSU userdata can be blank, so make sure they are (re)created every tick. */
static void ensure_hilog_dirs(void)
{
    (void)mkdir("/dev/unix/socket", 0777);
    (void)chmod("/dev/unix/socket", 0777);
    (void)mkdir("/data/log", 0775);
    (void)mkdir("/data/log/hilog", 0755);
    (void)chmod("/data/log/hilog", 0755);
    (void)chown("/data/log/hilog", 1036, 1007);   /* logd:log */
    (void)mkdir("/data/log/dict", 0755);
    (void)chmod("/data/log/dict", 0755);
    (void)chown("/data/log/dict", 1036, 1007);
}

/* Wrappers run as non-root and their big logs live in /data/harmony-logs.
 * collect_dev_logs mirrors them (incrementally) into the 72 MB /metadata
 * partition, because that is what the host can read back from Android.
 *
 * b349-logprobe moved this call out of the poll-timeout branch so it runs
 * every second.  b353-data-logs keeps the raw-descriptor accounting but:
 *   - sources prefer /data/harmony-logs/<name>, then fall back to /dev/<name>;
 *   - every file has a ceiling, so the 72 MB /metadata cannot be filled by a
 *     still-growing renderer/HDF log;
 *   - /dev/paramd.log (or its /data fallback) is copied continuously to
 *     /metadata/gsi/dsu/paramd.log.  Before this, logcatcher copied it once at
 *     t~100 s; that single snapshot is why every "paramd log stops at t=100"
 *     sample looked identical even while paramd kept running.
 *   - /dev, /data and /metadata free space are logged every minute. */
static long collect_err_beat;
static long collect_space_beat;
static long collect_reserve_beat;

static void collect_copy(const char *src, const char *dst, long *off, long cap,
                         long now)
{
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    long o = *off;
    if (o > (long)st.st_size)
        o = 0;
    if (o == (long)st.st_size)
        return;
    if (cap && o >= cap)
        return;
    /* b378: cap the destination too.  A rotating source (paramd.log) resets
     * its offset to 0 every 256 KiB, so the source-offset check above never
     * stopped the mirror; /metadata could still be filled by one file. */
    struct stat dstst;
    long dsize = 0;
    if (stat(dst, &dstst) == 0)
        dsize = (long)dstst.st_size;
    if (cap && dsize >= cap)
        return;
    long room = cap ? cap - dsize : 0;
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return;
    if (lseek(in, o, SEEK_SET) != o) {
        close(in);
        return;
    }
    int out = open(dst, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (out < 0) {
        if (now >= collect_err_beat) {
            collect_err_beat = now + 60;
            klog("collect: %s open failed errno=%d", dst, errno);
        }
        close(in);
        return;
    }
    char buf[4096];
    long pos = o;
    for (;;) {
        size_t want = sizeof buf;
        if (cap && pos + (long)want > cap)
            want = (size_t)(cap - pos);
        if (room > 0 && (long)want > room)
            want = (size_t)room;
        if (!want)
            break;
        ssize_t n = read(in, buf, want);
        if (n <= 0)
            break;
        ssize_t w = 0;
        while (w < n) {
            ssize_t k = write(out, buf + w, (size_t)(n - w));
            if (k <= 0) {
                if (now >= collect_err_beat) {
                    collect_err_beat = now + 60;
                    klog("collect: %s append failed errno=%d at offset %ld "
                         "(source %ld bytes)", dst, errno, pos, (long)st.st_size);
                }
                goto done;
            }
            w += k;
        }
        pos += w;
        if (cap)
            room -= w;
    }
done:
    close(out);
    close(in);
    *off = pos;
}

static void space_info(const char *label, const char *path)
{
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) {
        klog("space: %s statvfs failed errno=%d", label, errno);
        return;
    }
    unsigned long long fr = (unsigned long long)sv.f_bavail * sv.f_frsize;
    unsigned long long tot = (unsigned long long)sv.f_blocks * sv.f_frsize;
    unsigned long long used = tot - (unsigned long long)sv.f_bfree * sv.f_frsize;
    klog("space: %s free=%lluKB total=%lluKB used=%lluKB", label,
         fr / 1024, tot / 1024, used / 1024);
}

/* One-time proof for the next boot: the actual /dev filesystem size/mount
 * options and the size of every log that used to live there. */
static void dev_log_report(void)
{
    space_info("dev", "/dev");
    space_info("data", "/data");
    FILE *f = fopen("/proc/mounts", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char dev[128], mnt[128];
            if (sscanf(line, "%127s %127s", dev, mnt) == 2 && !strcmp(mnt, "/dev")) {
                char *nl = strchr(line, '\n');
                if (nl)
                    *nl = 0;
                klog("dev: mount %.360s", line);
                break;
            }
        }
        fclose(f);
    }
    static const char *files[] = {
        "paramd.log", "render-direct.log", "render-crash.log", "drm-probe.log",
        "hdf-composer-hilog.log", "hdf-composer_host.log", "hdf-allocator_host.log",
        "hilogd.log", "render-service.log", "bootanimation.log", "hook.log",
        "hdi.log", "heap-trace.log",
    };
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
        char p[192];
        struct stat st;
        long ds = -1, hs = -1;
        snprintf(p, sizeof p, "/dev/%s", files[i]);
        if (stat(p, &st) == 0)
            ds = (long)st.st_size;
        snprintf(p, sizeof p, "%s/%s", KPAD_LOG_DIR, files[i]);
        if (stat(p, &st) == 0)
            hs = (long)st.st_size;
        klog("dev: file %s dev=%ld data=%ld", files[i], ds, hs);
    }
}

static void collect_replace(const char *src, const char *dst, long cap,
                            long *last_size, long *last_mtime);

static void collect_dev_logs(void)
{
    static const struct { const char *name; long cap; } items[] = {
        { "bootanimation.log", 1 * 1024 * 1024 },
        { "render-service.log", 1 * 1024 * 1024 },
        { "render-direct.log", 4 * 1024 * 1024 },
        { "render-crash.log", 1 * 1024 * 1024 },
        /* b417: kbase UAPI handshake probe output (GPU P0; renderer still softpipe). */
        { "gpu-probe.log", 256 * 1024 },
        { "gpu-egl-probe.log", 256 * 1024 },
        /* b420: touch diagnostic log (b416 FAIL/REOPEN/SYNTH) mirrored to metadata. */
        { "input_compat.log", 512 * 1024 },
        /* b425: composer present/skip record (kmsg-independent, every frame). */
        { "composer-stats.log", 512 * 1024 },
        { "drm-probe.log", 2 * 1024 * 1024 },
        { "hdf-composer_host.log", 2 * 1024 * 1024 },
        { "hdf-allocator_host.log", 2 * 1024 * 1024 },
        { "hdf-composer-hilog.log", 2 * 1024 * 1024 },
        /* b384: the allocator_host heaptrace preload's open/ioctl evidence. */
        { "heap-trace.log", 512 * 1024 },
        { "hook.log", 2 * 1024 * 1024 },
        /* b424: PID1 init.log (periph load results) and the post-load
         * kmsg snapshot that keeps the Unknown symbol lines. */
        { "init.log", 512 * 1024 },
        { "net-kmsg.log", 512 * 1024 },
        { "appspawn.log", 1 * 1024 * 1024 },
        /* b371: SA 1301 / DataShare boot evidence.  The fixed-name combined
         * files are written by kpad_boot_logs.sh; they survive the install
         * script being cut off before its final diagnostics. */
        { "hilog-boot-all.log", 2 * 1024 * 1024 },
        { "hilog-boot-samgr.log", 1 * 1024 * 1024 },
        { "hilog-boot-safwk.log", 512 * 1024 },
        { "hilog-boot-kvdataservice.log", 512 * 1024 },
        { "hilog-boot-kvmetamanager.log", 256 * 1024 },
        { "hilog-boot-cryptomanager.log", 256 * 1024 },
        { "hilog-boot-huks.log", 512 * 1024 },
        { "hilog-boot-xcollie.log", 512 * 1024 },
        /* b379: the software HUKS fallback's key/exist/generate audit trail
         * (GetRootKey checks, key generation, AES-GCM errors).  The real HUKS
         * SA 3510 remains absent; this file proves whether the distributeddata
         * framework's root-key dependency was served by the fallback. */
        { "huks_soft.log", 256 * 1024 },
        /* b380: the Settings/DataShare path that blocks SceneBoard's
         * `initThemeService` -> settings.getValueSync() on the main thread.
         * DataShareServiceImpl/DataShareDbConfig/DataProviderConfig log the
         * per-request cost, AppConnectManager/ExtensionAbilityManager log the
         * silent-proxy extension connect, and DHDM/device_manager log the
         * ~20 s `GetLocalDeviceInfo` IPC that keeps SA 1301's workers busy.
         * Without these the 30 s stall below is only visible as XCollie
         * timers and a truncated `end` of hilog-distributeddata-all.log. */
        { "hilog-boot-datashare.log", 1 * 1024 * 1024 },
        { "hilog-boot-datasharedb.log", 512 * 1024 },
        { "hilog-boot-dataprovider.log", 512 * 1024 },
        { "hilog-boot-appconnect.log", 512 * 1024 },
        { "hilog-boot-extconnect.log", 512 * 1024 },
        { "hilog-boot-dhdm.log", 512 * 1024 },
        { "hilog-boot-devicemanager.log", 512 * 1024 },
        /* b381: AMS-side proof of the ConnectExtension -1 branch:
         * AppConnectManager in appconnect, AMS/ServiceExt here, and SA_CLIENT's
         * "GetSaWrap SA:180 not start" if ConnectSA is the one failing. */
        { "hilog-boot-amsconnect.log", 512 * 1024 },
        { "hilog-boot-serviceext.log", 512 * 1024 },
        { "hilog-boot-saclient.log", 256 * 1024 },
        /* b382: the BMSQuery extension lookup (ExplicitQueryExtension /
         * QueryExtensionAbilityInfoByUri / GetResponseUserId) that decides
         * whether the user-100 DATASHARE request resolves to the user-0
         * SettingsData entry. */
        { "hilog-boot-bmsquery.log", 512 * 1024 },
        /* b394: AppKit's JS_ERROR message/stack for the SceneBoard kill storm. */
        { "hilog-boot-appkit.log", 512 * 1024 },
        { "hilog-boot-installd.log", 512 * 1024 },
        { "kpad-boot-pids.log", 256 * 1024 },
        { "hilog-distributeddata-all.log", 4 * 1024 * 1024 },
        { "hilog-huks_service-all.log", 256 * 1024 },
        /* b376: first-boot BMS/el5 evidence.  b375's per-pid collectors did
         * not cover installs (SA 511) or el5_filekey_manager (SA 8250); the
         * 4 MiB hilog-boot-all mirror cuts before the user-100 preinstall. */
        { "hilog-installs-all.log", 1 * 1024 * 1024 },
        { "hilog-el5_filekey_manager-all.log", 256 * 1024 },
        { "hilog-el5_filekey_man-all.log", 512 * 1024 },
        { "bms-timeout-fault.log", 256 * 1024 },
    };
    /* Only append bytes produced since the previous tick.  Copying the whole
     * file every second duplicated every line instead of collecting it. */
    static long copied[sizeof items / sizeof items[0]];
    static long paramd_logs_off, paramd_root_off, install_root_off;
    long now = mono_sec();
    ensure_hilog_dirs();
    klog_rotate_if_needed(now);
    if (now >= collect_space_beat) {
        collect_space_beat = now + 60;
        struct statvfs sv;
        if (statvfs("/metadata/gsi/dsu/logs", &sv) == 0) {
            unsigned long long fr = (unsigned long long)sv.f_bavail * sv.f_frsize;
            unsigned long long tot = (unsigned long long)sv.f_blocks * sv.f_frsize;
            klog("collect: metadata free=%lluKB total=%lluKB", fr / 1024, tot / 1024);
        }
        space_info("dev", "/dev");
        space_info("data", "/data");
    }
    {
        /* b378: keep 4 MiB for the 2 MiB kmsg ring, the boot-cause file and
         * the hilog dictionary.  On b377 f2fs hit ENOSPC at t=83 and every
         * later mirror write was lost; stop writing our diagnostic mirrors
         * before that happens. */
        struct statvfs rsv;
        if (statvfs("/metadata/gsi/dsu/logs", &rsv) == 0) {
            unsigned long long fr = (unsigned long long)rsv.f_bavail * rsv.f_frsize;
            if (fr < 4ULL * 1024 * 1024) {
                if (now >= collect_reserve_beat) {
                    collect_reserve_beat = now + 60;
                    klog("collect: metadata free=%lluKB below 4MiB reserve; mirrors paused",
                         fr / 1024);
                }
                return;
            }
        }
    }
    for (unsigned i = 0; i < sizeof items / sizeof items[0]; i++) {
        char src[192], dst[192];
        struct stat st;
        snprintf(src, sizeof src, "%s/%s", KPAD_LOG_DIR, items[i].name);
        if (stat(src, &st) != 0)
            snprintf(src, sizeof src, "/dev/%s", items[i].name);
        snprintf(dst, sizeof dst, "/metadata/gsi/dsu/logs/%s", items[i].name);
        collect_copy(src, dst, &copied[i], items[i].cap, now);
    }
    /* b386: composer first-frame dumps (full PPMs stay in /data) and their
     * small previews, detail crops and stats, mirrored by whole-file replace. */
    {
        static const char *const names[] = {
            /* b394: composer writes composer-frames.txt directly into
             * /metadata/gsi/dsu/{logs/,} (b393's whole-file replace produced a
             * 3953-byte all-NUL file).  Keep mirroring the previews, plus the
             * stable "last" crop so the frame that is on screen right now can
             * be identified after the fact. */
            "composer-frame-1-small.ppm", "composer-frame-2-small.ppm",
            "composer-frame-3-small.ppm",
            "composer-frame-1-detail.ppm", "composer-frame-2-detail.ppm",
            "composer-frame-3-detail.ppm",
            "composer-frame-last-small.ppm", "composer-frame-last-detail.ppm",
        };
        static long last_size[sizeof names / sizeof names[0]];
        static long last_mtime[sizeof names / sizeof names[0]];
        static int reset;
        if (!reset) {
            char dst[192];
            reset = 1;
            for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
                snprintf(dst, sizeof dst, "/metadata/gsi/dsu/logs/%s", names[i]);
                (void)unlink(dst);
            }
        }
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
            char src[192], dst[192];
            long cap;
            if (strstr(names[i], "composer-frames"))
                cap = 128 * 1024;
            else if (strstr(names[i], "-small"))
                cap = 750 * 1024;
            else
                cap = 320 * 1024;
            snprintf(src, sizeof src, "%s/%s", KPAD_LOG_DIR, names[i]);
            snprintf(dst, sizeof dst, "/metadata/gsi/dsu/logs/%s", names[i]);
            collect_replace(src, dst, cap, &last_size[i], &last_mtime[i]);
        }
    }
    /* The only log that is always current: paramd's own.  b378 keeps only the
     * root copy (/metadata/gsi/dsu/paramd.log); the duplicate under logs/ cost
     * an inode that the new per-pid el5/distributeddata mirrors need. */
    const char *psrc = klog_active_path();
    (void)paramd_logs_off;
    collect_copy(psrc, "/metadata/gsi/dsu/paramd.log", &paramd_root_off,
                 2 * 1024 * 1024, now);
    /* The install script now writes to /data; keep the historical root path. */
    /* b398: the install log is the only channel the analysis always gets, and
     * b397's 1 MiB cap cut it at uptime ~279 (the MMI/OOBE/composer evidence
     * and the per-pid SceneBoard streams were lost).  The script now bounds
     * its raw dumps; keep a 4 MiB mirror so the tail (post-storm evidence)
     * survives. */
    collect_copy(KPAD_LOG_DIR "/desktop_install.log",
                 "/metadata/gsi/dsu/desktop_install.log", &install_root_off,
                 4 * 1024 * 1024, now);
    /* b398: the JS_ERROR text (hisysevent summary / faultlog js-error) and the
     * SA 180/1301/3299 presence timeline are appended here by the install
     * script; mirror it so a truncated desktop_install.log cannot lose it. */
    static long b398_ev_off;
    collect_copy(KPAD_LOG_DIR "/b398-evidence.log",
                 "/metadata/gsi/dsu/logs/b398-evidence.log", &b398_ev_off,
                 2 * 1024 * 1024, now);
    /* b362: op13compat records AppSpawn-child token decisions here (the child
     * is root until setresuid).  The appspawn.log stderr copy is the same
     * text, but this file also carries bm/aa/other sa_main services. */
    static long events_off;
    collect_copy("/metadata/gsi/dsu/op13compat/events.log",
                 "/metadata/gsi/dsu/logs/op13compat-events.log", &events_off,
                 1 * 1024 * 1024, now);
    /* b363: AppSpawn children/apps write SIGABRT/SIGSEGV diagnostics here
     * (libop13compat) because their stdio is /dev/null.  Mirror it so the
     * reason survives even when the install script is cut short. */
    static long app_crash_off;
    collect_copy("/data/local/tmp/kpad-crash/app.log",
                 "/metadata/gsi/dsu/logs/app-crash.log", &app_crash_off,
                 1 * 1024 * 1024, now);
    /* b376: the install script's foundation-per-pid streams are the only
     * complete record of BMS's slow first-boot preinstall (b375: 21098 lines,
     * the final 120 were in desktop_install.log).  Mirror them so the BMS
     * install path and the el5/Installd failure survive a truncated script. */
    static long bms_install_off, bms_boot_off;
    collect_copy("/data/local/tmp/bms-install-hilog.log",
                 "/metadata/gsi/dsu/logs/bms-install-hilog.log", &bms_install_off,
                 2 * 1024 * 1024, now);
    collect_copy("/data/local/tmp/bms-boot-hilog.log",
                 "/metadata/gsi/dsu/logs/bms-boot-hilog.log", &bms_boot_off,
                 1 * 1024 * 1024, now);
}

/* b386: composer frame previews are tiny (<= ~750 KiB) and rewritten every
 * boot.  They must not use collect_copy: the append mirror would keep a
 * previous boot's PPM (same size -> same offset -> skipped) or append a new
 * PPM after the old one, producing an undecodable file.  Copy the whole file
 * when size/mtime changed, skip sources larger than the mirror budget (so no
 * truncated PPM is ever exposed), and reset the destination names on the
 * first tick because /metadata survives a DSU image flash. */
static void collect_replace(const char *src, const char *dst, long cap,
                            long *last_size, long *last_mtime)
{
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    if ((long)st.st_size <= 0 || (long)st.st_size > cap)
        return;
    if (*last_size == (long)st.st_size && *last_mtime == (long)st.st_mtime)
        return;
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (out < 0) {
        close(in);
        return;
    }
    char buf[8192];
    long total = 0;
    int ok = 1;
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        if (n < 0) { ok = 0; break; }
        if (n == 0) break;
        if (total + n > cap) { ok = 0; break; }
        ssize_t w = 0;
        while (w < n) {
            ssize_t k = write(out, buf + w, (size_t)(n - w));
            if (k <= 0) { ok = 0; break; }
            w += k;
        }
        if (!ok) break;
        total += n;
    }
    close(out);
    close(in);
    if (ok && total == (long)st.st_size) {
        *last_size = (long)st.st_size;
        *last_mtime = (long)st.st_mtime;
    } else {
        unlink(dst);
    }
}

/* Is the variant graphic config actually visible at runtime? */
static void variant_probe(void)
{
    static const char *v[] = { "phone", "tablet", "default" };
    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) {
        char path[160];
        snprintf(path, sizeof path,
                 "/system/variant/%s/base/etc/graphic/graphic_config.xml", v[i]);
        int rc = access(path, R_OK);
        klog("variant probe %s rc=%d errno=%d", path, rc, rc ? errno : 0);
    }
}

/* The HDF host redirects its stdio to /data/harmony-logs/hdf-composer_host.log, but the HDF
 * service libraries log through HiLog, not stdio (the earlier hdfprobe showed
 * an empty stdio on this donor).  A composer_host that stays alive while its
 * VDI is never entered is exactly the case where those HiLog lines matter:
 * they carry the LoadVdiSo / vdiAdapter_ / HDI service registration errors.
 * Dump the process's retained HiLog lines to /data/harmony-logs/hdf-composer-hilog.log twice
 * (early and after its first minute) and again whenever the host restarts. */
static pid_t comp_hilog_pid;
static long comp_hilog_next;
static int comp_hilog_runs;
static pid_t comp_hilog_last_pid;
static int comp_hilog_note;

static void comp_hilog_tick(long now)
{
    if (comp_hilog_pid > 0) {
        int st = 0;
        pid_t r = waitpid(comp_hilog_pid, &st, WNOHANG);
        if (r == comp_hilog_pid) {
            klog("drm: composer hilog dump pid=%d done code=%d", (int)comp_hilog_pid,
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1);
            comp_hilog_pid = 0;
        } else if (r < 0 && errno != EINTR) {
            comp_hilog_pid = 0;
        } else {
            return;
        }
    }
    pid_t cpid = hdfsup_slots[1].pid;
    if (cpid <= 0)
        return;
    if (cpid != comp_hilog_last_pid) {
        comp_hilog_last_pid = cpid;
        comp_hilog_runs = 0;
        comp_hilog_next = now + 20;
        return;
    }
    if (comp_hilog_runs >= 2)
        return;
    if (!comp_hilog_next)
        comp_hilog_next = now + 20;
    if (now < comp_hilog_next)
        return;
    if (access("/system/bin/hilog", X_OK)) {
        comp_hilog_next = now + 60;
        return;
    }
    int ce = hilog_connect_errno();
    if (ce != 0) {
        if (!comp_hilog_note || now >= comp_hilog_note + 60) {
            comp_hilog_note = (int)now;
            klog("drm: composer hilog dump skipped (hilog connect errno=%d)", -ce);
        }
        comp_hilog_next = now + 20;
        return;
    }
    pid_t p = fork();
    if (p < 0) {
        klog("drm: composer hilog fork failed errno=%d", errno);
        comp_hilog_next = now + 30;
        return;
    }
    if (p == 0) {
        alarm(10);
        int fd = open_log_file("hdf-composer-hilog.log", 0);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        int nfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (nfd >= 0) {
            dup2(nfd, 0);
            if (nfd > 0) close(nfd);
        }
        dprintf(1, "\n==== composer hilog dump pid=%d run=%d ====\n", (int)cpid,
                comp_hilog_runs + 1);
        char ps[32];
        snprintf(ps, sizeof ps, "%d", (int)cpid);
        execl("/system/bin/hilog", "hilog", "-x", "-P", ps, (char *)NULL);
        dprintf(2, "drm: hilog exec failed errno=%d\n", errno);
        _exit(127);
    }
    comp_hilog_pid = p;
    comp_hilog_runs++;
    comp_hilog_next = now + 60;
    klog("drm: composer hilog dump run=%d pid=%d target=%d", comp_hilog_runs, (int)p,
         (int)cpid);
}

static int p_read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        n--;
    buf[n] = 0;
    return 0;
}


/* b396: force the medium/big CPU clusters at their top frequency while the
 * renderer is Mesa softpipe.  softpipe is a single-threaded scalar rasterizer,
 * so RenderFrame takes 9-21 s at 1880x3008; sugov_ext plus the thermal cap
 * leaves cpu7 at 2.2 GHz (cpuinfo 3.73 GHz) on this MT6991.  A 5 s tick keeps
 * governor=performance and scaling_min_freq=scaling_max_freq=cpuinfo_max_freq
 * for policy4 (cpu4-6) and policy7 (cpu7) only; policy0 (cpu0-3, little) is
 * never touched.  Safety: we revert to the boot-time values when any cpu/soc
 * thermal zone reads >= 90 C, and only retry at <= 86 C; if the kernel clamps
 * scaling_max_freq below the requested value we follow the clamp instead of
 * fighting it; every write failure restores the boot values and is logged.
 * Opt out at runtime with /data/service/el1/public/kpad/no_bigcore_perf. */
#define KPAD_CPU_OPT_OUT "/data/service/el1/public/kpad/no_bigcore_perf"
#define KPAD_CPU_PERF_POLICIES 2
#define KPAD_CPU_PERF_PERIOD 5
#define KPAD_CPU_PERF_LOG_PERIOD 300
#define KPAD_CPU_PERF_TEMP_HIGH 90000
#define KPAD_CPU_PERF_TEMP_LOW 86000
static const char *const cpu_perf_policy[KPAD_CPU_PERF_POLICIES] = { "4", "7" };
static int cpu_perf_orig_set;
static int cpu_perf_orig_ok;
static char cpu_perf_orig_gov[KPAD_CPU_PERF_POLICIES][32];
static long cpu_perf_orig_min[KPAD_CPU_PERF_POLICIES];
static long cpu_perf_orig_max[KPAD_CPU_PERF_POLICIES];
static long cpu_perf_cpuinfo_max[KPAD_CPU_PERF_POLICIES];
static int cpu_perf_applied;
static int cpu_perf_limited;
static int cpu_perf_thermal_hold;
static int cpu_perf_optout_logged;
static int cpu_perf_fail_logged;
static int cpu_perf_thermal_logged;
static int cpu_perf_err;
static long cpu_perf_retry_at;
static long cpu_perf_next_tick;
static long cpu_perf_next_log;

static int cpu_perf_read(const char *policy, const char *leaf, char *buf, size_t cap)
{
    char path[160];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/policy%s/%s", policy, leaf);
    return p_read_text(path, buf, cap);
}

static int cpu_perf_write(const char *policy, const char *leaf, long value)
{
    char path[160], buf[32];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/policy%s/%s", policy, leaf);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return errno ? errno : EIO;
    int n = snprintf(buf, sizeof buf, "%ld\n", value);
    ssize_t w = write(fd, buf, (size_t)n);
    int e = (w == n) ? 0 : (w < 0 ? errno : EIO);
    close(fd);
    return e;
}

static long cpu_perf_read_long(const char *policy, const char *leaf, int *ok)
{
    char b[48];
    *ok = 0;
    if (cpu_perf_read(policy, leaf, b, sizeof b) != 0)
        return 0;
    char *end = NULL;
    long v = strtol(b, &end, 10);
    if (end != b)
        *ok = 1;
    return v;
}

static long cpu_perf_thermal_max(void)
{
    static int scan_logged, fallback_logged;
    DIR *d = opendir("/sys/class/thermal");
    if (!d) {
        if (!scan_logged) {
            scan_logged = 1;
            klog("cpu: /sys/class/thermal opendir failed errno=%d; no temperature guard", errno);
        }
        return -1;
    }
    long mx = -1, any = -1;
    int zones = 0, named = 0;
    char any_type[64] = "";
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "thermal_zone", 12) != 0)
            continue;
        char path[320], type[64];
        snprintf(path, sizeof path, "/sys/class/thermal/%s/type", e->d_name);
        if (p_read_text(path, type, sizeof type) != 0)
            continue;
        char t[32];
        snprintf(path, sizeof path, "/sys/class/thermal/%s/temp", e->d_name);
        if (p_read_text(path, t, sizeof t) != 0)
            continue;
        long v = strtol(t, NULL, 10);
        zones++;
        if (v > any) {
            any = v;
            snprintf(any_type, sizeof any_type, "%s=%s", e->d_name, type);
        }
        if (strstr(type, "cpu") || strstr(type, "soc") || strstr(type, "gpu") ||
            strstr(type, "mtkts")) {
            named++;
            if (v > mx)
                mx = v;
        }
    }
    closedir(d);
    if (!scan_logged) {
        scan_logged = 1;
        klog("cpu: thermal scan zones=%d named(cpu/soc/gpu/mtkts)=%d max=%ld mC", zones, named, mx);
    }
    if (mx < 0 && any >= 0) {
        /* b397: this guest's thermal class often has zones whose type strings
         * are not the host's "cpu-*"/"soc_max" (XPower complained "can't find
         * type [shell_frame]").  Any readable zone is a conservative upper
         * bound guard (>=90 C pauses), so use it instead of disabling the
         * whole b396 feature.  Before b397 the no-match case returned -1 and
         * cpu_perf_tick() kept big-core perf off forever (applied=0 in b396). */
        mx = any;
        if (!fallback_logged) {
            fallback_logged = 1;
            klog("cpu: no cpu/soc/gpu/mtkts thermal type; using max of all zones %s (%ld mC) as guard",
                 any_type, any);
        }
    }
    return mx;
}

static void cpu_perf_restore(const char *why)
{
    if (!cpu_perf_applied)
        return;
    int errors = 0;
    for (int i = 0; i < KPAD_CPU_PERF_POLICIES; i++) {
        const char *p = cpu_perf_policy[i];
        /* min first: it must never exceed the max we are about to write */
        errors |= cpu_perf_write(p, "scaling_min_freq", cpu_perf_orig_min[i]);
        errors |= cpu_perf_write(p, "scaling_max_freq", cpu_perf_orig_max[i]);
        int fd = -1;
        char path[160];
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpufreq/policy%s/scaling_governor", p);
        fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            char gb[40];
            int gl = snprintf(gb, sizeof gb, "%s\n", cpu_perf_orig_gov[i]);
            ssize_t w = write(fd, gb, (size_t)gl);
            if (w != gl)
                errors++;
            close(fd);
        } else {
            errors++;
        }
    }
    cpu_perf_applied = 0;
    cpu_perf_limited = 0;
    klog("cpu: big-core perf restored (%s) errors=%d: policy4 governor=%s min=%ld max=%ld; "
         "policy7 governor=%s min=%ld max=%ld",
         why, errors, cpu_perf_orig_gov[0], cpu_perf_orig_min[0], cpu_perf_orig_max[0],
         cpu_perf_orig_gov[1], cpu_perf_orig_min[1], cpu_perf_orig_max[1]);
}

static int cpu_perf_apply(void)
{
    int errors = 0;
    for (int i = 0; i < KPAD_CPU_PERF_POLICIES; i++) {
        const char *p = cpu_perf_policy[i];
        int ok = 0;
        long target = cpu_perf_cpuinfo_max[i];
        int e = cpu_perf_write(p, "scaling_max_freq", target);
        if (e) {
            klog("cpu: write policy%s scaling_max_freq failed errno=%d (%s)", p, e,
                 strerror(e));
            errors++;
        } else {
            long rb = cpu_perf_read_long(p, "scaling_max_freq", &ok);
            if (ok && rb < target) {
                cpu_perf_limited = 1;
                klog("cpu: policy%s scaling_max clamped by kernel to %ld (requested %ld); "
                     "following the kernel cap", p, rb, target);
            }
        }
        long now_max = cpu_perf_read_long(p, "scaling_max_freq", &ok);
        if (!ok) {
            klog("cpu: cannot read policy%s scaling_max_freq after write", p);
            errors++;
            continue;
        }
        e = cpu_perf_write(p, "scaling_min_freq", now_max);
        if (e) {
            klog("cpu: write policy%s scaling_min_freq failed errno=%d (%s)", p, e,
                 strerror(e));
            errors++;
            continue;
        }
        char path[160];
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpufreq/policy%s/scaling_governor", p);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t w = write(fd, "performance", 11);
            if (w != 11) {
                klog("cpu: write policy%s scaling_governor failed errno=%d (%s)", p,
                     errno, strerror(errno));
                errors++;
            }
            close(fd);
        } else {
            klog("cpu: open policy%s scaling_governor failed errno=%d (%s)", p, errno,
                 strerror(errno));
            errors++;
        }
        klog("cpu: policy%s perf min=%ld max=%ld governor=performance (cpuinfo_max=%ld%s)",
             p, cpu_perf_orig_min[i], now_max, cpu_perf_cpuinfo_max[i],
             cpu_perf_limited ? ", kernel-limited" : "");
    }
    if (errors) {
        cpu_perf_err = errors;
        cpu_perf_applied = 1;    /* let restore() undo whatever was written */
        cpu_perf_restore("write-failure");
        return -1;
    }
    cpu_perf_applied = 1;
    cpu_perf_err = 0;
    klog("cpu: big-core perf applied: policy4/policy7 governor=performance "
         "min=max=cpuinfo_max; thermal guard %d mC high / %d mC low; opt-out %s",
         KPAD_CPU_PERF_TEMP_HIGH, KPAD_CPU_PERF_TEMP_LOW, KPAD_CPU_OPT_OUT);
    return 0;
}

static void cpu_perf_capture(void)
{
    int ok = 1;
    for (int i = 0; i < KPAD_CPU_PERF_POLICIES; i++) {
        const char *p = cpu_perf_policy[i];
        int v = 0;
        if (cpu_perf_read(p, "scaling_governor", cpu_perf_orig_gov[i],
                          sizeof cpu_perf_orig_gov[i]) != 0)
            ok = 0;
        long mn = cpu_perf_read_long(p, "scaling_min_freq", &v);
        if (!v)
            ok = 0;
        cpu_perf_orig_min[i] = mn;
        long mx = cpu_perf_read_long(p, "scaling_max_freq", &v);
        if (!v)
            ok = 0;
        cpu_perf_orig_max[i] = mx;
        long im = cpu_perf_read_long(p, "cpuinfo_max_freq", &v);
        if (!v)
            ok = 0;
        cpu_perf_cpuinfo_max[i] = im;
    }
    cpu_perf_orig_set = 1;
    cpu_perf_orig_ok = ok;
    if (!ok)
        klog("cpu: cannot capture policy4/policy7 governor/min/max/cpuinfo_max; "
             "big-core perf stays off");
}

static void cpu_perf_tick(long now)
{
    if (!cpu_perf_next_tick)
        cpu_perf_next_tick = now;
    if (now < cpu_perf_next_tick)
        return;
    cpu_perf_next_tick = now + KPAD_CPU_PERF_PERIOD;
    if (!cpu_perf_orig_set)
        cpu_perf_capture();
    if (!cpu_perf_orig_ok)
        return;
    long temp = cpu_perf_thermal_max();
    if (access(KPAD_CPU_OPT_OUT, F_OK) == 0) {
        if (cpu_perf_applied)
            cpu_perf_restore("opt-out");
        if (!cpu_perf_optout_logged) {
            cpu_perf_optout_logged = 1;
            klog("cpu: big-core perf disabled: %s exists", KPAD_CPU_OPT_OUT);
        }
        return;
    }
    cpu_perf_optout_logged = 0;
    if (now >= cpu_perf_next_log) {
        cpu_perf_next_log = now + KPAD_CPU_PERF_LOG_PERIOD;
        int ok4 = 0, ok7 = 0;
        char g4[32] = "?", g7[32] = "?";
        if (cpu_perf_read("4", "scaling_governor", g4, sizeof g4) != 0)
            g4[0] = 0;
        if (cpu_perf_read("7", "scaling_governor", g7, sizeof g7) != 0)
            g7[0] = 0;
        long mn4 = cpu_perf_read_long("4", "scaling_min_freq", &ok4);
        long mx4 = cpu_perf_read_long("4", "scaling_max_freq", &ok4);
        long mn7 = cpu_perf_read_long("7", "scaling_min_freq", &ok7);
        long mx7 = cpu_perf_read_long("7", "scaling_max_freq", &ok7);
        klog("cpu: beat temp=%ld mC policy4=%s min=%ld max=%ld policy7=%s min=%ld max=%ld "
             "applied=%d limited=%d hold=%d err=%d",
             temp, g4[0] ? g4 : "?", mn4, mx4, g7[0] ? g7 : "?", mn7, mx7,
             cpu_perf_applied, cpu_perf_limited, cpu_perf_thermal_hold, cpu_perf_err);
    }
    if (temp < 0 && !cpu_perf_applied) {
        if (!cpu_perf_thermal_logged) {
            cpu_perf_thermal_logged = 1;
            klog("cpu: no cpu/soc thermal zone readable; big-core perf stays off");
        }
        return;
    }
    if (cpu_perf_applied) {
        if (temp >= 0 && temp >= KPAD_CPU_PERF_TEMP_HIGH) {
            cpu_perf_thermal_hold = 1;
            cpu_perf_restore("thermal");
            klog("cpu: thermal %ld mC >= %d mC; big-core perf paused", temp,
                 KPAD_CPU_PERF_TEMP_HIGH);
            return;
        }
        /* follow a cap the kernel/thermal engine imposed, and repair drift */
        for (int i = 0; i < KPAD_CPU_PERF_POLICIES; i++) {
            const char *p = cpu_perf_policy[i];
            int ok = 0;
            long mx = cpu_perf_read_long(p, "scaling_max_freq", &ok);
            long mn = cpu_perf_read_long(p, "scaling_min_freq", &ok);
            char gov[32] = "";
            if (!ok || cpu_perf_read(p, "scaling_governor", gov, sizeof gov) != 0)
                continue;
            if (!cpu_perf_limited && mx < cpu_perf_cpuinfo_max[i]) {
                cpu_perf_limited = 1;
                klog("cpu: policy%s scaling_max clamped to %ld after apply; "
                     "following the kernel cap", p, mx);
            }
            long want = cpu_perf_limited ? mx : cpu_perf_cpuinfo_max[i];
            if (mn != want || strcmp(gov, "performance") != 0) {
                klog("cpu: policy%s drifted governor=%s min=%ld max=%ld; restoring "
                     "performance/%ld", p, gov, mn, mx, want);
                cpu_perf_write(p, "scaling_min_freq", want);
                char path[160];
                snprintf(path, sizeof path,
                         "/sys/devices/system/cpu/cpufreq/policy%s/scaling_governor", p);
                int fd = open(path, O_WRONLY | O_CLOEXEC);
                if (fd >= 0) {
                    (void)write(fd, "performance", 11);
                    close(fd);
                }
            }
        }
        return;
    }
    if (cpu_perf_thermal_hold) {
        if (temp < 0 || temp > KPAD_CPU_PERF_TEMP_LOW)
            return;
        cpu_perf_thermal_hold = 0;
        klog("cpu: thermal %ld mC <= %d mC; big-core perf resumes", temp,
             KPAD_CPU_PERF_TEMP_LOW);
    }
    if (temp >= 0 && temp >= KPAD_CPU_PERF_TEMP_HIGH) {
        if (!cpu_perf_thermal_hold) {
            cpu_perf_thermal_hold = 1;
            klog("cpu: thermal %ld mC >= %d mC; big-core perf held off", temp,
                 KPAD_CPU_PERF_TEMP_HIGH);
        }
        return;
    }
    if (now < cpu_perf_retry_at)
        return;
    if (cpu_perf_apply() != 0) {
        cpu_perf_retry_at = now + KPAD_CPU_PERF_LOG_PERIOD;
        if (!cpu_perf_fail_logged) {
            cpu_perf_fail_logged = 1;
            klog("cpu: big-core perf failed errno=%d; boot values kept, retry in %d s",
                 cpu_perf_err, KPAD_CPU_PERF_LOG_PERIOD);
        }
    } else {
        cpu_perf_fail_logged = 0;
    }
}

/* A compact sysfs summary right in paramd.log, independent of the DRM probe
 * binary: the LCD-specific facts are (a) which /sys/class/backlight node the
 * guest actually sees, (b) its range and whether it opens for writing, and
 * (c) that the connector's /sys/class/drm status is connected.  The detailed
 * descriptor/mode/property dump is done by /system/bin/drm_probe. */
static void lcd_probe(void)
{
    char path[300], b[128];
    struct stat st;
    DIR *d = opendir("/sys/class/backlight");
    int n = 0;
    if (!d) {
        klog("lcd: /sys/class/backlight unreadable errno=%d", errno);
    } else {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            n++;
            long cur = -1, mx = -1;
            snprintf(path, sizeof path, "/sys/class/backlight/%s/brightness", e->d_name);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                ssize_t r = read(fd, b, sizeof b - 1);
                close(fd);
                if (r > 0) { b[r] = 0; cur = strtol(b, NULL, 10); }
            }
            snprintf(path, sizeof path, "/sys/class/backlight/%s/max_brightness", e->d_name);
            if (p_read_text(path, b, sizeof b) == 0)
                mx = strtol(b, NULL, 10);
            int wfd = -1, werr = 0, remounted = 0;
            snprintf(path, sizeof path, "/sys/class/backlight/%s/brightness", e->d_name);
            wfd = open(path, O_WRONLY | O_CLOEXEC);
            werr = wfd < 0 ? errno : 0;
            if (wfd >= 0) {
                close(wfd);
            } else if (werr == EROFS) {
                /* Android may have mounted /sys read-only.  The guest's own
                 * mount namespace is the only one affected by this remount. */
                int mr = mount(NULL, "/sys", NULL, MS_REMOUNT, NULL);
                if (mr) mr = mount("sysfs", "/sys", "sysfs", MS_REMOUNT, NULL);
                klog("lcd: /sys remount rw rc=%d errno=%d", mr, mr ? errno : 0);
                remounted = 1;
                wfd = open(path, O_WRONLY | O_CLOEXEC);
                werr = wfd < 0 ? errno : 0;
                if (wfd >= 0) close(wfd);
            }
            char type[64] = "";
            snprintf(path, sizeof path, "/sys/class/backlight/%s/type", e->d_name);
            (void)p_read_text(path, type, sizeof type);
            klog("lcd: backlight %s brightness=%ld max=%ld type=%s open_w=%d errno=%d remounted=%d",
                 e->d_name, cur, mx, type[0] ? type : "?", wfd >= 0 ? 1 : 0, werr, remounted);
        }
        closedir(d);
    }
    if (!n)
        klog("lcd: no /sys/class/backlight nodes visible (LCD backlight maps to a leds node or is absent)");
    /* lcd-ish LED nodes, the alternate donor path */
    d = opendir("/sys/class/leds");
    if (d) {
        struct dirent *e;
        int cnt = 0, hits = 0;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            cnt++;
            if (strstr(e->d_name, "lcd") || strstr(e->d_name, "backlight")) {
                hits++;
                long mx = -1;
                snprintf(path, sizeof path, "/sys/class/leds/%s/max_brightness", e->d_name);
                if (p_read_text(path, b, sizeof b) == 0) mx = strtol(b, NULL, 10);
                snprintf(path, sizeof path, "/sys/class/leds/%s/brightness", e->d_name);
                int wfd = open(path, O_WRONLY | O_CLOEXEC);
                int werr = wfd < 0 ? errno : 0;
                int lremounted = 0;
                if (wfd >= 0) {
                    close(wfd);
                } else if (werr == EROFS) {
                    /* The leds node is the DUT's real backlight; give it the
                     * same sysfs remount retry as the backlight path so a
                     * read-only /sys never silently disables SetDisplayBacklight. */
                    int mr = mount(NULL, "/sys", NULL, MS_REMOUNT, NULL);
                    if (mr) mr = mount("sysfs", "/sys", "sysfs", MS_REMOUNT, NULL);
                    klog("lcd: leds /sys remount rw rc=%d errno=%d", mr, mr ? errno : 0);
                    lremounted = 1;
                    wfd = open(path, O_WRONLY | O_CLOEXEC);
                    werr = wfd < 0 ? errno : 0;
                    if (wfd >= 0) close(wfd);
                }
                klog("lcd: leds %s max=%ld open_w=%d errno=%d remounted=%d",
                     e->d_name, mx, wfd >= 0 ? 1 : 0, werr, lremounted);
            }
        }
        closedir(d);
        klog("lcd: /sys/class/leds entries=%d lcd-like=%d", cnt, hits);
    } else {
        klog("lcd: /sys/class/leds unreadable errno=%d", errno);
    }
    /* connector status straight from sysfs */
    d = opendir("/sys/class/drm");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "card", 4)) continue;
            char status[48] = "?", enabled[48] = "?";
            snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
            (void)p_read_text(path, status, sizeof status);
            snprintf(path, sizeof path, "/sys/class/drm/%s/enabled", e->d_name);
            (void)p_read_text(path, enabled, sizeof enabled);
            klog("lcd: drm %s status=%s enabled=%s", e->d_name, status, enabled);
        }
        closedir(d);
    } else {
        klog("lcd: /sys/class/drm unreadable errno=%d", errno);
    }
    klog("lcd: /dev/dri/card0 %s", stat("/dev/dri/card0", &st) ? "absent" : "present");
}

/* One-shot DRM enumeration probe.  It runs as soon as /dev/dri/card0 exists
 * (created by the bridge/composer for the panel) and once more a minute later
 * to catch any connector state change.  stdout goes to /data/harmony-logs/drm-probe.log,
 * which collect_dev_logs() copies to /metadata/gsi/dsu/logs/. */
static pid_t drm_probe_pid;
static int drm_probe_runs;
static long drm_probe_at, drm_probe_note_at;

static void drm_probe_tick(long now)
{
    if (drm_probe_pid > 0) {
        int st = 0;
        pid_t r = waitpid(drm_probe_pid, &st, WNOHANG);
        if (r == drm_probe_pid) {
            klog("drm: probe run=%d pid=%d done code=%d signal=%d", drm_probe_runs,
                 (int)drm_probe_pid, WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                 WIFSIGNALED(st) ? WTERMSIG(st) : 0);
            drm_probe_pid = 0;
            if (drm_probe_runs < 2)
                drm_probe_at = now + 60;
        } else if (r < 0 && errno != EINTR) {
            drm_probe_pid = 0;
        } else {
            return;
        }
    }
    if (drm_probe_runs >= 2)
        return;
    if (!drm_probe_at)
        drm_probe_at = now + 3;
    if (now < drm_probe_at)
        return;
    if (access("/system/bin/drm_probe", X_OK)) {
        if (now >= drm_probe_note_at) {
            drm_probe_note_at = now + 60;
            klog("drm: /system/bin/drm_probe missing; only lcd: sysfs lines are available");
        }
        drm_probe_at = now + 30;
        return;
    }
    if (access("/dev/dri/card0", F_OK)) {
        if (now >= drm_probe_note_at) {
            drm_probe_note_at = now + 60;
            klog("drm: waiting for /dev/dri/card0 before enumeration");
        }
        drm_probe_at = now + 2;
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int fd = open_log_file("drm-probe.log", 1);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        char *a[] = { "/system/bin/drm_probe", NULL };
        execv(a[0], a);
        _exit(127);
    }
    if (pid > 0) {
        drm_probe_runs++;
        drm_probe_pid = pid;
        klog("drm: probe run=%d started pid=%d", drm_probe_runs, (int)pid);
    } else {
        klog("drm: probe fork failed errno=%d", errno);
        drm_probe_at = now + 30;
    }
}

/* b355: one-shot ownership audit for the purple -> green -> black sequence.
 * The b354 logs showed two accidental KMS writers (logcatcher's green
 * drm_scanout self-test and splash's repeated gradient) and no evidence about
 * /dev/dri/card0 holders at all.  Run twice - early, and again at ~80 s when
 * the old logcatcher test used to paint - and record:
 *   - the DSI connector's sysfs state and whether fb0 exists,
 *   - every process holding a /dev/dri/* or /dev/fb* fd,
 *   - whether bootanimation / splash / render_service / composer_host /
 *     logcatcher / drm_* are alive,
 *   - the kernel DRM "clients" table when debugfs is (and names the master).
 * This probe is read-only; it never opens card0 or does a modeset. */
static int drm_owner_runs;
static long drm_owner_next;
static void drm_owner_tick(long now)
{
    if (drm_owner_runs >= 2)
        return;
    if (!drm_owner_next)
        drm_owner_next = now + 12;
    if (now < drm_owner_next)
        return;
    drm_owner_runs++;
    drm_owner_next = now + 65;

    char st[64] = "?", dpms[64] = "?", en[64] = "?";
    struct stat stb;
    (void)p_read_text("/sys/class/drm/card0-DSI-1/status", st, sizeof st);
    (void)p_read_text("/sys/class/drm/card0-DSI-1/dpms", dpms, sizeof dpms);
    (void)p_read_text("/sys/class/drm/card0-DSI-1/enabled", en, sizeof en);
    int fb0sys = !stat("/sys/class/graphics/fb0", &stb);
    int fb0dev = !stat("/dev/fb0", &stb);
    klog("drmown: run=%d t=%ld DSI-1 status=%s dpms=%s enabled=%s fb0sys=%d fb0dev=%d card0=%d",
         drm_owner_runs, now, st, dpms, en, fb0sys, fb0dev, !stat("/dev/dri/card0", &stb));

    {
        int fd = open("/sys/kernel/debug/dri/0/clients", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char db[4096];
            ssize_t n = read(fd, db, sizeof db - 1);
            close(fd);
            if (n > 0) {
                db[n] = 0;
                char *save = NULL;
                int lines = 0;
                for (char *ln = strtok_r(db, "\n", &save); ln && lines < 8;
                     ln = strtok_r(NULL, "\n", &save), lines++) {
                    if (*ln)
                        klog("drmown: clients: %s", ln);
                }
            } else {
                klog("drmown: debugfs clients read n=%d errno=%d", (int)n, errno);
            }
        } else {
            klog("drmown: debugfs clients open errno=%d", errno);
        }
    }

    int holders = 0, logged = 0;
    int seen_boot = 0, seen_splash = 0, seen_render = 0, seen_comp = 0;
    int seen_devhost = 0, seen_logcatcher = 0, seen_console = 0, seen_scanout = 0;
    DIR *pd = opendir("/proc");
    struct dirent *de;
    while (pd && (de = readdir(pd)) != NULL) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9')
            continue;
        char path[64], comm[32] = "?";
        snprintf(path, sizeof path, "/proc/%s/comm", de->d_name);
        (void)p_read_text(path, comm, sizeof comm);
        int dri = 0, fbn = 0;
        snprintf(path, sizeof path, "/proc/%s/fd", de->d_name);
        DIR *fd_dir = opendir(path);
        if (fd_dir) {
            struct dirent *fe;
            while ((fe = readdir(fd_dir)) != NULL) {
                if (fe->d_name[0] < '0' || fe->d_name[0] > '9')
                    continue;
                char lp[128], tg[256];
                snprintf(lp, sizeof lp, "/proc/%s/fd/%s", de->d_name, fe->d_name);
                ssize_t n = readlink(lp, tg, sizeof tg - 1);
                if (n <= 0)
                    continue;
                tg[n] = 0;
                if (!strncmp(tg, "/dev/dri/", 9))
                    dri++;
                else if (!strncmp(tg, "/dev/fb", 7))
                    fbn++;
            }
            closedir(fd_dir);
        }
        int watch = 0;
        if (!strcmp(comm, "bootanimation")) { seen_boot = 1; watch = 1; }
        if (!strcmp(comm, "splash")) { seen_splash = 1; watch = 1; }
        if (!strcmp(comm, "render_service")) { seen_render = 1; watch = 1; }
        if (!strcmp(comm, "composer_host")) { seen_comp = 1; watch = 1; }
        if (!strcmp(comm, "hdf_devhost")) { seen_devhost = 1; watch = 1; }
        if (!strcmp(comm, "logcatcher")) { seen_logcatcher = 1; watch = 1; }
        if (!strcmp(comm, "drm_console")) { seen_console = 1; watch = 1; }
        if (!strcmp(comm, "drm_scanout")) { seen_scanout = 1; watch = 1; }
        if (dri)
            holders++;
        if ((dri || fbn || watch) && logged < 16) {
            klog("drmown: pid=%s comm=%s dri=%d fb=%d%s", de->d_name, comm, dri, fbn,
                 watch ? " watched" : "");
            logged++;
        }
    }
    if (pd)
        closedir(pd);
    klog("drmown: run=%d holders=%d presence bootanimation=%d splash=%d render_service=%d "
         "composer_host=%d hdf_devhost=%d logcatcher=%d drm_console=%d drm_scanout=%d",
         drm_owner_runs, holders, seen_boot, seen_splash, seen_render, seen_comp,
         seen_devhost, seen_logcatcher, seen_console, seen_scanout);
}

int main(void)
{
    klog("build %s starting", KPAD_BUILD_ID);
    /* b377: take/confirm the no-suspend wake lock before anything else can
     * start (PID 1 already holds it; this also covers a boot where udev/init
     * cleared the name).  See wake_lock_tick(). */
    wake_lock_tick(mono_sec());
    /* b378: first heartbeat right at startup, then every 10 s in the main
     * loop.  It carries the current kernel tail so a reset leaves both the
     * userspace t and the last kernel line in one bounded file. */
    cause_tick(mono_sec(), 1);
    klog("hdfsup: armed for allocator_host(-i 9) and composer_host(-i 8)");
    klog("rendsup: armed; init's /system/etc/init/graphic.cfg has render_service "
         "start-mode=condition + disabled=1, so paramd owns the only renderer (direct "
         "render_service.real, outside init's sandbox); this init ignores disabled=1 on "
         "boot services (hiview and render_service both started), start-mode is what stops it; "
         "that definition's on-restart reset of foundation therefore never fires");
    klog("hilog: armed; probing /dev/unix/socket/hilog* (stat + /proc/net/unix + connect) "
         "every 10s; hdfprobe no longer launches a second hilogd");
    rendsup_boot_at = mono_sec();
    seed_token_node();
    apply_data_dirs();
    publish_token_configs();
    reset_hdi_log();
    variant_probe();
    dsu_logs_dir();
    dev_log_report();
    ensure_hilog_dirs();
    relax_selinux();
    ensure_input_compat_log();
    mali_node_tick();
    dev_input_tick();
    setup_display_heaps();
    schedule_desktop_install();
    join_init_ns();
    schedule_boot_logs();
    klog("bootlogs: kpad_boot_logs.sh launched (full hilog + SAMGR/SAFWK/KvStoreDataService tags + per-pid)");
    schedule_sa_keepalive();
    lcd_probe();

    int fds[MAX_FDS];
    const char *paths[MAX_FDS] = { PATH_MAIN, PATH_ALT, PATH_EVENT, PATH_EVENT_OLD };
    struct stat path_stat[MAX_FDS];   /* dev/ino of the socket file we made */
    int reclaims[MAX_FDS];
    memset(path_stat, 0, sizeof path_stat);
    memset(reclaims, 0, sizeof reclaims);
    int nfds = 0;
    for (int i = 0; i < MAX_FDS; i++) {
        int s = (paths[i] == PATH_EVENT) ? bind_path_dgram(paths[i]) : bind_path(paths[i]);
        if (s >= 0) {
            klog("serving %s", paths[i]);
            fds[nfds] = s;
            stat(paths[i], &path_stat[nfds]);
            nfds++;
        } else {
            klog("bind %s failed errno=%d", paths[i], errno);
        }
    }
    if (nfds == 0)
        return 1;

    /* userdata probe: a blank DSU userdata has no bundle database, which some
     * services treat as fatal. Record what is actually there. */
    {
        FILE *out = fopen("/dev/data_list.txt", "w");
        if (out) {
            static const char *dirs[] = { "/data", "/data/app", "/data/service",
                                          "/data/service/el1", "/data/service/el1/public",
                                          "/data/service/el1/public/bms", "/data/bundles",
                                          "/data/storage", "/data/local" };
            for (int i = 0; i < 9; i++) {
                DIR *d = opendir(dirs[i]);
                int n = 0;
                fprintf(out, "== %s ==\n", dirs[i]);
                if (d) {
                    struct dirent *e;
                    int shown = 0;
                    while ((e = readdir(d)) != NULL) {
                        n++;
                        if (shown < 12) {
                            fprintf(out, "  %s\n", e->d_name);
                            shown++;
                        }
                    }
                    closedir(d);
                }
                fprintf(out, "  (%d entries)\n", n);
            }
            fclose(out);
        }
    }
    /* vendor probe: the image carries /vendor content, but if init mounts an
     * empty filesystem over it every dependency lookup fails at runtime. */
    {
        struct stat st;
        if (stat("/vendor", &st) != 0)
            klog("vendor probe /vendor missing errno=%d", errno);
        else
            klog("vendor probe /vendor dev=%lu ino=%lu mode=%o",
                 (unsigned long)st.st_dev, (unsigned long)st.st_ino, st.st_mode);
        const char *probe = "/vendor/lib64/libchipset_vsync_stub_1.0.z.so";
        if (stat(probe, &st) == 0)
            klog("vendor probe %s present size=%ld", probe, (long)st.st_size);
        else
            klog("vendor probe %s missing errno=%d", probe, errno);
        {
            DIR *dl = opendir("/vendor/lib64");
            FILE *out = fopen("/dev/vendor_list.txt", "w");
            if (dl && out) {
                struct dirent *e2;
                int shown = 0;
                while ((e2 = readdir(dl)) != NULL && shown < 40) {
                    fprintf(out, "%s\n", e2->d_name);
                    shown++;
                }
                fclose(out);
            } else if (out) {
                fclose(out);
            }
            if (dl)
                closedir(dl);
        }
        DIR *d = opendir("/vendor/lib64");
        int n = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL)
                n++;
            closedir(d);
        }
        klog("vendor probe /vendor/lib64 entries=%d", n);
    }
    /* binder probe: sa_main cannot talk to the SA manager when the binder
     * device in init's /dev is missing or is not the real driver. */
    {
        const char *nodes[] = { "/dev/binder", "/dev/binderfs/binder", "/dev/hwbinder", "/dev/vndbinder" };
        for (int i = 0; i < 4; i++) {
            struct stat st;
            if (stat(nodes[i], &st) != 0) {
                klog("binder probe %s missing errno=%d", nodes[i], errno);
                continue;
            }
            int bfd = open(nodes[i], O_RDWR | O_CLOEXEC);
            int ver = -1;
            int rc = -1;
            if (bfd >= 0)
                rc = ioctl(bfd, 0xc0186201 /* BINDER_VERSION */, &ver);
            klog("binder probe %s mode=%o rdev=%lu open=%d ioctl=%d ver=%d errno=%d",
                 nodes[i], st.st_mode, (unsigned long)st.st_rdev, bfd,
                 rc, ver, errno);
            if (bfd >= 0)
                close(bfd);
        }
        /* Can this kernel create private binder devices?  The reference
         * private HDF stack needs BINDER_CTL_ADD on /dev/binderfs/<name>; a
         * missing control node means only "hosts under the system samgr" is
         * possible.  The bridge mounts binderfs, so record what we see. */
        int ctl = open("/dev/binderfs/binder-control", O_RDONLY | O_CLOEXEC);
        klog("hdfsup: binderfs control=%s errno=%d", ctl >= 0 ? "open" : "unavailable", errno);
        if (ctl >= 0)
            close(ctl);
    }

    /* Self test against our own main path, in a child so accept never blocks. */
    if (fork() == 0) {
        struct timespec d = { 0, 500 * 1000 * 1000 };
        nanosleep(&d, NULL);
        int t = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct timeval tv = { 2, 0 };
        setsockopt(t, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        struct sockaddr_un a;
        memset(&a, 0, sizeof a);
        a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof a.sun_path, "%s", PATH_MAIN);
        if (t >= 0 && connect(t, (struct sockaddr *)&a, sizeof a) == 0) {
            unsigned char msg[HDR_LEN];
            memset(msg, 0, sizeof msg);
            uint32_t type = MSG_SET_PARAM, size = RECV_MAX;
            memcpy(msg, &type, 4);
            memcpy(msg + 4, &size, 4);
            snprintf((char *)msg + 12, KEY_LEN, "selftest.kpad");
            if (send(t, msg, sizeof msg, 0) == (ssize_t)sizeof msg) {
                unsigned char rb[HDR_LEN + 4];
                ssize_t rn = recv(t, rb, sizeof rb, 0);
                uint32_t res = 0xdeadbeef;
                if (rn >= (ssize_t)(HDR_LEN + 4))
                    memcpy(&res, rb + HDR_LEN, 4);
                klog("selftest reply n=%d result=%u", (int)rn, res);
            } else {
                klog("selftest send failed errno=%d", errno);
            }
            close(t);
        } else {
            klog("selftest connect failed errno=%d", errno);
        }
        _exit(0);
    }

    int idle = 0;
    long next_compat_tick = 0;
    long next_collect = 0;
    long next_account_tick = 0;
    for (;;) {
        long now = mono_sec();
        if (now >= next_collect) {
            /* b349-logprobe: the /dev -> /metadata copy must not depend on an
             * idle poll timeout; this socket is busy almost continuously. */
            next_collect = now + 1;
            collect_dev_logs();
        }
        if (now >= next_compat_tick) {
            next_compat_tick = now + 60;
            op13compat_tick();
        }
        ensure_nativetoken_owner();
        dev_perms_tick();
        dev_input_tick();
        periph_nodes_tick();
        mali_node_tick();
        input_caps_tick();
        bootevent_tick();
        modules_tick();
        gpu_probe_tick(now);
        gpu_egl_probe_tick(now);
        battery_tick();
        audio_tick();
        rotation_params_tick();
        brightness_tick(now);
        touch_raw_tick(now);
        net_tick(now);
        key_tick(now);
        key_sub_tick(now);
        bootanim_tick(now);
        guide_tick();
        oobe_probe_tick(now);
        mmi_tick();
        datashare_tick();
        oobe_tick(now);
        wake_lock_tick(now);
        cause_tick(now, 0);
        if (now >= next_account_tick) {
            next_account_tick = now + 60;
            account_tick();
        }
        hdfsup_tick();
        rendsup_tick();
        hilog_tick();
        drm_probe_tick(now);
        drm_owner_tick(now);
        cpu_perf_tick(now);
        comp_hilog_tick(now);
        struct pollfd pf[MAX_FDS];
        for (int i = 0; i < nfds; i++) {
            pf[i].fd = fds[i];
            pf[i].events = POLLIN;
            pf[i].revents = 0;
        }
        int pr = poll(pf, (nfds_t)nfds, 1000);
        if (pr <= 0) {
            /* init may rebuild /dev/unix/socket, which silently deletes our
             * socket files; clients then get ECONNREFUSED. Re-bind them. */
            for (int i = 0; i < nfds; i++) {
                struct stat cur;
                if (stat(paths[i], &cur) == 0 &&
                    cur.st_dev == path_stat[i].st_dev && cur.st_ino == path_stat[i].st_ino)
                    continue;
                klog("reclaim %s (#%d)", paths[i], ++reclaims[i]);
                close(fds[i]);
                int s2 = (paths[i] == PATH_EVENT) ? bind_path_dgram(paths[i]) : bind_path(paths[i]);
                if (s2 >= 0) {
                    fds[i] = s2;
                    stat(paths[i], &path_stat[i]);
                } else {
                    klog("reclaim %s failed errno=%d", paths[i], errno);
                    fds[i] = -1;
                }
            }
            hang_watchdog_off();
            if (++idle % 10 == 0) {
                struct stat dv, dir;
                {
                    struct stat vs;
                    int entries = 0;
                    DIR *vd = opendir("/vendor/lib64");
                    if (vd) {
                        struct dirent *e;
                        while ((e = readdir(vd)) != NULL)
                            entries++;
                        closedir(vd);
                    }
                    int stub = stat("/vendor/lib64/libchipset_vsync_stub_1.0.z.so", &vs) == 0;
                    klog("vendor_entries=%d stub_present=%d", entries, stub);
                }
                if (stat("/dev", &dv) == 0 && stat("/dev/unix/socket", &dir) == 0)
                    klog("alive devfs dev=%lu ino=%lu socketdir dev=%lu ino=%lu",
                         (unsigned long)dv.st_dev, (unsigned long)dv.st_ino,
                         (unsigned long)dir.st_dev, (unsigned long)dir.st_ino);
                join_init_ns();
            }
            continue;
        }
        for (int i = 0; i < nfds; i++) {
            if (!(pf[i].revents & POLLIN))
                continue;
            if (paths[i] == PATH_EVENT || paths[i] == PATH_EVENT_OLD) {
                char junk[512];
                while (recv(fds[i], junk, sizeof junk, 0) > 0) { }
                continue;
            }
            int c = accept(fds[i], NULL, NULL);
            if (c < 0) {
                klog("accept failed errno=%d", errno);
                continue;
            }
            fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) & ~O_NONBLOCK);
            struct ucred cr;
            socklen_t cl = sizeof cr;
            int peer = -1;
            if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl) == 0)
                peer = cr.pid;
            klog("accept path=%s fd=%d pid=%d", paths[i], c, peer);
            pid_t pid = fork();
            if (pid < 0) {
                klog("fork failed errno=%d", errno);
                close(c);
                continue;
            }
            if (pid == 0) {
                for (int k = 0; k < nfds; k++)
                    close(fds[k]);
                handle(c, peer);
                close(c);
                _exit(0);
            }
            close(c);
        }
    }
}
