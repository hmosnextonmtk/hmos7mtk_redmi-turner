/* Crash capture preload for the renderer launched directly by paramd (rendsup).
 *
 * Why this exists: renderer initialises half-way and then dies with SIGSEGV on
 * RSUniRenderThread.  Its HiLog tail is truncated at the crash line and OHOS
 * musl's sigchain (ld-musl-aarch64.so.1: signal_chain_handler + DFX special
 * handlers) prints its own text and rethrows the signal, so nothing records
 * where the fault was.  This library is placed first in the renderer's
 * LD_PRELOAD; on SIGSEGV/SIGBUS/SIGABRT it appends a self-contained report to
 * /data/harmony-logs/render-crash.log (falling back to the renderer's
 * /data/harmony-logs/render-direct.log, then the legacy /dev paths, /dev/kmsg
 * or fd 2) and exits with code 195, so the musl sigchain never gets to rethrow.
 * The report is also mirrored to fd 2 (render-direct.log) when it went to the
 * crash log, so the collected log has a second copy.
 *
 * Report contents (all from the faulting thread's ucontext):
 *   - signal name/number, si_code, si_addr, fault_address
 *   - PC, LR, SP, FP and the general purpose registers
 *   - /proc/self/maps lines containing PC, LR, SP, FP and a resolution
 *     "path+fileoff [start-end perms off=...]" for every address
 *   - a frame-pointer backtrace: the FP chain is walked with
 *     process_vm_readv() (an invalid address returns EFAULT instead of
 *     raising a nested fault); every return address is resolved against
 *     /proc/self/maps so each step says which .so and which offset it is in.
 *
 * Signal handling notes (b345-segvguard2):
 *   The b344 build exported a sigaction() interposer and raw-installed the
 *   guard for SIGILL as well.  That broke libcrypto's OPENSSL_cpuid_setup(),
 *   which installs a temporary SIGILL handler and executes optional CPU
 *   instructions inside sigsetjmp()/siglongjmp(): on a CPU that lacks one of
 *   the probed extensions the instruction raises SIGILL, the interposer had
 *   replaced the probe handler with the guard, and the renderer exited 195
 *   about one second after every start.  The interposer was also live before
 *   this library's constructor ran (libdfx_signalhandler installs handlers
 *   from its own constructor), so a probe fault could exit before any log
 *   was created.
 *
 *   b345 therefore does NOT export sigaction() and does NOT intercept other
 *   libraries' handler registrations.  It:
 *     - installs SIGSEGV/SIGBUS/SIGABRT directly at kernel level with raw
 *       rt_sigaction, preserving the kernel restorer of the action it
 *       replaces, so DFX's sigchain special handlers cannot rethrow first;
 *     - installs SIGILL only through the normal libc sigaction() (the OHOS
 *       sigchain user slot, no kernel override), so OPENSSL_cpuid_setup()'s
 *       temporary SIGILL probe handler can still run and longjmp back.  A
 *       real SIGILL still reaches the guard through the sigchain user slot
 *       unless a later library replaces that slot;
 *     - opens the crash log in the handler itself, so a crash before the
 *       constructor, or after the renderer closed pre-opened descriptors,
 *       still produces a report.
 *
 * Built with musl-gcc -O2 -fPIC -shared; no libc symbol is interposed.  The
 * handler uses raw syscalls and static buffers only.  Avoid stdio: emit()
 * only uses vsnprintf into a stack buffer and raw write(2)-style syscalls.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SEGV_CRASH_LOG
#define SEGV_CRASH_LOG "/data/harmony-logs/render-crash.log"
#endif
#ifndef SEGV_FALLBACK_LOG
#define SEGV_FALLBACK_LOG "/data/harmony-logs/render-direct.log"
#endif
/* The old tmpfs locations stay as a second fallback for a boot where /data
 * is not mounted yet. */
