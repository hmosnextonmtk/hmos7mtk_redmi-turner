/*
 * b387: the renderer's software EGL (Mesa kms_swrast) imports the donor
 * gralloc dma-bufs through
 *
 *     drmPrimeFDToHandle(card0, dma_buf_fd, &gem_handle)
 *     drmIoctl(card0, DRM_IOCTL_MODE_MAP_DUMB, &map_req)
 *     mmap(card0, size, PROT_READ|PROT_WRITE, MAP_SHARED, map_req.offset)
 *
 * On this MTK mediatek-drm stack the imported GEM object has no CPU cookie
 * (mtk_gem_prime_import_sg_table() leaves cookie == NULL, and
 * mtk_drm_gem_object_mmap() passes that NULL cookie to dma_mmap_attrs()), so
 * the GEM mmap faults with SIGBUS(BUS_OBJERR) on the first write.  The b386
 * crash (libgallium util_format R8G8->RGBA, si_addr at the mapping) is this
 * mapping, not a size mismatch: the allocator did return the linear 23,101,440
 * bytes (heap-trace) and GetRgbHebcBlockSize is not used when compressType=0.
 *
 * Fix the mapping without touching the kernel: remember every dma-buf fd that
 * drmPrimeFDToHandle() imported, and when kms_swrast asks for MAP_DUMB + mmap
 * of one of those imported handles, mmap the *original dma-buf fd* directly
 * instead.  A direct dma-buf fd mmap maps the system-heap pages normally.
 *
 * Only render_service gets this preload (paramd's RENDSUP_PRELOAD).  The
 * composer's own frame_dump already mmaps the dma-buf fd directly and is fine.
 *
 * b389 adds a passive trace of the OHOS native-window calls that Mesa's OHOS
 * EGL platform makes (libEGL_impl -> libsurface): CreateNativeWindowFromSurface,
 * NativeWindowRequestBuffer/FlushBuffer/CancelBuffer.  RS's composer Redraw is
 * supposed to draw into HdiOutput's "FrameBuffer" producer surface and flush
 * it; b388 showed GetFramebuffer "no availableBuffers" while RS logged
 * GetDisplayClientTargetProperty -2 and the EGL buffer-age errors.  These
 * wrappers only observe and forward (real symbols via dlsym(RTLD_NEXT)); they
 * do not change behaviour, so the next boot shows whether the FrameBuffer
 * producer is requested/flushed at all, which format/size it asks for, and
 * the exact return codes.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#define GPM_BUILD "b394-fhd"

/* Values from tools/composer/inc/drm (aarch64, glibc-free musl build). */
#define GPM_IOCTL_MODE_MAP_DUMB        0xc01064b3UL
#define GPM_IOCTL_MODE_DESTROY_DUMB    0xc00464b4UL
#define GPM_IOCTL_PRIME_FD_TO_HANDLE   0xc00c642eUL
#define GPM_IOCTL_PRIME_HANDLE_TO_FD   0xc00c642dUL
#define GPM_IOCTL_GEM_CLOSE            0x40086409UL

struct gpm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};

struct gpm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct gpm_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

struct gpm_destroy_dumb {
    uint32_t handle;
};

#define GPM_MAX 1024

struct gpm_entry {
    int used;
    int drm_fd;
    uint32_t handle;
    int dmabuf_fd;
    long long size;
};

static struct gpm_entry g_entries[GPM_MAX];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* Per-thread MAP_DUMB -> mmap handoff.  kms_sw_map() calls MAP_DUMB and then
 * mmap on the same thread. */
static __thread struct {
    int valid;
    int drm_fd;
    uint64_t offset;
    int dmabuf_fd;
    uint32_t handle;
} g_pending;

static int g_log_import, g_log_map, g_log_redirect, g_log_destroy;

