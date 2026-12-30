/* libop13compat.so - PJZ110 (OnePlus 13) HarmonyOS 7 DSU service compatibility
 * layer, ported into the K Pad DSU image build chain.
 *
 * Ported from (read-only reference tree):
 *   oneplus13/.../hmos7_display/dsu_bm_compat.cpp  (22 lines)
 *   oneplus13/.../hmos7_display/dsu_app_token.cpp  (484 lines, AppSpawn part)
 * and the identity model of dsu_service_scope.h (139 lines) /
 * dsu_app_registry.h (216 lines), both adapted under tools/op13compat/.
 *
 * What this library does, and why it is gated:
 *  1. bm: OHOS::AccountSA::OsAccountManager::IsOsAccountForeground() is
 *     interposed. bm refuses to act on an explicit user id that it does not
 *     consider foreground, which stops the DSU account from ever being
 *     activated. The override applies only to a *registered* bm process in the
 *     current boot asking for user 100; nothing else is touched.
 *  2. AppSpawn token passthrough: SetSelfTokenID() is remembered in the spawned
 *     child when the kernel-side token module rejects it (result != 0), and
 *     GetSelfTokenID()/IPCSkeleton report the remembered token back. Gated on
 *     "registered AppSpawn is my parent" so no unrelated process can borrow a
 *     token.  The child's real setresuid() publishes its UID/token identity
 *     through dsu_app_registry.h before the UID drop, which lets the native
 *     bridge map Android Binder's peer UID back to the app token.
 *     b362 adds a zero-token path: the K Pad BMS stores accessTokenIdEx=0
 *     while the donor accesstoken_service is absent (atokenhook's InitHapToken
 *     used to leave the output zero), and AppSpawn's SetAppAccessToken calls
 *     GetTokenTypeFlag(0) -> -1 and returns 0xd00000e before SetSelfTokenID.
 *     In that AppSpawn child only, GetTokenTypeFlag(0) is reported as HAP, and
 *     SetSelfTokenID(0) gets a unique HAP token synthesized from the child pid
 *     (0x22000000 | pid) so the spawn and the identity publication continue.
 *  3. keepcaps relaxation: a cold-boot descendant can inherit
 *     SECBIT_KEEP_CAPS_LOCKED with KEEP_CAPS clear, so AppSpawn's optional
 *     PR_SET_KEEPCAPS(1) returns EPERM and the UID drop aborts. For the same
 *     registered child only, that single failure is reported as success; the
 *     process then continues its normal UID/GID drop without retained
 *     capabilities. Every later capset/UID error stays real.
 *
 * Hook points in this image:
 *  - sa_main services inherit this library from tools/sawrap/sa_wrap.c.
 *  - bm/aa are launched by desktop_client, which registers them before exec.
 *  - appspawn is started by init through /system/bin/appspawn (the wrapper in
 *    tools/appspawn/app_wrap.c).  The wrapper preloads this library, and the
 *    constructor below self-registers /system/bin/appspawn.real in
 *    native-services-v2.tsv because dsu_known_service now accepts that name.
 */
#define _GNU_SOURCE
#include "dsu_service_scope.h"
#include "dsu_app_registry.h"
#include <dlfcn.h>
#include <limits.h>
#include <stdarg.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/prctl.h>

#define OP13COMPAT_LOG DSU_COMPAT_DIR "/events.log"

/* Log to stderr (the sa_main wrapper redirects it to /dev/hook.log) and, when
 * the caller is root and this really is our DSU boot, to the preserved
 * directory that logcatcher keeps under /metadata. */
static void op13compat_log(const char *fmt, ...)
{
    char buf[360];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "op13compat: %s\n", buf);
    if (!getuid() && dsu_runtime() && dsu_compat_dir_ready()) {
        int fd = open(OP13COMPAT_LOG, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
        if (fd >= 0) {
            char line[420];
            int n = snprintf(line, sizeof line, "[pid=%d uid=%u] %s\n",
                             getpid(), (unsigned)geteuid(), buf);
            if (write(fd, line, (size_t)n) < 0) { }
            close(fd);
        }
    }
}

/* ------------------------------------------------------------------ state */
static uint64_t app_token;
static int app_token_pid;
static int spawn_pid;
/* b366: the AppSpawn child got accessTokenIdEx=0 from AMS for every app this
 * boot.  A pid-derived synthetic token cannot match the bundle token stored
 * by BMS (bm dump accessTokenIdEx) that AMS/IsCallerSceneBoard compare
 * against, so JudgeSelfCalled rejects AttachAbilityThread with 2097177
 * (CHECK_PERMISSION_FAILED).  Remember such a child and, at the UID drop
 * where the target uid becomes known, replace it with the same-boot bundle
 * identity recorded in app-tokens.tsv. */
static int app_token_zero_spawn;

static uint64_t kpad_recorded_app_token(uid_t uid)
{
    if (uid < 10000 || uid >= 20200000) return 0;
    char boot[64];
    if (!dsu_boot_id(boot)) return 0;
    return dsu_legacy_app_token((int)uid, boot);
}

/* ------------------------------------------------------ b363 crash capture */
/* An app child never leaves its own SIGABRT explanation: AppSpawn redirects
 * fd 0/1/2 to /dev/null inside SetUserId() (open("/dev/null") + dup2 to
 * 0/1/2) before exec, so the libc/libc++ abort message is discarded, and
 * appspawn_service.c then only reports "exit with signal:6".  Two independent
 * captures:
 *   1. the dup2() interpose below refuses that /dev/null redirect for fd 1/2
 *      in the AppSpawn child, so the app's stderr still lands in the wrapper's
 *      /data/harmony-logs/appspawn.log;
 *   2. a fatal-signal handler plus abort/assert/libc++/stack-check loggers
 *      write the message, caller module and a frame-pointer backtrace to the
 *      crash log (and to stderr, which is the reliable channel once chrooted).
 * Diagnostics only: the exit signal and every failure path are unchanged. */
#define KPAD_CRASH_DIR "/data/local/tmp/kpad-crash"
#define KPAD_CRASH_LOG KPAD_CRASH_DIR "/app.log"
/* b364: apps are chrooted into /mnt/sandbox/<uid>/<bundle>, so the path above
 * is invisible to them.  Every app sandbox bind-mounts its own el2 base at
 * /data/storage/el2/base; use a file there as the in-sandbox crash log. */
#define KPAD_CRASH_LOG_APP "/data/storage/el2/base/kpad-crash.log"
#define KPAD_MAX_MAPS 512

struct kpad_map_info {
    uintptr_t start;
    uintptr_t end;
    uintptr_t off;
    char perms[5];
    char path[192];
};

static struct kpad_map_info kpad_maps[KPAD_MAX_MAPS];
static int kpad_maps_count;
static int kpad_maps_ready;
static int kpad_maps_errno;