#ifndef SEGV_DEV_CRASH_LOG
#define SEGV_DEV_CRASH_LOG "/dev/render-crash.log"
#endif
#ifndef SEGV_DEV_FALLBACK_LOG
#define SEGV_DEV_FALLBACK_LOG "/dev/render-direct.log"
#endif
#ifndef SEGV_KMSG_LOG
#define SEGV_KMSG_LOG "/dev/kmsg"
#endif
#ifndef SEGV_EXIT_CODE
#define SEGV_EXIT_CODE 195
#endif
#ifndef SA_RESTORER
#define SA_RESTORER 0x04000000UL
#endif

#define SEGV_GUARD_ID "segvguard/2"
#define SEGV_MAX_FRAMES 16
#define SEGV_MAX_QUERIES (SEGV_MAX_FRAMES + 8)
#define SEGV_LINE_MAX 800

struct segv_query {
    uintptr_t addr;
    char tag[12];
    int found;
    char desc[420];
};

struct segv_frame {
    uintptr_t fp;
    uintptr_t ret;
    int ok;
};

struct segv_map {
    uintptr_t start;
    uintptr_t end;
    char perms[8];
    unsigned long long off;
    char path[300];
};

/* Kernel struct sigaction (arm64): handler, flags, restorer, 8-byte mask.
 * musl's struct sigaction is a different layout, so direct rt_sigaction needs
 * this translation.  Its restorer is preserved from the action we replace. */
struct segv_kaction {
    void *handler;
    unsigned long flags;
    void *restorer;
    unsigned long mask;
};

static volatile sig_atomic_t in_handler;
static int report_mirror_fd = -1;

static struct segv_query queries[SEGV_MAX_QUERIES];
static int nqueries;
static struct segv_frame frames[SEGV_MAX_FRAMES];
static int nframes;
static char frame_tags[SEGV_MAX_FRAMES][12];
static char pc_raw[2][SEGV_LINE_MAX];
static int pc_raw_n;

static void segv_handler(int sig, siginfo_t *si, void *ctxp);

/* ------------------------------------------------------------------ */
/* raw syscall helpers (safe inside the signal handler)                */
/* ------------------------------------------------------------------ */
static long raw_syscall6(long n, long a0, long a1, long a2, long a3,
                         long a4, long a5)
{
    return syscall(n, a0, a1, a2, a3, a4, a5);
}

static void raw_write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        long w = syscall(SYS_write, (long)fd, p, (long)n);
        if (w <= 0)
            break;
        p += (size_t)w;
        n -= (size_t)w;
    }
}

static void raw_close_fd(int fd)
{
    if (fd >= 0)
        (void)syscall(SYS_close, (long)fd);
}

static int raw_open_append(const char *path)
{
    return (int)syscall(SYS_openat, (long)AT_FDCWD, path,
                        (long)(O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC),
                        (long)0666);
}

static int raw_rt_sigaction(int sig, const struct segv_kaction *act,
                            struct segv_kaction *old)
{
    return (int)syscall(SYS_rt_sigaction, (long)sig, (long)act, (long)old,
                        (long)sizeof(unsigned long));
}

static unsigned long raw_gettid(void)
{
    return (unsigned long)syscall(SYS_gettid);
}

static unsigned long raw_getpid(void)
{
    return (unsigned long)syscall(SYS_getpid);
}

/* Write a one-off line to the crash log (falling back to render-direct.log)
 * and always mirror it to stderr, which paramd already points at
 * render-direct.log.  Never keeps an fd open across calls. */
static void note_line(const char *s, size_t n)
{
    static const char *const paths[] = {
        SEGV_CRASH_LOG, SEGV_FALLBACK_LOG,
        SEGV_DEV_CRASH_LOG, SEGV_DEV_FALLBACK_LOG,
    };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        int fd = raw_open_append(paths[i]);
        if (fd >= 0) {
            raw_write_all(fd, s, n);
            raw_close_fd(fd);
            break;
        }
    }
    raw_write_all(2, s, n);
}

