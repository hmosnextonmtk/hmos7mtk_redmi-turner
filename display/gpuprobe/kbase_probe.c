/*
 * kbase_probe.c - minimal /dev/mali0 mali_kbase handshake probe.
 *
 * SPDX-License-Identifier: MIT
 *
 * Purpose: prove that the DSU guest can talk to the MT6991 Mali kbase driver
 * before any Mesa / DDK work.  It performs only the same handshake the vendor
 * OpenGL driver and Mesa's kbase backend do:
 *
 *   open(/dev/mali0) -> VERSION_CHECK_CSF/JM -> SET_FLAGS
 *                    -> MEM_ALLOC_EX (fallback MEM_ALLOC) -> mmap -> CPU RW
 *
 * The ioctl numbers and structure layouts are copied from the Mesa kbase fork
 * `include/drm-uapi/mali_kbase_ioctl.h` (Copyright (c) 2026 Alhkxsj,
 * SPDX-License-Identifier: MIT), which targets this exact kernel
 * (MT6991 / Mali-G925 / mali_kbase r49p1, UK/UAPI 1.30).  No vendor blob and
 * no bionic library is required; this file is a plain musl program.
 *
 * Build (guest, musl):
 *   aarch64-linux-musl-gcc -O2 -Wall -Wextra -o kbase_probe kbase_probe.c
 *
 * Run (guest, root is not strictly required if /dev/mali0 is 0666):
 *   /system/etc/kpad-gpu/kbase_probe
 *
 * Expected log:
 *   gpu-probe: node=/dev/mali0 char=1 mode=0666 dev=10:283
 *   gpu-probe: gpuinfo=Mali-G925-Immortalis 12 cores r0p1 0x0D080300
 *   gpu-probe: kbase: version=1.30 flavour=CSF (UAPI)
 *   gpu-probe: set_flags ok
 *   gpu-probe: alloc variant=alloc_ex_normal flags_in=0x280f flags_out=0x... gpu_va=0x...
 *   gpu-probe: mmap len=16384 prot=3 ok
 *   gpu-probe: cpu write/read back 4 pages PASS
 *   gpu-probe: RESULT kbase=PASS
 *
 * Failure meanings:
 *   open(...)=ENODEV  -> kbase module is not loaded (add the GPU module closure)
 *   open(...)=EACCES  -> /dev/mali0 permissions (paramd normally makes 0666)
 *   VERSION_CHECK=ENOTTY -> this device is not exposing mali_kbase CSF/JM
 *   MEM_ALLOC=ENOTTY  -> retry with the other allocator variant (handled here)
 *   mmap=EPERM        -> prot does not match the CPU bits in the request flags;
 *                        the probe only uses flags that request CPU read+write
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define KBASE_IOCTL_TYPE 0x80
#define KBASE_PAGE_SIZE  4096

struct kbase_ioctl_version_check {
    uint16_t major;
    uint16_t minor;
};

struct kbase_ioctl_set_flags {
    uint32_t create_flags;
};

union kbase_ioctl_mem_alloc {
    struct {
        uint64_t va_pages;
        uint64_t commit_pages;
        uint64_t extension;
        uint64_t flags;
    } in;
    struct {
        uint64_t flags;
        uint64_t gpu_va;
    } out;
};

union kbase_ioctl_mem_alloc_ex {
    struct {
        uint64_t va_pages;
        uint64_t commit_pages;
        uint64_t extension;
        uint64_t flags;
        uint64_t fixed_address;
        uint64_t extra[3];
    } in;
    struct {
        uint64_t flags;
        uint64_t gpu_va;
    } out;
};

struct kbase_ioctl_mem_free {
    uint64_t gpu_addr;
};

#define KBASE_IOCTL_VERSION_CHECK_JM \
    _IOWR(KBASE_IOCTL_TYPE, 0, struct kbase_ioctl_version_check)
#define KBASE_IOCTL_VERSION_CHECK_CSF \
    _IOWR(KBASE_IOCTL_TYPE, 52, struct kbase_ioctl_version_check)
#define KBASE_IOCTL_SET_FLAGS \
    _IOW(KBASE_IOCTL_TYPE, 1, struct kbase_ioctl_set_flags)
#define KBASE_IOCTL_MEM_ALLOC \
    _IOWR(KBASE_IOCTL_TYPE, 5, union kbase_ioctl_mem_alloc)
#define KBASE_IOCTL_MEM_ALLOC_EX \
    _IOWR(KBASE_IOCTL_TYPE, 59, union kbase_ioctl_mem_alloc_ex)
#define KBASE_IOCTL_MEM_FREE \
    _IOW(KBASE_IOCTL_TYPE, 7, struct kbase_ioctl_mem_free)

#define BASE_MEM_PROT_CPU_RD          (1ull << 0)
#define BASE_MEM_PROT_CPU_WR          (1ull << 1)
#define BASE_MEM_PROT_GPU_RD          (1ull << 2)
#define BASE_MEM_PROT_GPU_WR          (1ull << 3)
#define BASE_MEM_COHERENT_LOCAL       (1ull << 11)
#define BASE_MEM_SAME_VA              (1ull << 13)

/* normal user BO flags: CPU+GPU read/write, MTK coherent local, same VA */
#define FLAGS_NORMAL \
    (BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | \
     BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | \
     BASE_MEM_COHERENT_LOCAL | BASE_MEM_SAME_VA)