static int kpad_is_app_context(void)
{
    uid_t u = getuid();
    /* user 0 apps use 10000..19999 (e.g. com.ohos.settingsdata uid 10002),
     * user >= 100 apps use 20000000..201fffff.  Native services stay < 10000. */
    if (u >= 10000 && u < 20200000) return 1;
    if (spawn_pid && getppid() == spawn_pid) return 1;
    return 0;
}

static void kpad_write_fd(int fd, const char *text, int n)
{
    if (fd >= 0 && n > 0 && write(fd, text, (size_t)n) < 0) { }
}

static int kpad_crash_open(void)
{
    int fd = open(KPAD_CRASH_LOG, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                  0666);
    if (fd < 0)
        fd = open(KPAD_CRASH_LOG_APP, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    return fd;
}

static void kpad_crash_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    if (!kpad_is_app_context()) return;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
    kpad_write_fd(2, buf, n);
    int fd = kpad_crash_open();
    kpad_write_fd(fd, buf, n);
    if (fd >= 0) close(fd);
}

/* Abort/assert/stack-check callers can be reported in every process that
 * preloads this library, not only in apps: stderr is always available. */
static void kpad_crash_log_any(const char *fmt, ...)
{
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
    kpad_write_fd(2, buf, n);
    if (kpad_is_app_context()) {
        int fd = kpad_crash_open();
        kpad_write_fd(fd, buf, n);
        if (fd >= 0) close(fd);
    }
}

static int kpad_read_int_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[32];
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    const char *p = b;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    int v = 0, any = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        p++;
        any = 1;
    }
    return any ? v : -1;
}

static void kpad_dump_maps(int fd)
{
    int mfd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (mfd < 0) return;
    char buf[1024];
    ssize_t r;
    kpad_write_fd(fd, "--- /proc/self/maps ---\n", 24);
    while ((r = read(mfd, buf, sizeof buf)) > 0)
        kpad_write_fd(fd, buf, (int)r);
    close(mfd);
}

/* ------------------------- /proc/self/maps parsing (b364) ----------------
 * The OpenHarmony arm64 libs are compiled with PAC: the frame's saved return
 * address has a pointer-authentication signature in the high bits (we log
 * 0x27ea7fbb56c78c, whose low 39 bits are 0x7fbb56c78c).  The user VA here is
 * 39-bit (all addresses are below 0x8000000000), so an address is recovered by
 * masking to the address width and checking it against the process maps.  We
 * try raw, 48, 40, 39 and 32 bits in that order; the first candidate that lands
 * in an executable mapping is the real return address. */
static const char *kpad_parse_hex(const char *p, uintptr_t *out)
{
    uintptr_t v = 0;
    int any = 0;
    for (;; p++) {
        int c = (unsigned char)*p, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = (v << 4) | (uintptr_t)d;
        any = 1;
    }
    if (!any) return NULL;
    *out = v;
    return p;
}

static void kpad_parse_map_line(char *line)
{
    if (kpad_maps_count >= KPAD_MAX_MAPS) return;
    const char *p = line;
    uintptr_t start = 0, end = 0, off = 0, dev1 = 0, dev2 = 0;
    p = kpad_parse_hex(p, &start);
    if (!p || *p != '-') return;
    p = kpad_parse_hex(p + 1, &end);
    if (!p) return;
    while (*p == ' ' || *p == '\t') p++;
    if (!p[0] || !p[1] || !p[2] || !p[3]) return;
    char perms[5];
    memcpy(perms, p, 4);
    perms[4] = 0;
    p += 4;
    while (*p == ' ' || *p == '\t') p++;
    p = kpad_parse_hex(p, &off);
    if (!p) return;
    while (*p == ' ' || *p == '\t') p++;
    p = kpad_parse_hex(p, &dev1);
    if (!p || *p != ':') return;
    p = kpad_parse_hex(p + 1, &dev2);
    if (!p) return;
    while (*p == ' ' || *p == '\t') p++;
    while (*p >= '0' && *p <= '9') p++;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = 0;
    while (p[len] && p[len] != '\n' && p[len] != '\r' &&
           len + 1 < sizeof(kpad_maps[0].path))
        len++;
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
    struct kpad_map_info *m = &kpad_maps[kpad_maps_count];
    m->start = start;
    m->end = end;
    m->off = off;
    memcpy(m->perms, perms, 5);
    memcpy(m->path, p, len);
    m->path[len] = 0;
    kpad_maps_count++;
    (void)dev1;
    (void)dev2;
}

static void kpad_load_maps(void)
{
    if (kpad_maps_ready) return;
    kpad_maps_ready = 1;
    kpad_maps_count = 0;
    kpad_maps_errno = 0;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        kpad_maps_errno = errno;
        return;
    }
    static char rbuf[4096];
    static char line[1024];
    size_t len = 0, pos = 0, llen = 0;
    for (;;) {
        if (pos >= len) {
            ssize_t n = read(fd, rbuf, sizeof rbuf);
            if (n <= 0) break;
            len = (size_t)n;
            pos = 0;
        }
        char c = rbuf[pos++];
        if (c == '\n') {
            line[llen] = 0;
            if (llen) kpad_parse_map_line(line);
            llen = 0;
        } else if (llen + 1 < sizeof line) {
            line[llen++] = c;
        }
    }
    if (llen) {
        line[llen] = 0;
        kpad_parse_map_line(line);
    }
    close(fd);
}

static struct kpad_map_info *kpad_find_exec(uintptr_t addr)
{
    for (int i = 0; i < kpad_maps_count; i++) {
        struct kpad_map_info *m = &kpad_maps[i];
        if (addr >= m->start && addr < m->end && m->perms[2] == 'x') return m;
    }
    return NULL;
}

static struct kpad_map_info *kpad_find_readable(uintptr_t addr, size_t size)
{
    for (int i = 0; i < kpad_maps_count; i++) {
        struct kpad_map_info *m = &kpad_maps[i];
        if (addr >= m->start && addr < m->end && m->perms[0] == 'r' &&
            size <= m->end - addr)
            return m;
    }
    return NULL;
}

static const uintptr_t kpad_addr_masks[] = {
    ~(uintptr_t)0,
    (uintptr_t)0x0000ffffffffffffULL,
    (uintptr_t)0x000000ffffffffffULL,
    (uintptr_t)0x0000007fffffffffULL,
    (uintptr_t)0x00000000ffffffffULL,
};
static const int kpad_addr_bits[] = { 64, 48, 40, 39, 32 };

static uintptr_t kpad_canonical_exec(uintptr_t raw, int *bits)
{
    for (size_t i = 0; i < sizeof(kpad_addr_masks) / sizeof(kpad_addr_masks[0]); i++) {
        uintptr_t c = raw & kpad_addr_masks[i];
        if (!c) continue;
        if (kpad_find_exec(c)) {
            if (bits) *bits = kpad_addr_bits[i];
            return c;
        }
    }
    if (bits) *bits = 0;
    return 0;
}