/* Open the report destination from inside the handler.  Returns the fd and
 * records which one it is: 0 /data crash log, 1 /data render-direct.log,
 * 2 legacy /dev crash log, 3 legacy /dev render-direct.log, 4 /dev/kmsg,
 * 5 fd 2 fallback. */
static int open_report(int *kind)
{
    static const char *const paths[] = {
        SEGV_CRASH_LOG, SEGV_FALLBACK_LOG,
        SEGV_DEV_CRASH_LOG, SEGV_DEV_FALLBACK_LOG,
        SEGV_KMSG_LOG,
    };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        int fd = raw_open_append(paths[i]);
        if (fd >= 0) {
            *kind = (int)i;
            return fd;
        }
    }
    *kind = 5;
    return 2;
}

/* ------------------------------------------------------------------ */
/* formatting                                                          */
/* ------------------------------------------------------------------ */
static void emit(int fd, const char *fmt, ...)
{
    char b[SEGV_LINE_MAX];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if (n > (int)sizeof b - 1)
        n = (int)sizeof b - 1;
    raw_write_all(fd, b, (size_t)n);
    if (report_mirror_fd >= 0 && report_mirror_fd != fd)
        raw_write_all(report_mirror_fd, b, (size_t)n);
}

static const char *signal_name(int sig)
{
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGABRT: return "SIGABRT";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGTRAP: return "SIGTRAP";
    default: return "?";
    }
}

static const char *sicode_name(int sig, int code)
{
    switch (code) {
    case SI_USER: return "SI_USER";
    case SI_KERNEL: return "SI_KERNEL";
    case SI_QUEUE: return "SI_QUEUE";
    case SI_TKILL: return "SI_TKILL";
    default: break;
    }
    if (sig == SIGSEGV) {
        switch (code) {
        case SEGV_MAPERR: return "SEGV_MAPERR";
        case SEGV_ACCERR: return "SEGV_ACCERR";
        default: return "SEGV_?";
        }
    }
    if (sig == SIGBUS) {
        switch (code) {
        case BUS_ADRALN: return "BUS_ADRALN";
        case BUS_ADRERR: return "BUS_ADRERR";
        case BUS_OBJERR: return "BUS_OBJERR";
        default: return "BUS_?";
        }
    }
    if (sig == SIGILL) {
        switch (code) {
        case ILL_ILLOPC: return "ILL_ILLOPC";
        case ILL_ILLOPN: return "ILL_ILLOPN";
        case ILL_ILLADR: return "ILL_ILLADR";
        case ILL_ILLTRP: return "ILL_ILLTRP";
        case ILL_PRVOPC: return "ILL_PRVOPC";
        case ILL_PRVREG: return "ILL_PRVREG";
        case ILL_COPROC: return "ILL_COPROC";
        case ILL_BADSTK: return "ILL_BADSTK";
        default: return "ILL_?";
        }
    }
    return "?";
}

/* ------------------------------------------------------------------ */
/* memory access and maps parsing                                      */
/* ------------------------------------------------------------------ */
static int safe_read_mem(uintptr_t addr, void *buf, size_t len)
{
    struct iovec li;
    struct iovec ri;
    long r;

    if (addr == 0 || len == 0)
        return 0;
    li.iov_base = buf;
    li.iov_len = len;
    ri.iov_base = (void *)addr;
    ri.iov_len = len;
    r = raw_syscall6(SYS_process_vm_readv, (long)raw_getpid(),
                     (long)&li, 1L, (long)&ri, 1L, 0L);
    return r == (long)len;
}

static uintptr_t parse_hex(const char **ppin)
{
    const char *p = *ppin;
    uintptr_t v = 0;
    int any = 0;

    for (;; p++) {
        int c = (unsigned char)*p;
        int d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            break;
        v = (v << 4) | (uintptr_t)d;
        any = 1;
    }
    *ppin = p;
    return any ? v : 0;
}