static void gpm_klog(const char *fmt, ...)
{
    char line[320];
    va_list ap;
    int n = snprintf(line, sizeof line, "gpumapfix: ");
    if (n < 0 || (size_t)n >= sizeof line)
        return;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    if (m < 0)
        return;
    size_t len = (size_t)n + (size_t)m;
    if (len >= sizeof line - 1)
        len = sizeof line - 1;
    if (len == 0 || line[len - 1] != '\n')
        line[len++] = '\n';
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t w = write(fd, line, len);
        (void)w;
        close(fd);
    }
    /* b390/b391: /dev/kmsg is not writable from every renderer context; keep
     * a copy in the already-mirrored heap-trace.log so the trace is readable.
     * paramd caps that file at 512 KiB (collect_dev_logs) and skips it whole
     * once it is bigger, so read it on the device if it stops updating. */
    int lf = open("/data/harmony-logs/heap-trace.log",
                  O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (lf >= 0) {
        ssize_t w = write(lf, line, len);
        (void)w;
        close(lf);
    }
}

static int gpm_find_locked(int drm_fd, uint32_t handle, int *dmabuf_fd, long long *size)
{
    for (int i = 0; i < GPM_MAX; i++) {
        if (g_entries[i].used && g_entries[i].drm_fd == drm_fd &&
            g_entries[i].handle == handle) {
            if (dmabuf_fd)
                *dmabuf_fd = g_entries[i].dmabuf_fd;
            if (size)
                *size = g_entries[i].size;
            return 1;
        }
    }
    return 0;
}

static int gpm_find(int drm_fd, uint32_t handle, int *dmabuf_fd, long long *size)
{
    pthread_mutex_lock(&g_lock);
    int found = gpm_find_locked(drm_fd, handle, dmabuf_fd, size);
    pthread_mutex_unlock(&g_lock);
    return found;
}