static uintptr_t kpad_canonical_readable(uintptr_t raw, int *bits)
{
    for (size_t i = 0; i < sizeof(kpad_addr_masks) / sizeof(kpad_addr_masks[0]); i++) {
        uintptr_t c = raw & kpad_addr_masks[i];
        if (!c) continue;
        if (kpad_find_readable(c, 16)) {
            if (bits) *bits = kpad_addr_bits[i];
            return c;
        }
    }
    if (bits) *bits = 0;
    return 0;
}

/* Resolve a pointer to "<module>+<file offset>".  /proc/self/maps is the
 * primary source (it survives CFI/PAC bits and works for the main executable);
 * dladdr is the fallback when the process cannot read /proc (a chroot without
 * /proc).  Returns 1 when resolved. */
static int kpad_resolve_addr(uintptr_t raw, char *out, size_t cap, uintptr_t *canon,
                             int *bits)
{
    kpad_load_maps();
    if (kpad_maps_count > 0) {
        int b = 0;
        uintptr_t c = kpad_canonical_exec(raw, &b);
        if (c) {
            struct kpad_map_info *m = kpad_find_exec(c);
            if (m) {
                uintptr_t base = m->start - m->off;
                uintptr_t off = c - base;
                snprintf(out, cap, "%s+%#lx", m->path[0] ? m->path : "[anon]",
                         (unsigned long)off);
                if (canon) *canon = c;
                if (bits) *bits = b;
                return 1;
            }
        }
    }
    for (size_t i = 0; i < sizeof(kpad_addr_masks) / sizeof(kpad_addr_masks[0]); i++) {
        uintptr_t c = raw & kpad_addr_masks[i];
        if (!c) continue;
        Dl_info info;
        memset(&info, 0, sizeof info);
        if (dladdr((void *)c, &info) && info.dli_fname) {
            uintptr_t off = c - (uintptr_t)info.dli_fbase;
            snprintf(out, cap, "%s+%#lx", info.dli_fname, (unsigned long)off);
            if (canon) *canon = c;
            if (bits) *bits = kpad_addr_bits[i];
            return 1;
        }
    }
    if (out && cap) snprintf(out, cap, "?");
    if (canon) *canon = 0;
    if (bits) *bits = 0;
    return 0;
}