static int parse_map_line(const char *line, struct segv_map *m)
{
    const char *p = line;
    size_t i;

    memset(m, 0, sizeof *m);
    m->start = parse_hex(&p);
    if (*p != '-')
        return 0;
    p++;
    m->end = parse_hex(&p);
    while (*p == ' ')
        p++;
    for (i = 0; i + 1 < sizeof m->perms && *p && *p != ' ' && *p != '\n'; i++)
        m->perms[i] = *p++;
    m->perms[i] = 0;
    while (*p == ' ')
        p++;
    m->off = (unsigned long long)parse_hex(&p);
    while (*p == ' ')
        p++;                                    /* dev major:minor */
    while (*p && *p != ' ' && *p != '\n')
        p++;
    while (*p == ' ')
        p++;
    while (*p && *p != ' ' && *p != '\n')
        p++;                                    /* inode */
    while (*p == ' ')
        p++;
    i = 0;
    while (*p && *p != '\n' && i + 1 < sizeof m->path)
        m->path[i++] = *p++;
    m->path[i] = 0;
    return m->end > m->start;
}

static void resolve_query(const struct segv_map *m, struct segv_query *q)
{
    unsigned long long delta;
    unsigned long long fileoff;
    const char *path;

    delta = (unsigned long long)(q->addr - m->start);
    fileoff = m->off + delta;
    path = m->path[0] ? m->path : "[anon]";
    snprintf(q->desc, sizeof q->desc,
             "%s+0x%llx [map 0x%llx-0x%llx %s off=0x%llx]",
             path, fileoff, (unsigned long long)m->start,
             (unsigned long long)m->end, m->perms, m->off);
    q->found = 1;
}

static void scan_one_line(const char *line)
{
    struct segv_map m;
    int i;

    if (!parse_map_line(line, &m))
        return;
    for (i = 0; i < nqueries; i++) {
        struct segv_query *q = &queries[i];
        if (q->found)
            continue;
        if (q->addr >= m.start && q->addr < m.end) {
            resolve_query(&m, q);
            if (i == 0 && pc_raw_n < 2) {
                snprintf(pc_raw[pc_raw_n], sizeof pc_raw[0], "%s", line);
                pc_raw_n++;
            }
        }
    }
}

static void scan_maps(void)
{
    char buf[4096];
    char line[SEGV_LINE_MAX];
    size_t ll = 0;
    int fd;
    long n;

    fd = (int)syscall(SYS_openat, (long)AT_FDCWD, "/proc/self/maps",
                      (long)(O_RDONLY | O_CLOEXEC), 0L);
    if (fd < 0)
        return;
    for (;;) {
        long i;
        n = syscall(SYS_read, (long)fd, buf, (long)sizeof buf);
        if (n <= 0)
            break;
        for (i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n') {
                line[ll] = 0;
                scan_one_line(line);
                ll = 0;
            } else if (ll + 1 < sizeof line) {
                line[ll++] = c;
            }
        }
    }
    if (ll > 0) {
        line[ll] = 0;
        scan_one_line(line);
    }
    (void)syscall(SYS_close, (long)fd);
}

static void add_query(uintptr_t addr, const char *tag)
{
    if (nqueries >= SEGV_MAX_QUERIES)
        return;
    queries[nqueries].addr = addr;
    {
        size_t i = 0;
        while (tag[i] && i + 1 < sizeof queries[nqueries].tag) {
            queries[nqueries].tag[i] = tag[i];
            i++;
        }
        queries[nqueries].tag[i] = 0;
    }
    queries[nqueries].found = 0;
    queries[nqueries].desc[0] = 0;
    nqueries++;
}

static const char *query_desc(int idx)
{
    if (idx < 0 || idx >= nqueries)
        return "?";
    return queries[idx].found ? queries[idx].desc : "NO MAPS LINE";
}