static int gpm_add(int drm_fd, uint32_t handle, int dmabuf_fd, long long size)
{
    pthread_mutex_lock(&g_lock);
    int rc = -1;
    for (int i = 0; i < GPM_MAX; i++) {
        if (!g_entries[i].used) {
            g_entries[i].used = 1;
            g_entries[i].drm_fd = drm_fd;
            g_entries[i].handle = handle;
            g_entries[i].dmabuf_fd = dmabuf_fd;
            g_entries[i].size = size;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int gpm_remove(int drm_fd, uint32_t handle, int *dmabuf_fd)
{
    pthread_mutex_lock(&g_lock);
    int rc = 0;
    for (int i = 0; i < GPM_MAX; i++) {
        if (g_entries[i].used && g_entries[i].drm_fd == drm_fd &&
            g_entries[i].handle == handle) {
            if (dmabuf_fd)
                *dmabuf_fd = g_entries[i].dmabuf_fd;
            memset(&g_entries[i], 0, sizeof g_entries[i]);
            rc = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static void gpm_clear_pending(void)
{
    if (g_pending.valid) {
        close(g_pending.dmabuf_fd);
        g_pending.valid = 0;
    }
}

static int gpm_ioctl_retry(int fd, unsigned long req, void *arg)
{
    int ret;
    do {
        ret = (int)syscall(SYS_ioctl, fd, req, arg);
    } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
    return ret;
}

static int gpm_dupfd(int fd)
{
    int n = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (n < 0)
        n = dup(fd);
    return n;
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
    struct gpm_prime_handle args;
    memset(&args, 0, sizeof args);
    args.fd = prime_fd;
    int ret = gpm_ioctl_retry(fd, GPM_IOCTL_PRIME_FD_TO_HANDLE, &args);
    if (ret < 0)
        return ret;
    if (handle)
        *handle = args.handle;

    long long size = -1;
    off_t end = lseek(prime_fd, 0, SEEK_END);
    if (end >= 0) {
        size = (long long)end;
        (void)lseek(prime_fd, 0, SEEK_SET);
    }
    int dupfd = gpm_dupfd(prime_fd);
    if (dupfd >= 0) {
        if (gpm_add(fd, args.handle, dupfd, size) != 0) {
            close(dupfd);
            gpm_klog("import table full, handle=%u not tracked", args.handle);
        } else if (__atomic_fetch_add(&g_log_import, 1, __ATOMIC_RELAXED) < 32) {
            gpm_klog("import drm_fd=%d handle=%u dmabuf_fd=%d size=%lld",
                     fd, args.handle, dupfd, size);
        }
    }
    return ret;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    int dmabuf_fd = -1;
    long long size = -1;
    if (prime_fd && gpm_find(fd, handle, &dmabuf_fd, &size)) {
        int dupfd = gpm_dupfd(dmabuf_fd);
        if (dupfd >= 0) {
            *prime_fd = dupfd;
            return 0;
        }
    }
    struct gpm_prime_handle args;
    memset(&args, 0, sizeof args);
    args.handle = handle;
    args.flags = flags;
    args.fd = -1;
    int ret = gpm_ioctl_retry(fd, GPM_IOCTL_PRIME_HANDLE_TO_FD, &args);
    if (ret == 0 && prime_fd)
        *prime_fd = args.fd;
    return ret;
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    gpm_clear_pending();
    int ret = gpm_ioctl_retry(fd, request, arg);
    if (ret == 0) {
        if (request == GPM_IOCTL_MODE_MAP_DUMB && arg) {
            struct gpm_map_dumb *m = (struct gpm_map_dumb *)arg;
            int dmabuf_fd = -1;
            long long size = -1;
            if (gpm_find(fd, m->handle, &dmabuf_fd, &size)) {
                int dupfd = gpm_dupfd(dmabuf_fd);
                if (dupfd >= 0) {
                    g_pending.valid = 1;
                    g_pending.drm_fd = fd;
                    g_pending.offset = m->offset;
                    g_pending.dmabuf_fd = dupfd;
                    g_pending.handle = m->handle;
                    if (__atomic_fetch_add(&g_log_map, 1, __ATOMIC_RELAXED) < 32) {
                        gpm_klog("map_dumb drm_fd=%d handle=%u offset=%llu -> dmabuf_fd=%d",
                                 fd, m->handle, (unsigned long long)m->offset, dupfd);
                    }
                }
            }
        } else if (request == GPM_IOCTL_MODE_DESTROY_DUMB && arg) {
            struct gpm_destroy_dumb *d = (struct gpm_destroy_dumb *)arg;
            int dmabuf_fd = -1;
            if (gpm_remove(fd, d->handle, &dmabuf_fd)) {
                /* The GEM handle was created by PRIME_FD_TO_HANDLE, not as a
                 * dumb object; close it and skip the driver's dumb destroy. */
                struct gpm_gem_close gc;
                memset(&gc, 0, sizeof gc);
                gc.handle = d->handle;
                (void)gpm_ioctl_retry(fd, GPM_IOCTL_GEM_CLOSE, &gc);
                close(dmabuf_fd);
                ret = 0;
                if (__atomic_fetch_add(&g_log_destroy, 1, __ATOMIC_RELAXED) < 16) {
                    gpm_klog("destroy imported handle=%u -> GEM_CLOSE", d->handle);
                }
            }
        } else if (request == GPM_IOCTL_GEM_CLOSE && arg) {
            struct gpm_gem_close *g = (struct gpm_gem_close *)arg;
            int dmabuf_fd = -1;
            if (gpm_remove(fd, g->handle, &dmabuf_fd)) {
                close(dmabuf_fd);
                if (__atomic_fetch_add(&g_log_destroy, 1, __ATOMIC_RELAXED) < 16) {
                    gpm_klog("gem_close tracked handle=%u", g->handle);
                }
            }
        }
    }
    return ret;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset)
{
    if (g_pending.valid) {
        if (fd == g_pending.drm_fd && (uint64_t)offset == g_pending.offset) {
            int mfd = g_pending.dmabuf_fd;
            uint32_t h = g_pending.handle;
            g_pending.valid = 0;
            void *p = (void *)syscall(SYS_mmap, addr, len, prot, flags, mfd, (off_t)0);
            int e = errno;
            close(mfd);
            if (p == MAP_FAILED) {
                gpm_klog("mmap redirect failed handle=%u size=%zu errno=%d (falling back)",
                         h, len, e);
                void *q = (void *)syscall(SYS_mmap, addr, len, prot, flags, fd, offset);
                return q;
            }
            if (__atomic_fetch_add(&g_log_redirect, 1, __ATOMIC_RELAXED) < 16) {
                gpm_klog("mmap redirect handle=%u len=%zu -> dmabuf_fd=%d (offset 0)",
                         h, len, mfd);
            }
            return p;
        }
        gpm_clear_pending();
    }
    return (void *)syscall(SYS_mmap, addr, len, prot, flags, fd, offset);
}

/* ---- b389/b391: passive OHOS native-window + EGL trace -------------------
 *
 * EGL -> libsurface -> FrameBuffer producer.  Everything here only observes
 * and forwards; it must never change behaviour:
 *   - every "real" symbol is looked up with dlsym(RTLD_NEXT, ...) and, if that
 *     fails, from the providing library through dlopen() (RTLD_NOLOAD first,
 *     then a normal RTLD_LOCAL open).  The old code returned a hard error when
 *     RTLD_NEXT found nothing, which could break the very path it measured;
 *   - if even that fails, the wrapper fails OPEN (FlushBuffer/CancelBuffer say
 *     success, eglSwapBuffers says EGL_TRUE, eglQuerySurface says success with
 *     age 0) and logs "REAL MISSING <name>".  Only the two factory/dequeue
 *     calls that cannot invent an object (RequestBuffer, CreateNativeWindow,
 *     eglCreateWindowSurface) still fail, because handing a NULL buffer to the
 *     caller would crash it immediately.
 *
 * b391 fix: Region is { struct Rect *rects; int32_t rectNumber; } (16 bytes:
 * pointer at +0, count at +8), NOT four int32.  Mesa always passes
 * {rects=NULL, rectNumber=0} (platform_ohos.c ANativeWindow_queueBuffer), so
 * the old "region=0,0,0,0" log was really "(rects low, rects high, count, pad)"
 * and must not be read as geometry.  The struct below matches the real one
 * byte for byte, so the forward is exact.
 */
typedef struct {
    const void *rects;      /* struct Rect *rects */
    int32_t rectNumber;
    int32_t reserved;
} gpm_region;
_Static_assert(sizeof(gpm_region) == 16, "Region is pointer + int32");
_Static_assert(__builtin_offsetof(gpm_region, rectNumber) == 8, "Region count offset");

/* OHOS BufferHandle (libsurface / display_buffer), 56 bytes. */
struct gpm_bh {
    int32_t fd, width, stride, height, size, format;
    uint64_t usage;
    void *vir_addr;
    uint64_t phy_addr;
    uint32_t reserve_fds, reserve_ints;
};

typedef int32_t (*gpm_nw_req_fn)(void *, void **, int32_t *);
typedef int32_t (*gpm_nw_flush_fn)(void *, void *, int32_t, gpm_region);
typedef int32_t (*gpm_nw_cancel_fn)(void *, void *);
typedef void *(*gpm_nw_create_fn)(void *);
typedef void *(*gpm_nw_getbh_fn)(void *);

static gpm_nw_req_fn g_nw_request;
static gpm_nw_flush_fn g_nw_flush;
static gpm_nw_cancel_fn g_nw_cancel;
static gpm_nw_create_fn g_nw_create;
static gpm_nw_getbh_fn g_nw_getbh;
static pthread_once_t g_nw_once = PTHREAD_ONCE_INIT;
static int g_nw_req_logs, g_nw_flush_logs, g_nw_cancel_logs, g_nw_create_logs;
typedef unsigned int gpm_egl_bool;
static gpm_egl_bool (*g_egl_swap)(void *, void *);
static gpm_egl_bool (*g_egl_query)(void *, void *, int, int *);
static unsigned int (*g_egl_get_error)(void);
static void *(*g_egl_create_win)(void *, void *, void *, const void *);
static int g_egl_swap_logs, g_egl_query_logs, g_egl_cws_logs;

#define GPM_NW_LIB  "libsurface.z.so"
#define GPM_EGL_LIB "libEGL.so"

static void *gpm_real_sym(const char *name, const char *lib)
{
    void *p = dlsym(RTLD_NEXT, name);
    if (p != 0) return p;
    if (lib != 0) {
        void *h = dlopen(lib, RTLD_LAZY | RTLD_NOLOAD);
        if (h == 0) h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
        if (h != 0) {
            p = dlsym(h, name);
            if (p != 0) return p;
        }
    }
    gpm_klog("REAL MISSING %s (lib=%s)", name, lib != 0 ? lib : "?");
    return 0;
}

static void g_nw_init(void)
{
    g_nw_request = (gpm_nw_req_fn)gpm_real_sym("NativeWindowRequestBuffer", GPM_NW_LIB);
    g_nw_flush = (gpm_nw_flush_fn)gpm_real_sym("NativeWindowFlushBuffer", GPM_NW_LIB);
    g_nw_cancel = (gpm_nw_cancel_fn)gpm_real_sym("NativeWindowCancelBuffer", GPM_NW_LIB);
    g_nw_create = (gpm_nw_create_fn)gpm_real_sym("CreateNativeWindowFromSurface", GPM_NW_LIB);
    g_nw_getbh = (gpm_nw_getbh_fn)gpm_real_sym("OH_NativeWindow_GetBufferHandleFromNative", GPM_NW_LIB);
    g_egl_swap = (gpm_egl_bool (*)(void *, void *))gpm_real_sym("eglSwapBuffers", GPM_EGL_LIB);
    g_egl_query = (gpm_egl_bool (*)(void *, void *, int, int *))gpm_real_sym("eglQuerySurface", GPM_EGL_LIB);
    g_egl_get_error = (unsigned int (*)(void))gpm_real_sym("eglGetError", GPM_EGL_LIB);
    g_egl_create_win = (void *(*)(void *, void *, void *, const void *))
        gpm_real_sym("eglCreateWindowSurface", GPM_EGL_LIB);
    gpm_klog("nw trace ready req=%d flush=%d cancel=%d create=%d bh=%d swap=%d query=%d err=%d cws=%d",
             g_nw_request != 0, g_nw_flush != 0, g_nw_cancel != 0, g_nw_create != 0,
             g_nw_getbh != 0, g_egl_swap != 0, g_egl_query != 0, g_egl_get_error != 0,
             g_egl_create_win != 0);
    gpm_klog("nw trace real req=%p flush=%p cancel=%p create=%p bh=%p swap=%p query=%p cws=%p",
             (void *)g_nw_request, (void *)g_nw_flush, (void *)g_nw_cancel,
             (void *)g_nw_create, (void *)g_nw_getbh, (void *)g_egl_swap,
             (void *)g_egl_query, (void *)g_egl_create_win);
}

static void g_nw_log_bh(const char *tag, void *win, void *buf, int32_t ret, int32_t fence)
{
    if (g_nw_getbh != 0 && buf != 0) {
        struct gpm_bh *bh = (struct gpm_bh *)g_nw_getbh(buf);
        if (bh != 0) {
            gpm_klog("%s tid=%d win=%p buf=%p ret=%d fence=%d fd=%d %dx%d stride=%d size=%d fmt=%d usage=%llu",
                     tag, (int)syscall(SYS_gettid), win, buf, ret, fence, bh->fd, bh->width, bh->height,
                     bh->stride, bh->size, bh->format, (unsigned long long)bh->usage);
            return;
        }
    }
    gpm_klog("%s tid=%d win=%p buf=%p ret=%d fence=%d (no handle)",
             tag, (int)syscall(SYS_gettid), win, buf, ret, fence);
}

void *CreateNativeWindowFromSurface(void *surface)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_nw_create == 0)
        return 0;
    void *w = g_nw_create(surface);
    int n = __atomic_fetch_add(&g_nw_create_logs, 1, __ATOMIC_RELAXED);
    if (n < 64 || (n & 1023) == 0)
        gpm_klog("nw create n=%d tid=%d surface=%p win=%p", n, (int)syscall(SYS_gettid), surface, w);
    return w;
}

int32_t NativeWindowRequestBuffer(void *win, void **buf, int32_t *fence)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_nw_request == 0) {
        /* No buffer can be invented here: a 0 return would hand the caller a
         * NULL OHNativeWindowBuffer.  gpm_real_sym already tried RTLD_NEXT and
         * libsurface.z.so, so this only fires if the symbol is really gone. */
        if (g_nw_req_logs++ < 4)
            gpm_klog("nw req: real missing, cannot dequeue");
        return -1;
    }
    int32_t r = g_nw_request(win, buf, fence);
    int n = __atomic_fetch_add(&g_nw_req_logs, 1, __ATOMIC_RELAXED);
    if (n < 64 || (n & 1023) == 0)
        g_nw_log_bh("nw req", win, buf != 0 ? *buf : 0, r, fence != 0 ? *fence : -9);
    return r;
}

int32_t NativeWindowFlushBuffer(void *win, void *buf, int32_t fence, gpm_region region)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_nw_flush == 0)
        return 0;   /* fail open: Mesa ignores this return anyway */
    int32_t r = g_nw_flush(win, buf, fence, region);
    int n = __atomic_fetch_add(&g_nw_flush_logs, 1, __ATOMIC_RELAXED);
    if (n < 64 || (n & 1023) == 0) {
        g_nw_log_bh("nw flush", win, buf, r, fence);
        /* rects is a pointer, rectNumber the damage count (Mesa sends 0/0). */
        if (n < 24)
            gpm_klog("nw flush region rects=%p n=%d tid=%d", region.rects, region.rectNumber,
                     (int)syscall(SYS_gettid));
    }
    return r;
}