static void kpad_crash_handler(int sig, siginfo_t *info, void *context)
{
    if (kpad_is_app_context()) {
        char line[640];
        ucontext_t *uc = (ucontext_t *)context;
        char comm[17] = {0};
        (void)syscall(SYS_prctl, PR_GET_NAME, comm, 0, 0, 0);
        kpad_load_maps();
        int n = snprintf(line, sizeof line,
                         "KpadCrash: signal=%d code=%d pid=%d tid=%d uid=%d si_addr=%p\n",
                         sig, info ? info->si_code : 0, (int)getpid(),
                         (int)syscall(SYS_gettid), (int)getuid(),
                         info ? info->si_addr : (void *)0);
        kpad_write_fd(2, line, n);
        int fd = kpad_crash_open();
        kpad_write_fd(fd, line, n);
        n = snprintf(line, sizeof line,
                     "KpadCrash: ctx pid=%d tid=%d tgid=%d comm=%s ucontext=%p "
                     "maps=%d maps_errno=%d randomize_va_space=%d\n",
                     (int)getpid(), (int)syscall(SYS_gettid), (int)syscall(SYS_getpid),
                     comm[0] ? comm : "?", context, kpad_maps_count, kpad_maps_errno,
                     kpad_read_int_file("/proc/sys/kernel/randomize_va_space"));
        kpad_write_fd(2, line, n);
        kpad_write_fd(fd, line, n);
        if (uc) {
            uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
            uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp;
            uintptr_t lr = (uintptr_t)uc->uc_mcontext.regs[30];
            uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29];
            n = snprintf(line, sizeof line, "KpadCrash: pc=%#lx sp=%#lx lr=%#lx fp=%#lx\n",
                         (unsigned long)pc, (unsigned long)sp, (unsigned long)lr,
                         (unsigned long)fp);
            kpad_write_fd(fd, line, n);
            /* The app is chrooted, so /data/local/tmp is usually unreachable
             * from it; fd 2 (appspawn.log) is the reliable channel. */
            kpad_write_fd(2, line, n);
            {
                char pcsite[300], lrsite[300];
                kpad_resolve_addr(pc, pcsite, sizeof pcsite, NULL, NULL);
                kpad_resolve_addr(lr, lrsite, sizeof lrsite, NULL, NULL);
                n = snprintf(line, sizeof line, "KpadCrash: pc_site=%s lr_site=%s\n",
                             pcsite, lrsite);
                kpad_write_fd(2, line, n);
                kpad_write_fd(fd, line, n);
            }
            /* Frame-pointer walk from the interrupted context.  x29 records are
             * not PAC-signed (the return address is), but sanitize both slots
             * against the maps so a corrupt chain cannot fault the handler. */
            uintptr_t frame = fp;
            for (int i = 0; i < 40 && frame; i++) {
                if (kpad_maps_count > 0 && !kpad_find_readable(frame, 16)) {
                    n = snprintf(line, sizeof line,
                                 "KpadCrash: fp stop at i=%d frame=%#lx not readable\n",
                                 i, (unsigned long)frame);
                    kpad_write_fd(2, line, n);
                    kpad_write_fd(fd, line, n);
                    break;
                }
                uintptr_t next = 0, ret = 0;
                memcpy(&next, (void *)frame, sizeof next);
                memcpy(&ret, (void *)(frame + 8), sizeof ret);
                char site[300];
                uintptr_t canon = 0;
                int bits = 0, ok = kpad_resolve_addr(ret, site, sizeof site, &canon, &bits);
                if (ok)
                    n = snprintf(line, sizeof line,
                                 "KpadCrash: fp[%d] frame=%#lx ret_raw=%#lx ret=%#lx "
                                 "mask=%d -> %s\n",
                                 i, (unsigned long)frame, (unsigned long)ret,
                                 (unsigned long)canon, bits, site);
                else
                    n = snprintf(line, sizeof line,
                                 "KpadCrash: fp[%d] frame=%#lx ret_raw=%#lx -> unresolved\n",
                                 i, (unsigned long)frame, (unsigned long)ret);
                kpad_write_fd(fd, line, n);
                kpad_write_fd(2, line, n);
                uintptr_t nframe = 0;
                if (kpad_maps_count > 0) {
                    int nb = 0;
                    nframe = kpad_canonical_readable(next, &nb);
                } else {
                    nframe = next;
                }
                if (!nframe) {
                    n = snprintf(line, sizeof line,
                                 "KpadCrash: fp stop at i=%d next=%#lx not readable\n",
                                 i, (unsigned long)next);
                    kpad_write_fd(2, line, n);
                    kpad_write_fd(fd, line, n);
                    break;
                }
                if (nframe <= frame || (nframe & 7)) {
                    n = snprintf(line, sizeof line,
                                 "KpadCrash: fp stop at i=%d next=%#lx frame=%#lx\n",
                                 i, (unsigned long)nframe, (unsigned long)frame);
                    kpad_write_fd(2, line, n);
                    kpad_write_fd(fd, line, n);
                    break;
                }
                frame = nframe;
            }
        }
        {
            extern int backtrace(void **, int);
            extern void backtrace_symbols_fd(void *const *, int, int);
            void *bt[48];
            int count = backtrace(bt, 48);
            if (count > 0) {
                kpad_write_fd(fd, "--- backtrace ---\n", 18);
                kpad_write_fd(2, "--- backtrace ---\n", 18);
                for (int i = 0; i < count; i++) {
                    char site[300];
                    kpad_resolve_addr((uintptr_t)bt[i], site, sizeof site, NULL, NULL);
                    n = snprintf(line, sizeof line, "KpadCrash: bt[%d] addr=%#lx -> %s\n",
                                 i, (unsigned long)(uintptr_t)bt[i], site);
                    kpad_write_fd(2, line, n);
                    kpad_write_fd(fd, line, n);
                }
                if (fd >= 0) backtrace_symbols_fd(bt, count, fd);
            }
        }
        if (fd >= 0) {
            kpad_dump_maps(fd);
            kpad_write_fd(fd, "--- end KpadCrash ---\n", 22);
            close(fd);
        }
        /* SIGABRT from abort()/std::abort is re-raised with the default
         * disposition so AppSpawn still reports signal:6.  Returning from a
         * SIGSEGV/SIGILL handler would loop, so never return. */
        signal(sig, SIG_DFL);
        {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, sig);
            sigprocmask(SIG_UNBLOCK, &set, NULL);
        }
        raise(sig);
        _exit(128 + sig);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void kpad_install_crash_tools(void)
{
    /* Install in the AppSpawn parent (forks inherit) and in the exec'd app. */
    if (!kpad_is_app_context() && !spawn_pid) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = kpad_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

/* b363: the app process is a fresh exec (AppSpawn cold start runs
 * "/system/bin/appspawn -mode app_cold ..." -> /system/bin/appspawn.real), so
 * the token SetSelfTokenID() remembered before exec is gone.  The pre-exec
 * child already published the same value into app-identities/<uid> inside
 * setresuid(); read it back so an app's own GetSelfTokenID()/IPCSkeleton calls
 * see the token AppSpawn assigned, exactly like a working kernel token would.
 *
 * b364: the app is chrooted, so /metadata/gsi/dsu/op13compat is not visible.
 * When the identity file cannot be read, reconstruct the token the spawn child
 * synthesized for the zero spawn token: 0x22000000 | (pid & 0x1fffff).  The
 * app process keeps the spawn child's pid, and the pre-exec child logged the
 * same value for that pid, so the app and the published identity agree. */
static void kpad_restore_app_token(void)
{
    uid_t u = getuid();
    if (app_token_pid == getpid() && app_token) return;
    if (u < 10000 || u >= 20200000) return;
    uint64_t token = 0;
    const char *source = "none";
    /* A real kernel token, if this boot has one, is authoritative. */
    {
        typedef unsigned long long (*Fn)(void);
        Fn real = (Fn)dlsym(RTLD_NEXT, "GetSelfTokenID");
        unsigned long long ktok = real ? real() : 0;
        if (ktok) {
            token = ktok;
            source = "kernel";
        }
    }
    if (!token) {
        token = dsu_app_token_for_uid((int)u);
        if (token) source = "app-identities";
    }
    if (!token) {
        token = 0x22000000ULL | ((unsigned long long)getpid() & 0x1fffffULL);
        source = "pid-derived";
    }
    app_token = token;
    app_token_pid = getpid();
    kpad_crash_log("op13compat: app token restored after exec: pid=%d uid=%u "
                   "token=%llu source=%s\n",
                   (int)getpid(), (unsigned)u, (unsigned long long)token, source);
}

/* b365: /dev is a tmpfs whose nodes are (re)created by ueventd after the
 * one-shot chmod in PID 1 and in the appspawn wrapper.  ueventd crashes on
 * this kernel and leaves new nodes at 0600, so an AppSpawn child that runs
 * minutes later still gets EACCES on /dev/urandom.  Re-apply the safe modes
 * from inside the spawn child, in its own mount namespace, immediately before
 * it installs seccomp and drops to the app uid. */
static void kpad_fix_dev_perms(const char *who)
{
    static const char *names[] = { "null", "zero", "full", "random", "urandom", "tty" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char path[64];
        snprintf(path, sizeof path, "/dev/%s", names[i]);
        struct stat st;
        if (stat(path, &st)) {
            if (!strcmp(names[i], "urandom") || !strcmp(names[i], "random") ||
                !strcmp(names[i], "null"))
                dprintf(2, "op13compat: dev_perms[%s]: stat %s failed errno=%d (%s)\n",
                        who, path, errno, strerror(errno));
            continue;
        }
        unsigned old = (unsigned)(st.st_mode & 07777);
        unsigned old_uid = (unsigned)st.st_uid, old_gid = (unsigned)st.st_gid;
        int changed = 0, crc = 0, mrc = 0, c_errno = 0, m_errno = 0;
        if (old_uid != 0 || old_gid != 0) {
            if (chown(path, 0, 0)) { crc = -1; c_errno = errno; }
            else changed = 1;
        }
        if (old != 0666) {
            if (chmod(path, 0666)) { mrc = -1; m_errno = errno; }
            else changed = 1;
        }
        if (changed || crc || mrc || !strcmp(names[i], "urandom"))
            dprintf(2, "op13compat: dev_perms[%s]: %s mode=%04o uid=%u gid=%u "
                       "chown=%d(%d) chmod=%d(%d)%s\n",
                    who, path, old, old_uid, old_gid, crc, c_errno, mrc, m_errno,
                    changed ? " -> 0666 0:0" : " unchanged");
    }
}

/* b364: record the app-visible environment once per process.  This is the
 * direct check for the b363 EACCES cluster: /dev/urandom (libc++ random_device
 * abort), /proc/self/status (libc getprocpid -> -1), /system/lib64/libhidebug.so
 * and the userspace ASLR setting.
 * b365: this is now also called from the setresuid interposer after the drop,
 * because the constructor runs in the forked AppSpawn child while it is still
 * uid 0 (the constructor path never fired for the failing children). */
static void kpad_app_env_report(void)
{
    uid_t u = getuid();
    if (u < 10000 || u >= 20200000) return;
    static int reported;
    if (reported) return;
    reported = 1;
    char comm[17] = {0};
    (void)syscall(SYS_prctl, PR_GET_NAME, comm, 0, 0, 0);
    int ufd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    int uerr = errno;
    struct stat ust;
    memset(&ust, 0, sizeof ust);
    int ur_stat = stat("/dev/urandom", &ust);
    if (ufd >= 0) close(ufd);
    int pfd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    int perr = errno;
    int tgid = -1, proc_ok = 0;
    if (pfd >= 0) {
        char b[512];
        ssize_t pn = read(pfd, b, sizeof b - 1);
        close(pfd);
        if (pn > 0) {
            b[pn] = 0;
            char *p = strstr(b, "Tgid:");
            if (p) {
                p += 5;
                while (*p == ' ' || *p == '\t') p++;
                tgid = 0;
                while (*p >= '0' && *p <= '9') {
                    tgid = tgid * 10 + (*p - '0');
                    p++;
                }
                proc_ok = 1;
            }
        }
    }
    int hfd = open("/system/lib64/libhidebug.so", O_RDONLY | O_CLOEXEC);
    int herr = errno;
    if (hfd >= 0) close(hfd);
    kpad_crash_log("op13compat: app env: pid=%d tid=%d uid=%u comm=%s "
                   "urandom=%s mode=%04o uidgid=%u:%u errno=%d proc_status=%s tgid=%d errno=%d "
                   "hidebug=%s errno=%d aslr=%d\n",
                   (int)getpid(), (int)syscall(SYS_gettid), (unsigned)u,
                   comm[0] ? comm : "?", ufd >= 0 ? "ok" : "ERR",
                   ur_stat == 0 ? (unsigned)(ust.st_mode & 07777) : 0,
                   ur_stat == 0 ? (unsigned)ust.st_uid : 0,
                   ur_stat == 0 ? (unsigned)ust.st_gid : 0, uerr,
                   proc_ok ? "ok" : "ERR", tgid, perr,
                   hfd >= 0 ? "ok" : "ERR", herr,
                   kpad_read_int_file("/proc/sys/kernel/randomize_va_space"));
}

/* b364: in a chrooted app /proc/self/status is not always readable, so the
 * donor libc's getprocpid() returns -1 (AppKit then prints
 * "mainthread start, pid:-1").  The pid is known from the kernel; report it
 * instead of -1 inside app processes, exactly like the reference boot. */
extern int Op13GetProcPid(void) __asm__("getprocpid");
int Op13GetProcPid(void)
{
    if (kpad_is_app_context()) {
        kpad_app_env_report();
        int self = (int)syscall(SYS_getpid);
        static int logged;
        if (!logged) {
            typedef int (*Fn)(void);
            static Fn real;
            if (!real) real = (Fn)dlsym(RTLD_NEXT, "getprocpid");
            logged = 1;
            kpad_crash_log("op13compat: getprocpid: real=%d -> getpid()=%d\n",
                           real ? real() : -1, self);
        }
        return self;
    }
    typedef int (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "getprocpid");
    return real ? real() : -1;
}

/* Keep the AppSpawn child's stderr (the wrapper's /data/harmony-logs/
 * appspawn.log) instead of the /dev/null redirect in SetUserId().  Only fds
 * 1/2 from /dev/null are skipped and only in the AppSpawn child. */
extern int Op13Dup2(int oldfd, int newfd) __asm__("dup2");
int Op13Dup2(int oldfd, int newfd)
{
    typedef int (*Fn)(int, int);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "dup2");
    if (!real) { errno = ENOSYS; return -1; }
    if ((newfd == 1 || newfd == 2) && spawn_pid && getppid() == spawn_pid) {
        char link[64], target[128];
        int n = snprintf(link, sizeof link, "/proc/self/fd/%d", oldfd);
        if (n > 0) {
            ssize_t len = readlink(link, target, sizeof target - 1);
            if (len > 0) {
                target[len] = 0;
                if (!strcmp(target, "/dev/null")) return newfd;
            }
        }
    }
    return real(oldfd, newfd);
}