static void walk_fp_chain(uintptr_t fp)
{
    uintptr_t cur = fp;

    nframes = 0;
    while (nframes < SEGV_MAX_FRAMES) {
        uintptr_t saved_fp = 0;
        uintptr_t ret = 0;

        if (cur == 0 || (cur & 7) || cur < 0x1000)
            break;
        if (!safe_read_mem(cur, &saved_fp, sizeof saved_fp) ||
            !safe_read_mem(cur + 8, &ret, sizeof ret)) {
            frames[nframes].fp = cur;
            frames[nframes].ret = 0;
            frames[nframes].ok = 0;
            nframes++;
            break;
        }
        if (ret == 0)
            break;
        frames[nframes].fp = cur;
        frames[nframes].ret = ret;
        frames[nframes].ok = 1;
        nframes++;
        if (saved_fp <= cur)
            break;
        cur = saved_fp;
    }
}

/* ------------------------------------------------------------------ */
/* the handler                                                         */
/* ------------------------------------------------------------------ */
static void segv_handler(int sig, siginfo_t *si, void *ctxp)
{
    ucontext_t *uc = (ucontext_t *)ctxp;
    uintptr_t pc = 0, lr = 0, sp = 0, fp = 0, fault = 0;
    unsigned long *regs = 0;
    int fd;
    int kind;
    int i;
    int save_errno;

    if (in_handler)
        _exit(SEGV_EXIT_CODE);
    in_handler = 1;
    save_errno = errno;

    /* Open the report file here, not in the constructor: a fatal signal can
     * arrive before the constructor (another library's constructor) or after
     * the renderer closed the fds the constructor opened. */
    fd = open_report(&kind);
    /* Mirror the crash block into the renderer's stderr log (render-direct.log)
     * when the primary destination is not already that file. */
    report_mirror_fd = (kind == 0 || kind == 2 || kind == 4) ? 2 : -1;

#if defined(__aarch64__)
    if (uc) {
        regs = uc->uc_mcontext.regs;
        lr = (uintptr_t)regs[30];
        fp = (uintptr_t)regs[29];
        sp = (uintptr_t)uc->uc_mcontext.sp;
        pc = (uintptr_t)uc->uc_mcontext.pc;
        fault = (uintptr_t)uc->uc_mcontext.fault_address;
    }
#endif

    /* First line in the handler, before maps parsing or anything else that
     * could fault.  This is the marker that proves the guard actually got the
     * signal. */
    emit(fd, "segvguard: signal %d(%s) pid=%lu tid=%lu si_code=%d(%s) "
             "si_addr=%p fault_address=0x%lx\n",
         sig, signal_name(sig), raw_getpid(), raw_gettid(),
         si ? si->si_code : 0, sicode_name(sig, si ? si->si_code : 0),
         si ? si->si_addr : (void *)0, (unsigned long)fault);

    emit(fd, "\n==== segvguard: crash pid=%lu tid=%lu signal=%d(%s) "
             "si_code=%d(%s) si_addr=%p fault_address=0x%lx ====\n",
         raw_getpid(), raw_gettid(), sig, signal_name(sig),
         si ? si->si_code : 0,
         sicode_name(sig, si ? si->si_code : 0),
         si ? si->si_addr : (void *)0, (unsigned long)fault);
    emit(fd, "%s: build=%s signal_replaced_actions=0\n",
         SEGV_GUARD_ID, SEGV_GUARD_ID);
    emit(fd, "PC=0x%016lx LR=0x%016lx SP=0x%016lx FP=0x%016lx\n",
         (unsigned long)pc, (unsigned long)lr, (unsigned long)sp,
         (unsigned long)fp);
    if (regs) {
        emit(fd, "x0=0x%016lx x1=0x%016lx x2=0x%016lx x3=0x%016lx\n",
             regs[0], regs[1], regs[2], regs[3]);
        emit(fd, "x4=0x%016lx x5=0x%016lx x6=0x%016lx x7=0x%016lx\n",
             regs[4], regs[5], regs[6], regs[7]);
        emit(fd, "x8=0x%016lx x9=0x%016lx x10=0x%016lx x11=0x%016lx\n",
             regs[8], regs[9], regs[10], regs[11]);
        emit(fd, "x12=0x%016lx x13=0x%016lx x14=0x%016lx x15=0x%016lx\n",
             regs[12], regs[13], regs[14], regs[15]);
        emit(fd, "x16=0x%016lx x17=0x%016lx x18=0x%016lx x19=0x%016lx\n",
             regs[16], regs[17], regs[18], regs[19]);
        emit(fd, "x20=0x%016lx x21=0x%016lx x22=0x%016lx x23=0x%016lx\n",
             regs[20], regs[21], regs[22], regs[23]);
        emit(fd, "x24=0x%016lx x25=0x%016lx x26=0x%016lx x27=0x%016lx\n",
             regs[24], regs[25], regs[26], regs[27]);
        emit(fd, "x28=0x%016lx x29(fp)=0x%016lx x30(lr)=0x%016lx\n",
             regs[28], regs[29], regs[30]);
    }

    /* Collect the frame-pointer chain before the single maps scan so that
     * every address in the report is resolved in one pass. */
    walk_fp_chain(fp);

    nqueries = 0;
    pc_raw_n = 0;
    add_query(pc, "pc");
    add_query(lr, "lr");
    add_query(sp, "sp");
    add_query(fp, "fp");
    for (i = 0; i < nframes && nqueries < SEGV_MAX_QUERIES; i++) {
        if (frames[i].ok) {
            snprintf(frame_tags[i], sizeof frame_tags[i], "#%d", i + 2);
            add_query(frames[i].ret, frame_tags[i]);
        }
    }
    scan_maps();

    emit(fd, "-- pc/lr/sp/fp maps lookup --\n");
    emit(fd, "pc 0x%016lx -> %s\n", (unsigned long)pc, query_desc(0));
    emit(fd, "lr 0x%016lx -> %s\n", (unsigned long)lr, query_desc(1));
    emit(fd, "sp 0x%016lx -> %s\n", (unsigned long)sp, query_desc(2));
    emit(fd, "fp 0x%016lx -> %s\n", (unsigned long)fp, query_desc(3));
    emit(fd, "-- /proc/self/maps line(s) containing pc --\n");
    if (pc_raw_n == 0)
        emit(fd, "(none)\n");
    for (i = 0; i < pc_raw_n; i++)
        emit(fd, "%s\n", pc_raw[i]);

    emit(fd, "-- backtrace: #0 fault PC, #1 LR at fault, #2.. return addresses "
             "read from [fp,#8] along the frame-pointer chain --\n");
    emit(fd, "#0 pc=0x%016lx -> %s\n", (unsigned long)pc, query_desc(0));
    if (lr)
        emit(fd, "#1 lr=0x%016lx -> %s\n", (unsigned long)lr, query_desc(1));
    for (i = 0; i < nframes; i++) {
        if (!frames[i].ok) {
            emit(fd, "#%d fp=0x%016lx unreadable (process_vm_readv failed)\n",
                 i + 2, (unsigned long)frames[i].fp);
        } else {
            emit(fd, "#%d fp=0x%016lx ret=0x%016lx -> %s\n", i + 2,
                 (unsigned long)frames[i].fp,
                 (unsigned long)frames[i].ret,
                 query_desc(4 + i));
        }
    }
    if (nframes == 0)
        emit(fd, "(no usable frame pointer chain)\n");
    emit(fd, "==== segvguard: end pid=%lu (exit %d) ====\n",
         raw_getpid(), SEGV_EXIT_CODE);

    errno = save_errno;
    (void)raw_syscall6(SYS_fsync, (long)fd, 0, 0, 0, 0, 0);
    _exit(SEGV_EXIT_CODE);
}