int32_t NativeWindowCancelBuffer(void *win, void *buf)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_nw_cancel == 0)
        return 0;
    int32_t r = g_nw_cancel(win, buf);
    int n = __atomic_fetch_add(&g_nw_cancel_logs, 1, __ATOMIC_RELAXED);
    if (n < 64)
        gpm_klog("nw cancel n=%d tid=%d win=%p buf=%p ret=%d", n, (int)syscall(SYS_gettid), win, buf, r);
    return r;
}

/* EGL-level trace: CreateWindowSurface (which NativeWindow is the EGL window
 * bound to), SwapBuffers result/error and the buffer-age query. */
void *eglCreateWindowSurface(void *dpy, void *config, void *win, const void *attrib_list)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_egl_create_win == 0)
        return 0;
    void *s = g_egl_create_win(dpy, config, win, attrib_list);
    int n = __atomic_fetch_add(&g_egl_cws_logs, 1, __ATOMIC_RELAXED);
    if (n < 32 || (n & 1023) == 0) {
        unsigned int e = g_egl_get_error != 0 ? g_egl_get_error() : 0;
        gpm_klog("egl create win n=%d tid=%d dpy=%p win=%p surf=%p err=0x%x",
                 n, (int)syscall(SYS_gettid), dpy, win, s, e);
    }
    return s;
}