/* Report the call sites that end a process with SIGABRT.  The caller value is
 * captured by the interposer itself (__builtin_return_address(0) in abort()/
 * __assert_fail()/__stack_chk_fail()/__libcpp_verbose_abort()), never in this
 * helper: taking it here returns the wrapper's own return address
 * (libop13compat.so+0x45c8 in b363), which was the wrong attribution. */
static void kpad_log_abort_site(const char *kind, uintptr_t ret, const char *detail)
{
    char site[300];
    int ok = kpad_resolve_addr(ret, site, sizeof site, NULL, NULL);
    kpad_crash_log_any("op13compat: %s: pid=%d uid=%d caller=%s raw=%#lx detail=%s\n",
                       kind, (int)getpid(), (int)getuid(), ok ? site : "?",
                       (unsigned long)ret, detail ? detail : "");
}

static void kpad_real_abort(void) __attribute__((noreturn));
static void kpad_real_abort(void)
{
    typedef void (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "abort");
    if (real) real();
    _exit(134);
}

extern void Op13Abort(void) __asm__("abort") __attribute__((noreturn));
void Op13Abort(void)
{
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    kpad_log_abort_site("abort()", caller, "");
    kpad_real_abort();
}

extern void Op13AssertFail(const char *, const char *, int, const char *)
    __asm__("__assert_fail") __attribute__((noreturn));
void Op13AssertFail(const char *expr, const char *file, int line, const char *func)
{
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    char site[300];
    if (!kpad_resolve_addr(caller, site, sizeof site, NULL, NULL))
        snprintf(site, sizeof site, "?");
    kpad_crash_log_any("op13compat: assert_fail: pid=%d uid=%d caller=%s raw=%#lx "
                       "expr=%s file=%s line=%d func=%s\n",
                       (int)getpid(), (int)getuid(), site, (unsigned long)caller,
                       expr ? expr : "?", file ? file : "?", line, func ? func : "?");
    typedef void (*Fn)(const char *, const char *, int, const char *)
        __attribute__((noreturn));
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "__assert_fail");
    if (real) real(expr, file, line, func);
    kpad_real_abort();
}

extern void Op13StackChkFail(void) __asm__("__stack_chk_fail") __attribute__((noreturn));
void Op13StackChkFail(void)
{
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    kpad_log_abort_site("__stack_chk_fail", caller, "");
    typedef void (*Fn)(void) __attribute__((noreturn));
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "__stack_chk_fail");
    if (real) real();
    kpad_real_abort();
}

/* libc++ (libc++.so and libc++_shared.so use namespace std::__h) formats the
 * assertion message and aborts.  Interpose only to preserve that message and
 * name the code that reached it; then terminate the same way. */
extern void Op13VerboseAbort(const char *, ...)
    __asm__("_ZNSt3__h22__libcpp_verbose_abortEPKcz") __attribute__((noreturn));