/* ------------------------------------------------------------------ */
/* installing the guard                                               */
/* ------------------------------------------------------------------ */
static void fill_guard_action(struct sigaction *sa)
{
    memset(sa, 0, sizeof *sa);
    sa->sa_sigaction = segv_handler;
    sigfillset(&sa->sa_mask);
    sa->sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
}

static int kernel_handler_is(int sig, void *want)
{
    struct segv_kaction old;

    memset(&old, 0, sizeof old);
    if (raw_rt_sigaction(sig, NULL, &old) != 0)
        return -1;
    return old.handler == want;
}

/* Install the guard directly at kernel level for signals that DFX would
 * otherwise take first through its sigchain special handlers.  The restorer
 * (and SA_RESTORER) of the current kernel action is kept: OHOS meshes
 * sigaction always sets it, and the handler exits without returning anyway. */
static void raw_install_guard(int sig)
{
    struct segv_kaction old, ka;

    memset(&old, 0, sizeof old);
    if (raw_rt_sigaction(sig, NULL, &old) != 0)
        memset(&old, 0, sizeof old);
    memset(&ka, 0, sizeof ka);
    ka.handler = (void *)segv_handler;
    ka.flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    if ((old.flags & SA_RESTORER) && old.restorer) {
        ka.flags |= SA_RESTORER;
        ka.restorer = old.restorer;
    }
    ka.mask = ~0UL;
    (void)raw_rt_sigaction(sig, &ka, NULL);
}