unsigned int eglSwapBuffers(void *dpy, void *surf)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_egl_swap == 0)
        return 1;   /* fail open: EGL_TRUE, never turn a trace into a swap failure */
    gpm_egl_bool r = g_egl_swap(dpy, surf);
    int n = __atomic_fetch_add(&g_egl_swap_logs, 1, __ATOMIC_RELAXED);
    if (n < 64 || (n & 1023) == 0) {
        unsigned int e = g_egl_get_error != 0 ? g_egl_get_error() : 0;
        gpm_klog("egl swap n=%d tid=%d surf=%p ret=%u err=0x%x",
                 n, (int)syscall(SYS_gettid), surf, r, e);
    }
    return r;
}

unsigned int eglQuerySurface(void *dpy, void *surf, int attr, int *value)
{
    pthread_once(&g_nw_once, g_nw_init);
    if (g_egl_query == 0) {
        if (value != 0) *value = 0;
        return 1;   /* fail open */
    }
    gpm_egl_bool r = g_egl_query(dpy, surf, attr, value);
    /* 0x313D = EGL_BUFFER_AGE_EXT (EGL_KHR_partial_update). */
    if (attr == 0x313d) {
        int n = __atomic_fetch_add(&g_egl_query_logs, 1, __ATOMIC_RELAXED);
        if (n < 32 || (n & 1023) == 0) {
            unsigned int e = g_egl_get_error != 0 ? g_egl_get_error() : 0;
            gpm_klog("egl age n=%d tid=%d surf=%p ret=%u value=%d err=0x%x",
                     n, (int)syscall(SYS_gettid), surf, r, value != 0 ? *value : -9, e);
        }
    }
    return r;
}

__attribute__((constructor)) static void gpm_init(void)
{
    gpm_klog("loaded pid=%d build=%s", (int)getpid(), GPM_BUILD);
}