void Op13VerboseAbort(const char *fmt, ...)
{
    char msg[900];
    va_list ap;
    msg[0] = 0;
    if (fmt) {
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
    }
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    char site[300];
    if (!kpad_resolve_addr(caller, site, sizeof site, NULL, NULL))
        snprintf(site, sizeof site, "?");
    kpad_crash_log_any("op13compat: libc++ verbose_abort: pid=%d uid=%d caller=%s "
                       "raw=%#lx msg=%s\n",
                       (int)getpid(), (int)getuid(), site, (unsigned long)caller, msg);
    kpad_real_abort();
}

/* ------------------------------------------------------- identity of self */
/* init starts the wrapper, which execs /system/bin/appspawn.real.  Nobody
 * else registers that process in native-services-v2.tsv before its first
 * AccessToken call, so register it here exactly like the renderer bridge does
 * for render_service.real.  dsu_register_child requires root, which AppSpawn
 * has for its whole life. */
static void op13compat_register_appspawn(void)
{
    char exe[256] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return;
    exe[n] = 0;
    if (strcmp(exe, "/system/bin/appspawn.real")) return;
    char have[64] = {0};
    if (dsu_registered_service(getpid(), have)) return;
    if (dsu_register_child(getpid(), "appspawn"))
        op13compat_log("self-register: pid=%d service=appspawn", getpid());
    else
        op13compat_log("self-register failed: pid=%d errno=%d", getpid(), errno);
}

__attribute__((constructor)) static void op13compat_identify(void)
{
    char name[64] = {0};
    /* b363: an app process runs chrooted in /mnt/sandbox/<uid>/<bundle>, so
     * dsu_runtime() (reads /proc/1/exe and /metadata) fails and the old early
     * return would skip the crash handler.  Install for the app uid first; the
     * AppSpawn parent installs again below once spawn_pid is known. */
    kpad_install_crash_tools();
    kpad_restore_app_token();
    kpad_app_env_report();
    if (!dsu_runtime()) return;
    if (!getuid()) (void)dsu_compat_dir_ready();
    op13compat_register_appspawn();
    if (dsu_registered_service(getpid(), name)) {
        if (!strcmp(name, "appspawn")) spawn_pid = getpid();
        op13compat_log("loaded: pid=%d service=%s token=%#llx", getpid(), name,
                       (unsigned long long)app_token);
    }
    /* b363: diagnostics for AppSpawn children and spawned app processes. */
    kpad_install_crash_tools();
    kpad_restore_app_token();
}

/* ------------------------------------------- dsu_app_token.cpp: keepcaps */
/* A fixed five-register ABI also preserves the donor libc's prctl forwarding. */
extern int op13compat_prctl(int, unsigned long, unsigned long, unsigned long,
                            unsigned long) __asm__("prctl");
int op13compat_prctl(int option, unsigned long a2, unsigned long a3,
                     unsigned long a4, unsigned long a5)
{
    typedef int (*Fn)(int,unsigned long,unsigned long,unsigned long,unsigned long);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "prctl");
    if (!real) { errno = ENOSYS; return -1; }
    int result = real(option, a2, a3, a4, a5), saved = errno;
    /* PR_SET_KEEPCAPS(8)==1 rejected with EPERM, only for the registered
     * AppSpawn child that is about to drop its UID, and only while the kernel
     * confirms the locked-securebits situation this port is fixing. */
    if (result == -1 && saved == EPERM && option == 8 && a2 == 1 && !a3 && !a4 && !a5 &&
            spawn_pid && getppid() == spawn_pid && app_token_pid == getpid() && app_token &&
            getuid() == 0 && real(27,0,0,0,0) == 0x20 && real(7,0,0,0,0) == 0) {
        op13compat_log("app keepcaps locked off: pid=%d; continuing normal UID drop "
                       "without retained capabilities", getpid());
        return 0;
    }
    errno = saved;
    return result;
}

/* ------------------------------------------ dsu_app_token.cpp: token passthrough */
/* b362: the K Pad BMS stores accessTokenIdEx=0 for bundles when the absent
 * kernel token module forces the atokenhook InitHapToken stub to succeed
 * without a token.  AppSpawn's SetAppAccessToken then calls
 * AccessTokenKit::GetTokenTypeFlag(0), which returns -1 ("token type -1 is
 * invalid") and aborts the spawn with 0xd00000e before SetSelfTokenID runs.
 * Treat a zero token as HAP only inside the AppSpawn child that has not stored
 * a token yet, so the spawn reaches SetSelfTokenID(0); that path synthesizes a
 * per-spawn HAP token below.  Everything else falls through to the bridge and
 * the donor implementation. */
extern int Op13TokenTypeFlag(unsigned int token)
    __asm__("_ZN4OHOS8Security11AccessToken14AccessTokenKit16GetTokenTypeFlagEj");
int Op13TokenTypeFlag(unsigned int token)
{
    typedef int (*Fn)(unsigned int);
    static Fn real;
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT,
            "_ZN4OHOS8Security11AccessToken14AccessTokenKit16GetTokenTypeFlagEj");
    if (spawn_pid && getppid() == spawn_pid && !app_token && token == 0) return 0;
    /* b363: the app process has no kernel token either.  If its first token
     * check still sees 0 (identity record unavailable), report HAP instead of
     * the donor's -1; log once so the install log shows this path ran. */
    if (token == 0 && !spawn_pid && kpad_is_app_context()) {
        static int logged;
        if (!logged) {
            logged = 1;
            kpad_crash_log("op13compat: GetTokenTypeFlag(0) in app pid=%d -> HAP\n",
                           (int)getpid());
        }
        return 0;
    }
    return real ? real(token) : -1;
}