/* same without SAME_VA (the legacy mmap-cookie-less form) */
#define FLAGS_NO_SAME_VA \
    (BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | \
     BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | \
     BASE_MEM_COHERENT_LOCAL)
/* bare minimum CPU+GPU read/write, used by earlier kbase probes (Husk) */
#define FLAGS_BASIC \
    (BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | \
     BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR)

static int kmsg_fd = -2;

static void kmsg_write(const char *line)
{
    if (kmsg_fd == -2)
        kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kmsg_fd >= 0) {
        char buf[700];
        int n = snprintf(buf, sizeof buf, "kbase-probe: %s\n", line);
        if (n > 0) {
            ssize_t wr = write(kmsg_fd, buf, (size_t)n);
            (void)wr;
        }
    }
}

static void logmsg(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "gpu-probe: %s\n", buf);
    fflush(stderr);
    kmsg_write(buf);
}

static ssize_t read_file(const char *path, char *out, size_t outsz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, out, outsz - 1);
    close(fd);
    if (n < 0)
        return -1;
    out[n] = 0;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
        out[--n] = 0;
    return n;
}

static int try_alloc(int fd, const char *name, uint64_t flags, int use_ex,
                     uint64_t pages, uint64_t *out_va, uint64_t *out_flags)
{
    if (use_ex) {
        union kbase_ioctl_mem_alloc_ex req;
        memset(&req, 0, sizeof req);
        req.in.va_pages = pages;
        req.in.commit_pages = pages;
        req.in.flags = flags;
        errno = 0;
        if (ioctl(fd, KBASE_IOCTL_MEM_ALLOC_EX, &req) != 0) {
            logmsg("alloc variant=%s flags_in=0x%llx ret=-1 errno=%d (%s)",
                   name, (unsigned long long)flags, errno, strerror(errno));
            return -1;
        }
        *out_va = req.out.gpu_va;
        *out_flags = req.out.flags;
        logmsg("alloc variant=%s flags_in=0x%llx flags_out=0x%llx gpu_va=0x%llx",
               name, (unsigned long long)flags,
               (unsigned long long)req.out.flags,
               (unsigned long long)req.out.gpu_va);
        return 0;
    } else {
        union kbase_ioctl_mem_alloc req;
        memset(&req, 0, sizeof req);
        req.in.va_pages = pages;
        req.in.commit_pages = pages;
        req.in.flags = flags;
        errno = 0;
        if (ioctl(fd, KBASE_IOCTL_MEM_ALLOC, &req) != 0) {
            logmsg("alloc variant=%s flags_in=0x%llx ret=-1 errno=%d (%s)",
                   name, (unsigned long long)flags, errno, strerror(errno));
            return -1;
        }
        *out_va = req.out.gpu_va;
        *out_flags = req.out.flags;
        logmsg("alloc variant=%s flags_in=0x%llx flags_out=0x%llx gpu_va=0x%llx",
               name, (unsigned long long)flags,
               (unsigned long long)req.out.flags,
               (unsigned long long)req.out.gpu_va);
        return 0;
    }
}