static void log_armed(int sig, const char *mode, int detail)
{
    char m[256];
    int n = snprintf(m, sizeof m,
                     "segvguard: armed %s sig=%d mode=%s detail=%d build=%s\n",
                     SEGV_GUARD_ID, sig, mode, detail, SEGV_GUARD_ID);
    if (n > 0)
        note_line(m, (size_t)n);
}

__attribute__((constructor)) static void segv_guard_init(void)
{
    static const int kernel_sigs[] = { SIGSEGV, SIGBUS, SIGABRT };
    struct sigaction sa;
    unsigned int i;
    char m[256];
    int n;

    /* First thing in the constructor: prove this library was loaded and the
     * constructor ran, even when the process dies moments later. */
    n = snprintf(m, sizeof m,
                 "segvguard: loaded pid=%lu tid=%lu build=%s\n",
                 raw_getpid(), raw_gettid(), SEGV_GUARD_ID);
    if (n > 0)
        note_line(m, (size_t)n);

    /* SIGSEGV/SIGBUS/SIGABRT: kernel-level guard, so DFX's sigchain special
     * handlers cannot rethrow before the report is written. */
    for (i = 0; i < sizeof kernel_sigs / sizeof kernel_sigs[0]; i++) {
        raw_install_guard(kernel_sigs[i]);
        log_armed(kernel_sigs[i], "kernel",
                  kernel_handler_is(kernel_sigs[i], (void *)segv_handler));
    }

    /* SIGILL: do NOT override the kernel handler.  libcrypto's
     * OPENSSL_cpuid_setup() installs a temporary SIGILL handler around CPU
     * probing; it must keep working.  Installing the guard into the normal
     * OHOS sigchain user slot lets a real SIGILL still be reported while a
     * later sigaction() can temporarily replace and restore it. */
    memset(&sa, 0, sizeof sa);
    fill_guard_action(&sa);
    {
        struct sigaction old;
        int rc;
        memset(&old, 0, sizeof old);
        rc = sigaction(SIGILL, &sa, &old);
        log_armed(SIGILL, "sigchain-user-slot", rc);
    }

    /* Note the guard mode in the log; this line is also a place to notice a
     * stale older build (b344) if someone reads render-direct.log. */
    n = snprintf(m, sizeof m,
                 "segvguard: ready %s: SEGV/BUS/ABRT kernel, ILL sigchain user "
                 "slot; no sigaction interposer\n",
                 SEGV_GUARD_ID);
    if (n > 0)
        note_line(m, (size_t)n);
}