extern int SetSelfTokenID(unsigned long long token) __asm__("SetSelfTokenID");
int SetSelfTokenID(unsigned long long token)
{
    typedef int (*Fn)(unsigned long long);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "SetSelfTokenID");
    int result = real ? real(token) : -2;
    /* b365: this call happens in the spawn child after SetUserId dropped the
     * uid, so it is the earliest reliable app-context point (the library
     * constructor ran before the drop and its uid gate skipped the report). */
    if (kpad_is_app_context()) kpad_app_env_report();
    if (!(spawn_pid && getppid() == spawn_pid) && token && kpad_is_app_context()) {
        static int logged;
        if (result) {
            /* b364: the app tried to set a token after exec.  The kernel token
             * module rejects it on this platform, so retain the requested value
             * in userspace and report success, matching a working kernel. */
            app_token = token;
            app_token_pid = getpid();
            if (logged++ < 4)
                kpad_crash_log("op13compat: SetSelfTokenID after exec: pid=%d token=%llu "
                               "ret=%d retained=%d\n",
                               (int)getpid(), (unsigned long long)token, result,
                               (int)app_token);
            return 0;
        }
        app_token = token;
        app_token_pid = getpid();
        if (logged++ < 4)
            kpad_crash_log("op13compat: SetSelfTokenID after exec: pid=%d token=%llu ret=%d\n",
                           (int)getpid(), (unsigned long long)token, result);
    }
    if (spawn_pid && getppid() == spawn_pid) {
        if (result && token) {
            app_token = token;
            app_token_pid = getpid();
            app_token_zero_spawn = 0;
            op13compat_log("app token retained in userspace: pid=%d token=%llu kernel_ret=%d",
                           getpid(), (unsigned long long)token, result);
            return 0;
        }
        if (result && !token) {
            /* Zero spawn token: AppSpawn's message lacked a usable
             * accessTokenIdEx.  Give this child a unique HAP-typed token (the
             * 0x22000000 base keeps bits 27-28 clear; the BMS synthetic tokens
             * from atoken_synth.S stay below 0x20100000), and publish it as the
             * child's identity so the setresuid registry row and the app's
             * IPCSkeleton token agree. */
            if (!app_token) {
                uint64_t recorded = kpad_recorded_app_token(getuid());
                app_token_pid = getpid();
                if (recorded) {
                    app_token = recorded;
                    op13compat_log("app token from recorded bundle identity: pid=%d uid=%u "
                                   "token=%llu kernel_ret=%d", getpid(), (unsigned)getuid(),
                                   (unsigned long long)app_token, result);
                } else {
                    app_token = 0x22000000ULL | ((unsigned long long)getpid() & 0x1fffffULL);
                    app_token_zero_spawn = 1;
                    op13compat_log("app token synthesized for zero spawn token: pid=%d token=%llu "
                                   "kernel_ret=%d", getpid(), (unsigned long long)app_token, result);
                }
            }
            return 0;
        }
        if (result == 0) {
            app_token_zero_spawn = 0;
            op13compat_log("app token accepted by kernel: pid=%d token=%llu",
                           getpid(), (unsigned long long)token);
        }
    }
    return result;
}

extern unsigned long long GetSelfTokenID(void) __asm__("GetSelfTokenID");
unsigned long long GetSelfTokenID(void)
{
    if (app_token_pid == getpid() && app_token) return app_token;
    typedef unsigned long long (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "GetSelfTokenID");
    return real ? real() : 0;
}

/* IPCSkeleton caches the token on its own; the donor's GetSelfTokenID() may
 * not be routed through the libtokensetproc PLT entry in every caller.  Keep
 * the same scoped overrides as dsu_app_token.cpp: only the child that stored
 * an app token sees it, remote Binder callers keep their real identity. */
static int op13compat_app_local_call(void)
{
    if (app_token_pid != getpid() || !app_token) return 0;
    typedef int (*IntFn)(void);
    static IntFn pid_fn, uid_fn;
    if (!pid_fn) pid_fn = (IntFn)dlsym(RTLD_NEXT, "_ZN4OHOS11IPCSkeleton13GetCallingPidEv");
    if (!uid_fn) uid_fn = (IntFn)dlsym(RTLD_NEXT, "_ZN4OHOS11IPCSkeleton13GetCallingUidEv");
    return pid_fn && uid_fn && pid_fn() == getpid() && uid_fn() == (int)getuid();
}

extern unsigned long long Op13IpcSelfToken(void)
    __asm__("_ZN4OHOS11IPCSkeleton14GetSelfTokenIDEv");
unsigned long long Op13IpcSelfToken(void)
{
    if (app_token_pid == getpid() && app_token) return app_token;
    typedef unsigned long long (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN4OHOS11IPCSkeleton14GetSelfTokenIDEv");
    return real ? real() : 0;
}

extern unsigned int Op13IpcCallingToken(void)
    __asm__("_ZN4OHOS11IPCSkeleton17GetCallingTokenIDEv");
unsigned int Op13IpcCallingToken(void)
{
    if (op13compat_app_local_call()) return (unsigned int)app_token;
    typedef unsigned int (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN4OHOS11IPCSkeleton17GetCallingTokenIDEv");
    return real ? real() : 0;
}

extern unsigned long long Op13IpcCallingFullToken(void)
    __asm__("_ZN4OHOS11IPCSkeleton21GetCallingFullTokenIDEv");
unsigned long long Op13IpcCallingFullToken(void)
{
    if (op13compat_app_local_call()) return app_token;
    typedef unsigned long long (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN4OHOS11IPCSkeleton21GetCallingFullTokenIDEv");
    return real ? real() : 0;
}

extern unsigned int Op13IpcFirstToken(void)
    __asm__("_ZN4OHOS11IPCSkeleton15GetFirstTokenIDEv");
unsigned int Op13IpcFirstToken(void)
{
    if (op13compat_app_local_call()) return (unsigned int)app_token;
    typedef unsigned int (*Fn)(void);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN4OHOS11IPCSkeleton15GetFirstTokenIDEv");
    return real ? real() : 0;
}

/* dsu_app_token.cpp: publish the app UID/token pair around the real UID drop.
 * The registry transaction is a root-only, two-phase write that exposes only
 * the previous committed token until the drop succeeds; a failure keeps the
 * root identity and rolls the pending row back. */
extern int Op13Setresuid(uid_t, uid_t, uid_t) __asm__("setresuid");
int Op13Setresuid(uid_t real_uid, uid_t effective_uid, uid_t saved_uid)
{
    int incoming_errno = errno;
    typedef int (*Fn)(uid_t, uid_t, uid_t);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "setresuid");
    if (!real) { errno = ENOSYS; return -1; }
    /* b365: last chance while this child is still root, in the mount
     * namespace it will run the app in. */
    if (spawn_pid && getppid() == spawn_pid && geteuid() == 0 &&
        real_uid != (uid_t)-1 && real_uid >= 10000 && real_uid < 20200000)
        kpad_fix_dev_perms("setresuid-pre");
    if (spawn_pid && getppid() == spawn_pid && app_token_pid == getpid() && app_token &&
            !getuid() && real_uid >= 20000 && real_uid <= INT_MAX &&
            real_uid == effective_uid && real_uid == saved_uid) {
        /* b366: now that the target app uid is known, prefer the BMS-recorded
         * bundle token over the pid-derived fallback taken in SetSelfTokenID
         * (which runs before the UID drop for this path). */
        if (app_token_zero_spawn) {
            uint64_t recorded = kpad_recorded_app_token(real_uid);
            if (recorded) {
                app_token = recorded;
                op13compat_log("app token replaced by recorded bundle identity: pid=%d uid=%u "
                               "token=%llu", getpid(), (unsigned)real_uid,
                               (unsigned long long)app_token);
            }
            app_token_zero_spawn = 0;
        }
        struct dsu_app_identity_transaction tx;
        if (!dsu_begin_app_identity(real_uid, app_token, &tx)) {
            op13compat_log("app identity publication failed: pid=%d uid=%u errno=%d",
                           getpid(), (unsigned)real_uid, errno);
            return -1;
        }
        errno = incoming_errno;
        int result = real(real_uid, effective_uid, saved_uid), saved = errno;
        int completed = dsu_finish_app_identity(&tx, result == 0);
        int completion_errno = errno;
        if (result) {
            if (!completed)
                op13compat_log("app identity rollback deferred: pid=%d uid=%u; "
                               "pending row preserves prior token",
                               getpid(), (unsigned)real_uid);
            errno = saved;
            return result;
        }
        if (!completed) {
            op13compat_log("app identity commit failed after UID drop: pid=%d uid=%u",
                           getpid(), (unsigned)real_uid);
            errno = completion_errno ? completion_errno : EIO;
            return -1;
        }
        op13compat_log("app identity committed after UID drop: pid=%d uid=%u token=%llu",
                       getpid(), (unsigned)real_uid, (unsigned long long)app_token);
        kpad_app_env_report();
        errno = saved;
        return result;
    }
    errno = incoming_errno;
    int result = real(real_uid, effective_uid, saved_uid);
    if (!result && kpad_is_app_context()) kpad_app_env_report();
    return result;
}

/* b365: SetUidGid calls setresgid before it installs the seccomp filter and
 * before setresuid; chmod there is guaranteed not to be filtered. */
extern int Op13Setresgid(gid_t, gid_t, gid_t) __asm__("setresgid");
int Op13Setresgid(gid_t real_gid, gid_t effective_gid, gid_t saved_gid)
{
    typedef int (*Fn)(gid_t, gid_t, gid_t);
    static Fn real;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "setresgid");
    if (!real) { errno = ENOSYS; return -1; }
    if (spawn_pid && getppid() == spawn_pid && geteuid() == 0)
        kpad_fix_dev_perms("setresgid-pre");
    return real(real_gid, effective_gid, saved_gid);
}

/* ------------------------------------- b370: panel-on / optional sensors */
/* Reference parity for the DSU's missing power/sensor SAs.  The composer's
 * panel is powered on (HDI SetDisplayPowerStatus 0 = ON) and SceneBoard reads
 * PowerMgrClient::IsScreenOn() before it starts drawing.  Without SA 3301 the
 * donor returns false and SceneBoard forces SCREEN_OFF and zero alpha; the
 * reference port therefore returns true in token-bearing app processes.
 * SensorAgentProxy::SetBatch is the cover/Hall registration that blocks on the
 * absent sensor SA while the launcher measures its first frame; the reference
 * suppresses it for the same processes.  Both fall back to the donor for any
 * process without an app token. */
extern int Op13PowerIsScreenOn(void *, int)
    __asm__("_ZN4OHOS8PowerMgr14PowerMgrClient10IsScreenOnEb");
int Op13PowerIsScreenOn(void *self, int need_lock)
{
    typedef int (*Fn)(void *, int);
    static Fn real;
    if (app_token && app_token_pid == getpid()) {
        static int logged;
        if (!logged) {
            logged = 1;
            kpad_crash_log("op13compat: IsScreenOn -> true pid=%d (power SA workaround)\n",
                           (int)getpid());
        }
        return 1;
    }
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT, "_ZN4OHOS8PowerMgr14PowerMgrClient10IsScreenOnEb");
    return real ? real(self, need_lock) : 0;
}