static void free_region(int fd, uint64_t gpu_va)
{
    struct kbase_ioctl_mem_free req = { .gpu_addr = gpu_va };
    errno = 0;
    if (ioctl(fd, KBASE_IOCTL_MEM_FREE, &req) != 0)
        logmsg("mem_free gpu_va=0x%llx errno=%d", (unsigned long long)gpu_va,
               errno);
}

int main(int argc, char **argv)
{
    const char *node = "/dev/mali0";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--node") && i + 1 < argc)
            node = argv[++i];
        else if (!strcmp(argv[i], "--help")) {
            fprintf(stderr, "usage: %s [--node /dev/mali0]\n", argv[0]);
            return 0;
        }
    }

    logmsg("=== kbase probe start ===");

    struct stat st;
    if (stat(node, &st) != 0) {
        logmsg("stat %s failed errno=%d (%s)", node, errno, strerror(errno));
        logmsg("RESULT kbase=FAIL (stat)");
        return 1;
    }
    logmsg("node=%s char=%d mode=%04o dev=%u:%u", node,
           S_ISCHR(st.st_mode) ? 1 : 0, (unsigned)(st.st_mode & 07777),
           major(st.st_rdev), minor(st.st_rdev));

    char buf[512];
    if (read_file("/sys/class/misc/mali0/device/gpuinfo", buf, sizeof buf) > 0 ||
        read_file("/sys/devices/platform/soc/48000000.mali/gpuinfo", buf,
                  sizeof buf) > 0)
        logmsg("gpuinfo=%s", buf);
    else
        logmsg("gpuinfo=MISSING (is the kbase module loaded?)");

    if (read_file("/sys/module/mali_kbase_mt6991_r49/version", buf,
                  sizeof buf) > 0)
        logmsg("module_version=%s", buf);
    if (read_file("/sys/module/mali_kbase_mt6991_r49/parameters/fw_name", buf,
                  sizeof buf) > 0)
        logmsg("fw_name=%s", buf);

    int fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        logmsg("open %s failed errno=%d (%s)", node, errno, strerror(errno));
        if (errno == ENODEV)
            logmsg("hint: kbase module not loaded; see GPU_PLAN.md P0 module list");
        logmsg("RESULT kbase=FAIL (open)");
        return 1;
    }

    struct kbase_ioctl_version_check ver;
    memset(&ver, 0, sizeof ver);
    errno = 0;
    int is_csf = ioctl(fd, KBASE_IOCTL_VERSION_CHECK_CSF, &ver) == 0;
    if (!is_csf) {
        int csf_errno = errno;
        memset(&ver, 0, sizeof ver);
        errno = 0;
        if (ioctl(fd, KBASE_IOCTL_VERSION_CHECK_JM, &ver) != 0) {
            logmsg("version_check failed: CSF errno=%d, JM errno=%d (%s)",
                   csf_errno, errno, strerror(errno));
            logmsg("RESULT kbase=FAIL (version_check)");
            close(fd);
            return 1;
        }
    }
    logmsg("kbase: version=%u.%u flavour=%s (UAPI)", ver.major, ver.minor,
           is_csf ? "CSF" : "JM");
    if (is_csf && ver.major != 1) {
        logmsg("warning: CSF major=%u, this probe was written for UAPI 1.x",
               ver.major);
    }

    struct kbase_ioctl_set_flags sf;
    memset(&sf, 0, sizeof sf);
    errno = 0;
    if (ioctl(fd, KBASE_IOCTL_SET_FLAGS, &sf) != 0) {
        logmsg("set_flags failed errno=%d (%s)", errno, strerror(errno));
        logmsg("RESULT kbase=FAIL (set_flags)");
        close(fd);
        return 1;
    }
    logmsg("set_flags ok (create_flags=0)");

    /* 16 KiB: four pages, enough to prove the mapping is really writable. */
    const uint64_t pages = 4;
    const size_t len = (size_t)pages * KBASE_PAGE_SIZE;

    struct attempt {
        const char *name;
        uint64_t flags;
        int use_ex;
        int same_va;
    } attempts[] = {
        { "alloc_ex_normal",     FLAGS_NORMAL,     1, 1 },
        { "alloc_ex_no_same_va", FLAGS_NO_SAME_VA, 1, 0 },
        { "alloc_ex_basic",      FLAGS_BASIC,      1, 0 },
        { "alloc_legacy_normal", FLAGS_NORMAL,     0, 1 },
        { "alloc_legacy_basic",  FLAGS_BASIC,      0, 0 },
    };

    for (unsigned i = 0; i < sizeof attempts / sizeof attempts[0]; i++) {
        uint64_t gpu_va = 0, out_flags = 0;
        if (try_alloc(fd, attempts[i].name, attempts[i].flags,
                      attempts[i].use_ex, pages, &gpu_va, &out_flags) != 0)
            continue;

        errno = 0;
        void *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                         (off_t)gpu_va);
        if (map == MAP_FAILED) {
            logmsg("mmap len=%zu prot=3 offset=0x%llx failed errno=%d (%s)",
                   len, (unsigned long long)gpu_va, errno, strerror(errno));
            free_region(fd, gpu_va);
            continue;
        }
        logmsg("mmap len=%zu prot=3 offset=0x%llx ok (ptr=%p)", len,
               (unsigned long long)gpu_va, map);

        uint8_t *p = (uint8_t *)map;
        int pattern_ok = 1;
        for (uint64_t page = 0; page < pages; page++) {
            uint8_t *q = p + page * KBASE_PAGE_SIZE;
            for (size_t off = 0; off < KBASE_PAGE_SIZE; off += 64) {
                q[off + 0] = (uint8_t)(0xA5 ^ page);
                q[off + 1] = (uint8_t)(0x5A ^ page);
                q[off + 2] = (uint8_t)(page + 1);
                q[off + 3] = 0xFF;
            }
        }
        for (uint64_t page = 0; page < pages && pattern_ok; page++) {
            uint8_t *q = p + page * KBASE_PAGE_SIZE;
            for (size_t off = 0; off < KBASE_PAGE_SIZE; off += 64) {
                if (q[off + 0] != (uint8_t)(0xA5 ^ page) ||
                    q[off + 1] != (uint8_t)(0x5A ^ page) ||
                    q[off + 2] != (uint8_t)(page + 1) ||
                    q[off + 3] != 0xFF) {
                    logmsg("cpu readback mismatch page=%llu off=%zu got=%02x %02x %02x %02x",
                           (unsigned long long)page, off, q[off + 0],
                           q[off + 1], q[off + 2], q[off + 3]);
                    pattern_ok = 0;
                    break;
                }
            }
        }
        logmsg("cpu write/read back %llu pages %s",
               (unsigned long long)pages, pattern_ok ? "PASS" : "FAIL");
        munmap(map, len);
        /* SAME_VA frees on munmap; the legacy form must be freed explicitly. */
        if (!attempts[i].same_va)
            free_region(fd, gpu_va);

        close(fd);
        logmsg("RESULT kbase=%s variant=%s flags_out=0x%llx",
               pattern_ok ? "PASS" : "FAIL", attempts[i].name,
               (unsigned long long)out_flags);
        return pattern_ok ? 0 : 1;
    }

    logmsg("all allocator variants failed");
    logmsg("RESULT kbase=FAIL (no working alloc+mmap)");
    close(fd);
    return 1;
}