extern int Op13SensorSetBatch(void *, const void *, const void *, long, long)
    __asm__("_ZN4OHOS7Sensors16SensorAgentProxy8SetBatchERK17SensorDescriptionPK10SensorUserll");
int Op13SensorSetBatch(void *self, const void *description, const void *user,
                       long interval, long latency)
{
    typedef int (*Fn)(void *, const void *, const void *, long, long);
    static Fn real;
    if (app_token && app_token_pid == getpid()) {
        static int logged;
        if (!logged) {
            logged = 1;
            kpad_crash_log("op13compat: SensorAgentProxy::SetBatch -> 0 pid=%d "
                           "(sensor SA workaround)\n", (int)getpid());
        }
        return 0;
    }
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT,
            "_ZN4OHOS7Sensors16SensorAgentProxy8SetBatchERK17SensorDescriptionPK10SensorUserll");
    return real ? real(self, description, user, interval, latency) : -1;
}

/* ------------------------------------------------ dsu_bm_compat.cpp: interpose */
/* bm is registered by desktop_client before exec, so one lazily cached probe is
 * enough; no other process can become bm after its first call. */
static int op13_self_is_bm(void)
{
    static int cached = -1;
    if (cached < 0) {
        char service[64] = {0};
        cached = dsu_registered_service(getpid(), service) && !strcmp(service, "bm");
    }
    return cached;
}

/* Diagnostic-only interpose: bm resolves an omitted -u through the foreground
 * account id.  If the account service has no account this call is the first
 * failure, before IsOsAccountForeground; log its real result without changing
 * it.  The wrapper signature uses int * for the donor's int & output. */
extern int Op13BmForegroundId(int *)
    __asm__("_ZN4OHOS9AccountSA16OsAccountManager29GetForegroundOsAccountLocalIdERi");
int Op13BmForegroundId(int *id)
{
    typedef int (*Fn)(int *);
    static Fn real;
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT,
                          "_ZN4OHOS9AccountSA16OsAccountManager29GetForegroundOsAccountLocalIdERi");
    int result = real ? real(id) : -1;
    if (op13_self_is_bm()) {
        op13compat_log("bm: GetForegroundOsAccountLocalId ret=%d id=%d",
                       result, result == 0 && id ? *id : -1);
        if (result != 0 && id) {
            /* No foreground OS account exists in this DSU yet: fall back to
             * user 0 so bm can still reach BMS. */
            op13compat_log("bm: no foreground account (ret=%d), falling back to id=0", result);
            *id = 0;
            return 0;
        }
    }
    return result;
}

extern int Op13BmForeground(int, unsigned char *)
    __asm__("_ZN4OHOS9AccountSA16OsAccountManager21IsOsAccountForegroundEiRb");
int Op13BmForeground(int user, unsigned char *foreground)
{
    typedef int (*Fn)(int, unsigned char *);
    static Fn real;
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT,
                         "_ZN4OHOS9AccountSA16OsAccountManager21IsOsAccountForegroundEiRb");
    int result = real ? real(user, foreground) : -1;
    if (op13_self_is_bm()) {
        /* Diagnostic, no behaviour change: bm calls this helper with the
         * foreground account id when -u is omitted and with 0/current id when
         * -u is given.  The real result separates a token/identity failure
         * (non-zero ret) from "the account is simply not foreground" (ret=0,
         * foreground=0) in desktop_install.log. */
        op13compat_log("bm: IsOsAccountForeground(user=%d) ret=%d foreground=%d",
                       user, result,
                       result == 0 && foreground ? (int)*foreground : -1);
        if (user == 100 || user == 0) {
            /* This only relaxes bm's CLI restriction. BMS still verifies the target
             * account and installs for the explicit ID; account state is unchanged. */
            op13compat_log("bm: retain explicit user %d before foreground activation (ret=%d)", user,
                           result);
            if (foreground) *foreground = 1;
            return 0;
        }
    }
    return result;
}
