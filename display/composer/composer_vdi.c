// libdisplay_composer_vdi_impl.z.so for the Redmi K Pad (MT6991).
//
// HarmonyOS 7's composer_host dlopens this library and drives it through the
// flat C symbols below (extern "C", references passed as pointers). The donor
// Kirin implementation talks to Kirin display hardware; this one drives the
// media/MTK KMS through the legacy DRM interface, which is the only display
// interface this Android kernel exposes (no atomic props, no fbdev).
//
// Composition strategy: client composition only. render_service composites the
// whole frame into the client target buffer. SetDisplayClientBuffer() and
// SetLayerBuffer() only record the handle, geometry and acquire fence; the
// frame is imported and scanned out on Commit(), after waiting for the fence.
//
// Buffer layout: OHOS BufferHandle (56 bytes, the layout used by this donor):
//   fd(+0) width(+4) stride(+8) height(+12) size(+16) format(+20)
//   usage(+24) virAddr(+32) phyAddr(+40) reserveFds(+48) reserveInts(+52)
// We duplicate the dma-buf fd but take over the incoming acquire fence as-is.
// Duplicating the fence would leak one sync_file per frame and exhaust the
// 1024-fd NOFILE limit.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <stdbool.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/mman.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

#ifndef DRM_IOCTL_MODE_CREATE_BLOB
struct drm_mode_create_blob_fallback { uint64_t data; uint32_t length; uint32_t blob_id; };
#define DRM_IOCTL_MODE_CREATE_BLOB DRM_IOWR(0xBD, struct drm_mode_create_blob_fallback)
#endif
#ifndef DRM_IOCTL_RMFB
#define DRM_IOCTL_RMFB DRM_IOWR(0xBB, unsigned int)
#endif

/* b392: release id.  It is printed with the load banner so a device log can
 * prove which VDI is running without hashing the library. */
#define VDI_BUILD "b403-blackguard"

/* OHOS DispErrCode values. */
#define OK 0
#define FAIL (-1)
#define FD_ERR (-2)
#define PARAM_ERR (-3)
#define NOT_SUPPORT (-5)

/* OHOS PixelFormat values we can scan out (display_composer_type.h). */
enum {
    PIXEL_FMT_RGB_565 = 3,
    PIXEL_FMT_RGBX_8888 = 11,
    PIXEL_FMT_RGBA_8888 = 12,
    PIXEL_FMT_BGRX_8888 = 19,
    PIXEL_FMT_BGRA_8888 = 20,
};

/* ---- OHOS ABI types (libc++ layout, treated opaquely where std is involved) ---- */
typedef struct { void *b, *e, *c; } abi_vec;

typedef struct {
    unsigned char name[24];      /* std::string, caller owned: never touched */
    int32_t type;
    uint32_t phyWidth, phyHeight, supportLayers, virtualDispCount;
    uint8_t supportWriteBack;
    uint8_t pad[3];
    uint32_t propertyCount;
    uint8_t pad2[4];             /* the reference std::vector is 8-byte aligned */
    unsigned char props[24];     /* std::vector<PropertyObject> at +56 */
} __attribute__((aligned(8))) abi_display_capability;
_Static_assert(sizeof(abi_display_capability) == 80, "capability size");
_Static_assert(__builtin_offsetof(abi_display_capability, props) == 56,
               "capability props offset (reference static_assert: 56)");

typedef struct { int32_t width, height; uint32_t freshRate; int32_t id; } __attribute__((aligned(8))) abi_mode_info;
typedef struct { int32_t x, y, w, h; } abi_irect;
typedef struct {
    bool enGlobalAlpha, enPixelAlpha;
    uint8_t globalAlpha;         /* reference name: alpha0 */
    uint8_t alpha1;
    uint8_t gAlpha;
    uint8_t pad[3];
} __attribute__((aligned(8))) abi_layer_alpha;
_Static_assert(sizeof(abi_layer_alpha) == 8, "LayerAlpha size (reference: 8)");
typedef struct { int32_t width, height, type, bpp, pixFormat; int32_t pad; } __attribute__((aligned(8))) abi_layer_info;

/* OHOS display_buffer BufferHandle: 56 bytes including the implicit tail. */
typedef struct {
    int32_t fd;
    int32_t width;
    int32_t stride;
    int32_t height;
    int32_t size;
    int32_t format;
    uint64_t usage;
    void *virAddr;
    uint64_t phyAddr;
    uint32_t reserveFds;
    uint32_t reserveInts;
} abi_buffer_handle;
_Static_assert(sizeof(abi_buffer_handle) == 56, "BufferHandle size");
_Static_assert(__builtin_offsetof(abi_buffer_handle, usage) == 24, "BufferHandle usage offset");

/* ---- state ---- */
static int drm_fd = -1;
/* b368: SETCRTC is a DRM_MASTER ioctl.  The VDI used to rely on being the
 * first opener of card0, but render_service opens card0 at ~t=20 s (before
 * splash claims master at ~t=23 s), and splash only drops master/exits once it
 * sees the composer host.  If splash is not the master when we open (fixed
 * detection, or splash already gone) the plain open may not make us master on
 * every kernel, so acquire it explicitly and retry once the owner has left. */
static volatile int drm_master_held;
/* Display discovery can now happen after the constructor's early card0 open. */
static int drm_display_ok;
static uint32_t conn_id, crtc_id;
static struct drm_mode_modeinfo mode;
static int panel_w, panel_h;
static uint32_t cur_fb, cur_gem;
static int power_on = 1;
static uint32_t backlight = 128;
/* LCD backlight.  The OnePlus 13 OLED reference writes the DRM connector
 * "brightness" property; the MTK legacy DSI connector on this K Pad exposes
 * only EDID/DPMS/link-status/non-desktop/TILE/CAPS_BLOB_ID.  On the device
 * /sys/class/backlight has zero entries and the real node is
 * /sys/class/leds/lcd-backlight (max_brightness=4095, writable), so the leds
 * node is probed first and /sys/class/backlight remains as a fallback for
 * other donor boards. */
static char bl_dir[160];
static uint32_t bl_max, bl_logical_max = 65535;
static int bl_ready, bl_logs;
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static void (*vblank_cb)(uint32_t, uint64_t, void *);
static void *vblank_data;
static volatile int vblank_enabled;
static volatile int vblank_run = 1;
static pthread_t vblank_tid;
static int vblank_started;

/* Buffers received from composer_host. The fd is our own dup; acquire is an
 * owned fence fd (taken over from the caller, never duplicated). */
typedef struct {
    int fd;
    int acquire;
    int valid;
    int32_t width, height, stride, size, format;
    /* Effective scanout geometry derived from the real dma-buf length.  The
     * donor gralloc handle can over-report stride relative to the allocation
     * (b384: stride=7680 while the heap-backed dma-buf is 7616*3008); ADDFB2
     * must use the pitch the allocation really has, never the inflated field. */
    int32_t pitch;        /* effective bytes per row for ADDFB2 */
    int32_t rows;         /* rows that fit in `size` at `pitch` */
    int clamped;          /* 0 exact, 1 pitch from size/height, 2 rows truncated */
    uint64_t usage;
} vdi_buffer;

static vdi_buffer client_buf = { .fd = -1, .acquire = -1 };

/* b391: per-layer table.
 *
 * The 1.5 HDI service creates one VDI layer per RS surface and addresses every
 * SetLayer* call by the id CreateLayer returned.  The old code returned the
 * constant 1, so every surface collided on id 1 in HdiOutput::layerIdMap_
 * (only the last layer survived and SetLayer* cross-talked), and
 * GetDisplayCompChange returned an empty list, so no layer was ever marked
 * GRAPHIC_COMPOSITION_CLIENT: HdiLayer::UpdateCompositionType() was never
 * called with CLIENT, RS's DrawLayers skipped every DEVICE layer (black
 * frame) and FlushScreen() got an empty compClientLayers (no fence merge).
 *
 * Layer ids are now unique (monotonic, never 0), the buffer and the
 * properties the HDI forwards are kept per id, PrepareDisplayLayers reports
 * every live layer as GRAPHIC_COMPOSITION_CLIENT (0) because this VDI never
 * does device composition, and GetDisplayReleaseFence answers for all of them.
 * 32 slots are far above the visible-layer count of a phone screen. */
#define VDI_MAX_LAYERS 32
typedef struct {
    int in_use;
    uint32_t id;
    vdi_buffer buf;             /* fd/acquire are -1 until the first SetLayerBuffer */
    abi_layer_alpha alpha;
    abi_irect crop;
    uint32_t zorder;
    int32_t comp_type;          /* as last reported by SetLayerCompositionType */
    int32_t visible;            /* rects in the last SetLayerVisibleRegion */
    int32_t dirty;              /* rects in the last SetLayerDirtyRegion */
} vdi_layer;
static vdi_layer g_layers[VDI_MAX_LAYERS];
static uint32_t next_layer_id = 1;
static int layer_buf_logs, comp_change_logs, unknown_layer_logs;
/* GRAPHIC_COMPOSITION_CLIENT.  surface_type.h (RS) and display_type.h (HDI)
 * both enumerate COMPOSITION_CLIENT first, so the value is 0, not 2. */
#define VDI_COMPOSITION_CLIENT 0

/* All three helpers are called with mtx held. */
static vdi_layer *layer_by_id_locked(uint32_t id)
{
    if (id == 0) return NULL;
    for (int i = 0; i < VDI_MAX_LAYERS; i++) {
        if (g_layers[i].in_use && g_layers[i].id == id) return &g_layers[i];
    }
    return NULL;
}

static int layer_count_locked(void)
{
    int n = 0;
    for (int i = 0; i < VDI_MAX_LAYERS; i++)
        if (g_layers[i].in_use) n++;
    return n;
}

static vdi_layer *layer_alloc_locked(uint32_t *out_id)
{
    for (int i = 0; i < VDI_MAX_LAYERS; i++) {
        if (g_layers[i].in_use) continue;
        uint32_t cand = next_layer_id++;
        if (cand == 0) cand = next_layer_id++;
        if (layer_by_id_locked(cand)) continue;   /* only after a 2^32 wrap */
        memset(&g_layers[i], 0, sizeof g_layers[i]);
        g_layers[i].in_use = 1;
        g_layers[i].id = cand;
        g_layers[i].buf.fd = -1;
        g_layers[i].buf.acquire = -1;
        if (out_id) *out_id = cand;
        return &g_layers[i];
    }
    if (out_id) *out_id = 0;
    return NULL;
}
/* Geometry cache for KBUF/RAW14 logging: log early frames, every time the
 * handle geometry changes, and periodically afterwards.  A one-shot counter
 * (the b384 code stopped after 32) hides the geometry once the ring wraps. */
struct kbuf_log_state {
    int32_t width, height, stride, size, format;
    uint64_t usage;
    unsigned long long n, rawn;
};
static struct kbuf_log_state kbuf_client, kbuf_layer;
static int present_attempts;
static int present_setup_logged;
static int client_deferred_logged;
static int no_buffer_logged;

/* ---- b392: page-flip state for present_locked() ---------------------------
 *
 * The first frame of a given buffer geometry still needs a legacy SETCRTC to
 * bring the CRTC up (the panel is blank then anyway).  Every later frame with
 * the same width/height/pitch/format is submitted with
 * DRM_IOCTL_MODE_PAGE_FLIP so the DSI panel is not cycled through a modeset on
 * every refresh (a modeset is what black-flashes the panel and is much slower
 * than a primary-plane flip on the MTK legacy KMS path).
 *
 * The flip event is consumed before present_locked() returns: only then is the
 * fb replaced by the flip safe to RMFB and the fence returned to HdiOutput.
 * A driver without PAGE_FLIP (EINVAL/ENOTTY/EOPNOTSUPP/ENOSYS) is detected
 * once and the synchronous SETCRTC path is kept for the rest of the session;
 * SETCRTC stays the fallback whenever a flip event is not delivered. */
#define VDI_FLIP_WAIT_MS 100
static int flip_supported = -1;     /* -1 untested, 0 unsupported, 1 working */
static uint32_t flip_pending_fb;    /* fb submitted by an unconfirmed flip */
static uint32_t flip_pending_old;   /* fb it replaces, still scanning until then */
static uint64_t flip_pending_seq;   /* user_data of that flip */
static uint64_t flip_seq_ctr;
static unsigned long long flip_ok, flip_fail, flip_timeout, setcrtc_count;
static int flip_logs, flip_fail_logs, flip_timeout_logs;
static int mode_set_valid;          /* a SETCRTC established this geometry */
static int mode_set_w, mode_set_h, mode_set_pitch;
static uint32_t mode_set_fourcc;
static int first_present_logged, first_content_logged;
static long long vdi_load_us;

__attribute__((constructor)) static void beacon(void);
static int ensure_card0(void);
static int find_display(void);
static void backlight_probe(void);
static uint32_t fourcc_for(int32_t fmt, int *bpp);

static void klog(const char *fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char line[460];
        int n = snprintf(line, sizeof line, "harmony-composer: %s\n", buf);
        if (write(fd, line, (size_t)n) < 0) { }
        close(fd);
    }
}

static int read_str_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        n--;
    buf[n] = 0;
    return 0;
}

static long read_long_file(const char *path, long fallback)
{
    char b[64];
    if (read_str_file(path, b, sizeof b)) return fallback;
    char *end = NULL;
    long v = strtol(b, &end, 10);
    return end == b ? fallback : v;
}

/* Scale a logical 16-bit brightness to the panel's sysfs range.  The K Pad's
 * brightness service uses the same 0..65535 scale as the reference donor. */
static uint32_t scale_u32(uint32_t v, uint32_t from, uint32_t to)
{
    if (!v || !from || !to) return 0;
    uint64_t r = ((uint64_t)v * (uint64_t)to + (uint64_t)from / 2) / (uint64_t)from;
    if (!r) r = 1;                      /* never turn a non-zero level fully off */
    return (uint32_t)(r > to ? to : r);
}

/* Monotonic microseconds: used by the b392 page-flip/first-frame timings. */
static long long mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* b368: acquire DRM master before render_service's Mesa kms_swrast opens
 * card0.  The renderer opens card0 at ~t=63 s; splash holds master until it
 * sees the composer host at ~t=42 s and then drops it.  Opening card0 here and
 * retrying SET_MASTER for a few seconds wins that race, so the renderer's
 * open is non-master and the composer (not the renderer) owns KMS. */
static void *master_retry(void *arg)
{
    (void)arg;
    for (int i = 0; i < 300 && !drm_master_held; i++) {
        if (ioctl(drm_fd, DRM_IOCTL_SET_MASTER, 0) == 0) {
            drm_master_held = 1;
            klog("SET_MASTER ok (early, attempt %d)", i + 1);
            break;
        }
        usleep(100 * 1000);
    }
    if (!drm_master_held)
        klog("SET_MASTER early retry gave up (another KMS owner kept master)");
    return NULL;
}

__attribute__((constructor)) static void beacon(void)
{
    char comm[32] = "?";
    (void)read_str_file("/proc/self/comm", comm, sizeof comm);
    struct stat st;
    int card = !stat("/dev/dri/card0", &st);
    vdi_load_us = mono_us();
    klog("VDI library loaded (kpad composer %s) pid=%d comm=%s card0=%d",
         VDI_BUILD, (int)getpid(), comm, card);
    int fd = open("/data/harmony-logs/composer-loaded", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) { if (write(fd, "loaded\n", 7) < 0) { } close(fd); }
    if (card) {
        ensure_card0();
        int cfd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (cfd >= 0) {
            drm_fd = cfd;
            pthread_t t;
            if (pthread_create(&t, NULL, master_retry, NULL) == 0)
                pthread_detach(t);
            else
                klog("early master retry thread failed");
        }
    }
}

static int ensure_card0(void)
{
    struct stat st;
    if (!stat("/dev/dri/card0", &st)) return 0;
    mkdir("/dev/dri", 0755);
    int f = open("/sys/class/drm/card0/dev", O_RDONLY | O_CLOEXEC);
    if (f < 0) return -1;
    char b[64] = {0};
    ssize_t n = read(f, b, sizeof b - 1);
    close(f);
    if (n <= 0) return -1;
    unsigned maj, min;
    if (sscanf(b, "%u:%u", &maj, &min) != 2) return -1;
    return mknod("/dev/dri/card0", S_IFCHR | 0666, makedev(maj, min));
}


/* Find the LCD backlight sysfs node and remember its range.  The reference
 * OLED board uses /sys/class/backlight/panel0-backlight and the DRM connector
 * "brightness" property.  The K Pad DUT has an empty /sys/class/backlight
 * (drm-probe.log: "entries=0") and only /sys/class/leds/lcd-backlight, so the
 * leds node is the primary path; the backlight paths stay as fallbacks. */
static int bl_try(const char *kind, const char *name)
{
    char path[256];
    snprintf(path, sizeof path, "/sys/class/%s/%s/brightness", kind, name);
    if (access(path, F_OK)) return 0;
    snprintf(path, sizeof path, "/sys/class/%s/%s/max_brightness", kind, name);
    if (access(path, F_OK)) return 0;
    snprintf(bl_dir, sizeof bl_dir, "/sys/class/%s/%s", kind, name);
    return 1;
}

static void backlight_probe(void)
{
    if (bl_ready) return;
    bl_ready = 1;
    static const char *const cands[][2] = {
        { "leds", "lcd-backlight" },            /* K Pad DUT (measured) */
        { "leds", "lcd_backlight0" },
        { "backlight", "lcd-backlight" },       /* other LCD donor boards */
        { "backlight", "panel0-backlight" },    /* OnePlus 13 (oled) */
        { "backlight", "panel1-backlight" },
        { "backlight", "backlight" },           /* donor init chown path */
    };
    for (unsigned i = 0; i < sizeof cands / sizeof cands[0]; i++)
        if (bl_try(cands[i][0], cands[i][1])) break;
    if (!bl_dir[0]) {
        static const char *const kinds[] = { "leds", "backlight" };
        for (unsigned k = 0; k < 2 && !bl_dir[0]; k++) {
            char base[128];
            snprintf(base, sizeof base, "/sys/class/%s", kinds[k]);
            DIR *d = opendir(base);
            if (!d) continue;
            struct dirent *e;
            while ((e = readdir(d)) != NULL && !bl_dir[0]) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                if (!strcmp(kinds[k], "leds") && !strstr(e->d_name, "lcd") &&
                    !strstr(e->d_name, "backlight"))
                    continue;
                (void)bl_try(kinds[k], e->d_name);
            }
            closedir(d);
        }
    }
    if (!bl_dir[0]) {
        klog("backlight: no sysfs node; SetDisplayBacklight will only record the level");
        return;
    }
    char path[280];
    snprintf(path, sizeof path, "%s/max_brightness", bl_dir);
    long mx = read_long_file(path, 0);
    if (mx > 0 && mx <= 0x7fffffff) bl_max = (uint32_t)mx;
    snprintf(path, sizeof path, "%s/brightness", bl_dir);
    long cur = read_long_file(path, -1);
    long lmax = read_long_file("/system/etc/harmony-dsu/backlight-logical-max", 0);
    if (lmax > 0 && lmax <= 0x7fffffff) bl_logical_max = (uint32_t)lmax;
    if (bl_max && cur >= 0) {
        uint32_t physical = (uint32_t)cur > bl_max ? bl_max : (uint32_t)cur;
        backlight = scale_u32(physical, bl_max, bl_logical_max);
    }
    klog("backlight: node=%s max=%u cur=%ld logical_max=%u logical=%u",
         bl_dir, bl_max, cur, bl_logical_max, backlight);
}

static int gem_close(uint32_t h)
{
    struct drm_gem_close gc;
    memset(&gc, 0, sizeof gc);
    gc.handle = h;
    return ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
}

static const char *conn_type_name(uint32_t type)
{
    switch (type) {
    case 7: return "LVDS";
    case 10: return "DP";
    case 11: return "HDMI-A";
    case 12: return "HDMI-B";
    case 14: return "eDP";
    case 15: return "Virtual";
    case 16: return "DSI";
    case 17: return "DPI";
    case 18: return "Writeback";
    default: return "Other";
    }
}

/* Internal panel first, like the OnePlus 13 reference (it requires DSI). */
static int conn_rank(uint32_t type)
{
    switch (type) {
    case 16: return 0;      /* DSI */
    case 14: return 1;      /* eDP */
    case 7:  return 2;      /* LVDS */
    case 10: return 3;      /* DP */
    case 11:
    case 12: return 4;      /* HDMI */
    default: return 8;
    }
}

static void log_modes(uint32_t id, const struct drm_mode_modeinfo *modes,
                      uint32_t n, int pref)
{
    for (uint32_t j = 0; j < n; j++)
        klog("conn=%u mode[%u] %s %ux%u@%u flags=0x%x type=0x%x%s", id, j,
             modes[j].name, modes[j].hdisplay, modes[j].vdisplay,
             modes[j].vrefresh, modes[j].flags, modes[j].type,
             (int)j == pref ? " preferred" : "");
}

/* Enumerate every connector once, pick the internal panel (DSI > eDP > LVDS >
 * anything else), prefer its PREFERRED-mode / 1880x3008, and resolve a CRTC
 * from the connector's encoder (possible_crtcs).  The old code blindly took
 * connector[0] with a mode and crtc[0]; with the K Pad's two connectors
 * (DP-1 disconnected, DSI-1 connected) that happened to work, but it would pick
 * an external DP connector if one were ever connected at boot. */
static int find_display(void)
{
    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
        klog("display: GETRESOURCES failed errno=%d", errno);
        return -1;
    }
    uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, 4);
    uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, 4);
    uint32_t *encs = calloc(res.count_encoders ? res.count_encoders : 1, 4);
    /* fb_id_ptr must be valid too: once splash/drm_console has left a
     * framebuffer behind, count_fbs is non-zero and the kernel copies the id
     * array even though this VDI never uses it (a NULL pointer gives EFAULT
     * and display discovery would fail exactly when the panel is already up). */
    uint32_t *fbs = calloc(res.count_fbs ? res.count_fbs : 1, 4);
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
    res.fb_id_ptr = (uint64_t)(uintptr_t)fbs;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
        klog("display: GETRESOURCES second call failed errno=%d", errno);
        free(crtcs); free(conns); free(encs); free(fbs);
        return -1;
    }
    if (!res.count_crtcs || !res.count_connectors) {
        free(crtcs); free(conns); free(encs); free(fbs);
        return -1;
    }
    klog("display: DRM resources crtcs=%u connectors=%u encoders=%u",
         res.count_crtcs, res.count_connectors, res.count_encoders);

    uint32_t best_conn = 0, best_type = 0;
    int best_score = 999, best_pref = -1;
    struct drm_mode_modeinfo best_mode;
    memset(&best_mode, 0, sizeof best_mode);

    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
            klog("conn id=%u GETCONNECTOR failed errno=%d", conns[i], errno);
            continue;
        }
        uint32_t nm = c.count_modes;
        struct drm_mode_modeinfo *modes = calloc(nm ? nm : 1, sizeof *modes);
        uint32_t *ce = calloc(c.count_encoders ? c.count_encoders : 1, 4);
        uint32_t *cp = calloc(c.count_props ? c.count_props : 1, 4);
        uint64_t *cv = calloc(c.count_props ? c.count_props : 1, 8);
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)ce;
        c.props_ptr = (uint64_t)(uintptr_t)cp;
        c.prop_values_ptr = (uint64_t)(uintptr_t)cv;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
            klog("conn id=%u second GETCONNECTOR failed errno=%d", conns[i], errno);
            free(modes); free(ce); free(cp); free(cv);
            continue;
        }
        klog("conn id=%u type=%s(%u) type_id=%u connection=%d modes=%u encoders=%u encoder_id=%u%s",
             c.connector_id, conn_type_name(c.connector_type), c.connector_type,
             c.connector_type_id, c.connection, c.count_modes, c.count_encoders,
             c.encoder_id, c.encoder_id ? "" : " (legacy, no bound encoder)");
        if (c.connection == 1 && c.count_modes) {
            int pref = -1;
            for (uint32_t j = 0; j < c.count_modes; j++)
                if (modes[j].type & DRM_MODE_TYPE_PREFERRED) { pref = (int)j; break; }
            if (pref < 0)
                for (uint32_t j = 0; j < c.count_modes; j++)
                    if (modes[j].hdisplay == 1880 && modes[j].vdisplay == 3008) {
                        pref = (int)j; break;
                    }
            if (pref < 0) {
                uint64_t area = 0;
                for (uint32_t j = 0; j < c.count_modes; j++) {
                    uint64_t a = (uint64_t)modes[j].hdisplay * modes[j].vdisplay;
                    if (a > area) { area = a; pref = (int)j; }
                }
            }
            if (pref < 0) pref = 0;
            int score = conn_rank(c.connector_type);
            log_modes(c.connector_id, modes, c.count_modes, pref);
            if (score < best_score) {
                best_score = score;
                best_conn = c.connector_id;
                best_type = c.connector_type;
                best_pref = pref;
                best_mode = modes[pref];
            }
        }
        free(modes); free(ce); free(cp); free(cv);
    }
    if (!best_conn) {
        klog("display: no connected connector with a mode");
        free(crtcs); free(conns); free(encs); free(fbs);
        return -1;
    }
    conn_id = best_conn;
    mode = best_mode;
    panel_w = mode.hdisplay;
    panel_h = mode.vdisplay;

    /* CRTC: use the encoder the kernel currently binds when it has one, else
     * the first CRTC allowed by the connector's encoders, else crtcs[0]. */
    uint32_t allowed = 0, bound = 0;
    {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conn_id;
        if (!ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
            uint32_t *ce = calloc(c.count_encoders ? c.count_encoders : 1, 4);
            c.encoders_ptr = (uint64_t)(uintptr_t)ce;
            /* Only the encoder array is wanted here: clear the other capacities
             * so the kernel never tries to fill a NULL modes/props pointer. */
            c.count_modes = 0;
            c.modes_ptr = 0;
            c.count_props = 0;
            c.props_ptr = 0;
            c.prop_values_ptr = 0;
            if (!ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
                for (uint32_t j = 0; j < c.count_encoders; j++) {
                    struct drm_mode_get_encoder e;
                    memset(&e, 0, sizeof e);
                    e.encoder_id = ce[j];
                    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETENCODER, &e)) {
                        klog("conn=%u encoder=%u GETENCODER failed errno=%d",
                             conn_id, ce[j], errno);
                        continue;
                    }
                    if (e.crtc_id) bound = e.crtc_id;
                    allowed |= e.possible_crtcs;
                    klog("conn=%u encoder=%u type=%u crtc=%u possible_crtcs=0x%x",
                         conn_id, e.encoder_id, e.encoder_type, e.crtc_id,
                         e.possible_crtcs);
                }
            }
            free(ce);
        }
    }
    crtc_id = crtcs[0];
    if (bound)
        for (uint32_t i = 0; i < res.count_crtcs; i++)
            if (crtcs[i] == bound) { crtc_id = bound; break; }
    if (!bound || crtc_id != bound)
        for (uint32_t i = 0; i < res.count_crtcs; i++)
            if (allowed & (1u << i)) { crtc_id = crtcs[i]; break; }

    free(crtcs); free(conns); free(encs); free(fbs);
    backlight_probe();
    klog("display conn=%u crtc=%u mode=%s %dx%d type=%s%s preferred=%d allowed_crtcs=0x%x",
         conn_id, crtc_id, mode.name, panel_w, panel_h, conn_type_name(best_type),
         best_score == 0 ? "(internal DSI)" : "", best_pref, allowed);
    {
        int mf = open("/metadata/gsi/dsu/composer_ready", O_CREAT | O_WRONLY | O_CLOEXEC, 0666);
        if (mf >= 0) close(mf);
    }
    return 0;
}

/* ---- b394: render at 1080p / 1.5K and upscale to the native panel --------
 * The panel/CRTC stays on its 1880x3008 mode; only the size reported to the
 * HDI (and therefore to DMS/RS and every app surface) is virtualised.  RS
 * then allocates and renders 1080x1728 client buffers, and this VDI scales
 * that frame to the native scanout buffer in software (dma-heap buffer,
 * dma-buf mmap; the direct-mmabuf path was proven by paramd's mmap selftest).
 * Mode selection (reboot to apply, same file read by PID1 for the density):
 *   /data/service/el1/public/kpad/display_mode  (override, preferred)
 *   /system/etc/kpad_display_mode               (image default: "1080p")
 * values: 1080p (default) | 1.5k (1440x2304) | native (1880x3008)
 * optional second word: bilinear (default nearest, sharpest edges).
 * PID1 also scales display_manager_config dpi so the logical vp size is the
 * same in all three modes (259 / 345 / 450). */
#define KPAD_MODE_FILE "/system/etc/kpad_display_mode"
#define KPAD_MODE_OVERRIDE "/data/service/el1/public/kpad/display_mode"
#define KPAD_DEFAULT_MODE "1080p"
struct kpad_dma_heap_req { uint64_t len; uint32_t fd; uint32_t fd_flags; uint64_t heap_flags; };
#define KPAD_DMA_HEAP_IOCTL _IOWR('H', 0x0, struct kpad_dma_heap_req)
typedef struct {
    int fd;
    uint8_t *map;
    int w, h, pitch, size, ok;
} kpad_scaler;
static int render_w, render_h;
static int scale_enabled, scale_bilinear, scale_fail_logged;
static char display_mode_name[16] = "native";
static char display_mode_src[96] = "panel";
static kpad_scaler g_scaler[2];
static int g_scaler_next;
static int g_scaler_tried;
static int g_scale_logs;

static void display_mode_probe(void)
{
    static int done;
    if (done) return;
    done = 1;
    render_w = panel_w;
    render_h = panel_h;
    char buf[128];
    buf[0] = 0;
    const char *src = "default";
    if (read_str_file(KPAD_MODE_OVERRIDE, buf, sizeof buf) == 0 && buf[0]) {
        src = KPAD_MODE_OVERRIDE;
    } else if (read_str_file(KPAD_MODE_FILE, buf, sizeof buf) == 0 && buf[0]) {
        src = KPAD_MODE_FILE;
    } else {
        snprintf(buf, sizeof buf, "%s", KPAD_DEFAULT_MODE);
    }
    snprintf(display_mode_src, sizeof display_mode_src, "%s", src);
    char *save = NULL;
    char *tok = strtok_r(buf, " \t\r\n", &save);
    for (char *q = tok; q && *q; q++) if (*q >= 'A' && *q <= 'Z') *q = (char)(*q - 'A' + 'a');
    int rw = panel_w, rh = panel_h;
    const char *name = "native";
    if (tok && (!strcmp(tok, "1080p") || !strcmp(tok, "1080") || !strcmp(tok, "fhd"))) {
        rw = 1080; rh = 1728; name = "1080p";
    } else if (tok && (!strcmp(tok, "1.5k") || !strcmp(tok, "15k") || !strcmp(tok, "1440") ||
                       !strcmp(tok, "qhd") || !strcmp(tok, "1.5k+") )) {
        rw = 1440; rh = 2304; name = "1.5k";
    } else if (tok && (!strcmp(tok, "native") || !strcmp(tok, "off") || !strcmp(tok, "1880"))) {
        rw = panel_w; rh = panel_h; name = "native";
    } else {
        /* Unknown or missing value keeps the b394 default (1080p). */
        rw = 1080; rh = 1728; name = "1080p";
    }
    for (char *t = strtok_r(NULL, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save)) {
        for (char *q = t; q && *q; q++) if (*q >= 'A' && *q <= 'Z') *q = (char)(*q - 'A' + 'a');
        if (!strcmp(t, "bilinear")) scale_bilinear = 1;
    }
    if (rw == panel_w && rh == panel_h) {
        render_w = panel_w; render_h = panel_h;
        scale_enabled = 0;
        snprintf(display_mode_name, sizeof display_mode_name, "native");
    } else if (panel_w == 1880 && panel_h == 3008) {
        render_w = rw; render_h = rh; scale_enabled = 1;
        snprintf(display_mode_name, sizeof display_mode_name, "%s", name);
    } else {
        /* Any other panel keeps the native geometry: never scale blindly. */
        render_w = panel_w; render_h = panel_h; scale_enabled = 0;
        snprintf(display_mode_name, sizeof display_mode_name, "native");
        klog("rendermode: panel %dx%d is not 1880x3008; staying native", panel_w, panel_h);
    }
    klog("rendermode: %s render=%dx%d panel=%dx%d scaler=%s source=%s",
         display_mode_name, render_w, render_h, panel_w, panel_h,
         scale_enabled ? (scale_bilinear ? "bilinear" : "nearest") : "none", display_mode_src);
}

/* b425: GetDisplayCapability / GetDisplaySupportedModes are answered by the
 * HDI host *before* the first InitDisplay/present, so render_w was still 0 and
 * the getters fell back to 1080x1728.  RS then built its screen at 1080x1728
 * (b424 render_service log: "GetScreenActiveMode: screen[0] pixel[1080 * 1728]"
 * while the composer scanned a 1880x3008 CRTC).  With the b394 1080p default
 * this was invisible (the 1080p buffer was upscaled); with b422's native
 * default the 1080x1728 client buffer was scanned out unscaled -> black screen.
 * The getters now probe the panel first, so the size they report is the size
 * the renderer allocates.  If the probe fails, the known K Pad panel geometry
 * is used instead of the 1080x1728 fallback (the DRM mode is 1880x3008). */
static void display_probe_from_query(void)
{
    if (drm_display_ok && panel_w > 0 && panel_h > 0 && render_w > 0) return;
    pthread_mutex_lock(&mtx);
    if (drm_fd < 0) (void)ensure_card0();
    if (drm_fd >= 0 && !drm_display_ok) {
        if (find_display() == 0) {
            drm_display_ok = 1;
            display_mode_probe();
            klog("display probe (query, b425): panel=%dx%d render=%dx%d mode=%s source=%s",
                 panel_w, panel_h, render_w, render_h, display_mode_name, display_mode_src);
        } else {
            klog("display probe (query, b425): find_display failed; panel stays %dx%d",
                 panel_w, panel_h);
        }
    }
    if (panel_w <= 0 || panel_h <= 0) {
        panel_w = 1880;
        panel_h = 3008;
        drm_display_ok = 1;
        klog("display probe (query, b425): no DRM panel yet; assuming the K Pad panel 1880x3008");
        display_mode_probe();
    } else if (render_w <= 0) {
        display_mode_probe();
    }
    pthread_mutex_unlock(&mtx);
}

static int scaler_heap_open(const char *heap, int len)
{
    int h = open(heap, O_RDONLY | O_CLOEXEC);
    if (h < 0) return -1;
    struct kpad_dma_heap_req req;
    memset(&req, 0, sizeof req);
    req.len = (uint64_t)len;
    req.fd_flags = (uint32_t)(O_RDWR | O_CLOEXEC);
    req.heap_flags = 0;             /* the Android 6.6 heap rejects 0x41 */
    int rc = ioctl(h, KPAD_DMA_HEAP_IOCTL, &req);
    int out = rc == 0 ? (int)req.fd : -1;
    close(h);
    return out;
}

static void scaler_init_locked(void)
{
    if (g_scaler_tried) return;
    g_scaler_tried = 1;
    int pitch = (panel_w * 4 + 63) & ~63;
    int size = pitch * panel_h;
    int len = (size + 4095) & ~4095;
    static const char *const heaps[] = {
        "/dev/system_heap2", "/dev/dma_heap/system_heap",
        "/dev/dma_heap/system", "/dev/system_heap",
    };
    for (int i = 0; i < 2; i++) {
        for (unsigned h = 0; h < sizeof heaps / sizeof heaps[0]; h++) {
            int fd = scaler_heap_open(heaps[h], len);
            if (fd < 0) continue;
            void *p = mmap(NULL, (size_t)len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p == MAP_FAILED) { close(fd); continue; }
            memset(p, 0, (size_t)len);
            g_scaler[i].fd = fd;
            g_scaler[i].map = (uint8_t *)p;
            g_scaler[i].w = panel_w;
            g_scaler[i].h = panel_h;
            g_scaler[i].pitch = pitch;
            g_scaler[i].size = size;
            g_scaler[i].ok = 1;
            klog("scale: buffer %d fd=%d %dx%d pitch=%d size=%d heap=%s",
                 i, fd, panel_w, panel_h, pitch, size, heaps[h]);
            break;
        }
    }
    if (!g_scaler[0].ok || !g_scaler[1].ok)
        klog("scale: dma-heap buffers unavailable (%d/%d); will scan the source directly",
             g_scaler[0].ok, g_scaler[1].ok);
}

static void scale_nearest(const uint8_t *src, int spitch, int sw, int sh,
                          uint8_t *dst, int dpitch, int dw, int dh, int *xmap)
{
    for (int x = 0; x < dw; x++) xmap[x] = (int)((int64_t)x * sw / dw);
    for (int y = 0; y < dh; y++) {
        int sy = (int)((int64_t)y * sh / dh);
        const uint8_t *srow = src + (size_t)sy * (size_t)spitch;
        uint8_t *drow = dst + (size_t)y * (size_t)dpitch;
        for (int x = 0; x < dw; x++) {
            const uint8_t *sp = srow + (size_t)xmap[x] * 4;
            uint8_t *dp = drow + (size_t)x * 4;
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
        }
    }
}

static void scale_bilinear_img(const uint8_t *src, int spitch, int sw, int sh,
                           uint8_t *dst, int dpitch, int dw, int dh,
                           int *x0s, int *x1s, int *fxs)
{
    for (int x = 0; x < dw; x++) {
        int64_t f = (int64_t)x * sw * 256 / dw;
        int y0 = (int)(f >> 8);
        if (y0 >= sw) y0 = sw - 1;
        x0s[x] = y0;
        x1s[x] = y0 + 1 < sw ? y0 + 1 : sw - 1;
        fxs[x] = (int)(f & 255);
    }
    for (int y = 0; y < dh; y++) {
        int64_t fy64 = (int64_t)y * sh * 256 / dh;
        int sy0 = (int)(fy64 >> 8);
        if (sy0 >= sh) sy0 = sh - 1;
        int sy1 = sy0 + 1 < sh ? sy0 + 1 : sh - 1;
        int fy = (int)(fy64 & 255);
        const uint8_t *r0 = src + (size_t)sy0 * (size_t)spitch;
        const uint8_t *r1 = src + (size_t)sy1 * (size_t)spitch;
        uint8_t *drow = dst + (size_t)y * (size_t)dpitch;
        for (int x = 0; x < dw; x++) {
            int fx = fxs[x];
            const uint8_t *a = r0 + (size_t)x0s[x] * 4;
            const uint8_t *b = r0 + (size_t)x1s[x] * 4;
            const uint8_t *c = r1 + (size_t)x0s[x] * 4;
            const uint8_t *d = r1 + (size_t)x1s[x] * 4;
            int w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy);
            int w01 = (256 - fx) * fy, w11 = fx * fy;
            uint8_t *dp = drow + (size_t)x * 4;
            for (int k = 0; k < 4; k++)
                dp[k] = (uint8_t)((a[k] * w00 + b[k] * w10 + c[k] * w01 + d[k] * w11) >> 16);
        }
    }
}

/* Scale `src` into the next dma-heap scanout buffer.  Returns 0 and fills
 * `out` (a scanout descriptor whose fd is the scaler dma-buf) on success. */
static int scaler_prepare_locked(const vdi_buffer *src, vdi_buffer *out)
{
    int bpp = 0;
    uint32_t fcc = fourcc_for(src->format, &bpp);
    if (!fcc || bpp != 4) {
        if (!scale_fail_logged) {
            scale_fail_logged = 1;
            klog("PRESENT scale: source format=%d bpp=%d is not 32-bit; scanning it directly",
                 src->format, bpp);
        }
        return -1;
    }
    if (src->width < 2 || src->height < 2) return -1;
    scaler_init_locked();
    if (!g_scaler[0].ok || !g_scaler[1].ok) return -1;
    int64_t need = (int64_t)src->pitch * (int64_t)src->rows;
    if (need <= 0 || need > (int64_t)src->size) return -1;
    int idx = g_scaler_next;
    g_scaler_next ^= 1;
    kpad_scaler *s = &g_scaler[idx];
    uint8_t *sm = mmap(NULL, (size_t)need, PROT_READ, MAP_SHARED, src->fd, 0);
    if (sm == MAP_FAILED) {
        if (!scale_fail_logged) { scale_fail_logged = 1; klog("PRESENT scale: mmap src failed errno=%d", errno); }
        return -1;
    }
    uint64_t st = 1; /* DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ */
    (void)ioctl(src->fd, 0x40086200UL, &st);
    long long t0 = mono_us();
    int *xmap = malloc((size_t)panel_w * sizeof(int) * 3);
    if (!xmap) { munmap(sm, (size_t)need); return -1; }
    if (scale_bilinear) {
        scale_bilinear_img(sm, src->pitch, src->width, src->rows,
                       s->map, s->pitch, panel_w, panel_h,
                       xmap, xmap + panel_w, xmap + panel_w * 2);
    } else {
        scale_nearest(sm, src->pitch, src->width, src->rows,
                      s->map, s->pitch, panel_w, panel_h, xmap);
    }
    free(xmap);
    uint64_t en = 6; /* DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE */
    (void)ioctl(s->fd, 0x40086200UL, &en);
    uint64_t se = 5; /* DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ */
    (void)ioctl(src->fd, 0x40086200UL, &se);
    munmap(sm, (size_t)need);
    if (g_scale_logs < 16) {
        g_scale_logs++;
        klog("PRESENT scale: src=%dx%d pitch=%d -> scan=%dx%d pitch=%d %s mode=%s took_us=%lld",
             src->width, src->rows, src->pitch, panel_w, panel_h, s->pitch,
             scale_bilinear ? "bilinear" : "nearest", display_mode_name,
             mono_us() - t0);
    }
    memset(out, 0, sizeof *out);
    out->fd = s->fd;
    out->acquire = -1;
    out->valid = 1;
    out->width = panel_w;
    out->height = panel_h;
    out->stride = s->pitch;
    out->pitch = s->pitch;
    out->rows = panel_h;
    out->size = s->size;
    out->format = src->format;
    out->clamped = 0;
    out->usage = 0;
    return 0;
}

/* Open card0 (if the constructor has not done it) and discover the display.
 * Caller holds mtx. */
static int ensure_drm_locked(void)
{
    if (drm_fd < 0) {
        ensure_card0();
        int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (fd < 0) { klog("open card0: %s", strerror(errno)); return FAIL; }
        drm_fd = fd;
    }
    if (!drm_display_ok) {
        if (find_display()) {
            klog("display discovery failed");
            close(drm_fd);
            drm_fd = -1;
            return FAIL;
        }
        drm_display_ok = 1;
        display_mode_probe();
    }
    if (!drm_master_held) {
        if (ioctl(drm_fd, DRM_IOCTL_SET_MASTER, 0)) {
            int e = errno;
            klog("SET_MASTER failed errno=%d (%s); waiting for the previous KMS owner to drop master",
                 e, strerror(e));
            return FAIL;
        }
        drm_master_held = 1;
        klog("SET_MASTER ok");
    }
    return OK;
}

/* Paint a test pattern straight through KMS. Diagnostic only: gated behind
 * KPAD_VDI_SELFTEST so a loaded VDI no longer flashes colour bars over the
 * renderer's first frames. */
static void kpad_selftest(void)
{
    struct drm_mode_create_dumb cd;
    struct drm_mode_map_dumb md;
    struct drm_mode_fb_cmd fb;
    struct drm_mode_crtc sc;
    uint32_t *pix;
    int fd;

    klog("selftest: start");
    if (ensure_card0()) { klog("selftest: no card0 (%d)", errno); return; }
    fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { klog("selftest: open card0 failed %d", errno); return; }
    drm_fd = fd;
    if (find_display()) { klog("selftest: no display (%d)", errno); close(fd); drm_fd = -1; return; }

    memset(&cd, 0, sizeof cd);
    cd.width = (uint32_t)panel_w;
    cd.height = (uint32_t)panel_h;
    cd.bpp = 32;
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) {
        klog("selftest: create dumb failed %d", errno);
        close(fd); drm_fd = -1; return;
    }
    memset(&md, 0, sizeof md);
    md.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
        klog("selftest: map dumb failed %d", errno);
        close(fd); drm_fd = -1; return;
    }
    pix = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)md.offset);
    if (pix == MAP_FAILED) {
        klog("selftest: mmap failed %d", errno);
        close(fd); drm_fd = -1; return;
    }
    /* colour bars, so a wrong stride or format is obvious on screen */
    for (int y = 0; y < panel_h; y++) {
        for (int x = 0; x < panel_w; x++) {
            int band = (x * 8) / panel_w;
            uint32_t c;
            switch (band) {
            case 0: c = 0xffff0000; break;
            case 1: c = 0xff00ff00; break;
            case 2: c = 0xff0000ff; break;
            case 3: c = 0xffffff00; break;
            case 4: c = 0xffff00ff; break;
            case 5: c = 0xff00ffff; break;
            case 6: c = 0xffffffff; break;
            default: c = 0xff101010; break;
            }
            pix[y * (int)(cd.pitch / 4) + x] = c;
        }
    }
    memset(&fb, 0, sizeof fb);
    fb.width = cd.width;
    fb.height = cd.height;
    fb.pitch = cd.pitch;
    fb.bpp = 32;
    fb.depth = 24;
    fb.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb)) {
        klog("selftest: ADDFB failed %d", errno);
        munmap(pix, cd.size); close(fd); drm_fd = -1; return;
    }
    memset(&sc, 0, sizeof sc);
    sc.crtc_id = crtc_id;
    sc.fb_id = fb.fb_id;
    sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn_id;
    sc.count_connectors = 1;
    sc.mode_valid = 1;
    memcpy(&sc.mode, &mode, sizeof mode);
    if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &sc)) {
        klog("selftest: SETCRTC failed %d", errno);
    } else {
        klog("selftest: SETCRTC ok, colour bars on screen (fb %u %ux%u pitch %u)",
             fb.fb_id, cd.width, cd.height, cd.pitch);
    }
    cur_fb = fb.fb_id;
    cur_gem = cd.handle;
}

__attribute__((constructor)) static void kpad_selftest_entry(void)
{
    if (getenv("KPAD_VDI_SELFTEST")) kpad_selftest();
}

/* Map an OHOS PixelFormat to a DRM format. The donor VDI uses these exact
 * conversions (including the alpha formats); never hardcode XRGB8888. */
static uint32_t fourcc_for(int32_t fmt, int *bpp)
{
    switch (fmt) {
    case PIXEL_FMT_RGB_565:   if (bpp) *bpp = 2; return DRM_FORMAT_RGB565;
    case PIXEL_FMT_RGBX_8888: if (bpp) *bpp = 4; return DRM_FORMAT_XBGR8888;
    case PIXEL_FMT_RGBA_8888: if (bpp) *bpp = 4; return DRM_FORMAT_ABGR8888;
    case PIXEL_FMT_BGRX_8888: if (bpp) *bpp = 4; return DRM_FORMAT_XRGB8888;
    case PIXEL_FMT_BGRA_8888: if (bpp) *bpp = 4; return DRM_FORMAT_ARGB8888;
    default: return 0;
    }
}

/* Opaque equivalent used only if ADDFB2 rejects the alpha format. */
static uint32_t opaque_fourcc_for(int32_t fmt)
{
    switch (fmt) {
    case PIXEL_FMT_RGBX_8888:
    case PIXEL_FMT_RGBA_8888: return DRM_FORMAT_XBGR8888;
    case PIXEL_FMT_BGRX_8888:
    case PIXEL_FMT_BGRA_8888: return DRM_FORMAT_XRGB8888;
    default: return 0;
    }
}

/* Wait for an acquire fence. Returns OK if signaled, FAIL on timeout/error. */
static int wait_fence(int fd)
{
    if (fd < 0) return OK;
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    int r;
    do { r = poll(&p, 1, 1000); } while (r < 0 && errno == EINTR);
    if (r <= 0) return FAIL;
    return (p.revents & (POLLIN | POLLERR | POLLHUP)) ? OK : FAIL;
}

static void buf_clear(vdi_buffer *b)
{
    if (b->fd >= 0) close(b->fd);
    if (b->acquire >= 0) close(b->acquire);
    b->fd = -1; b->acquire = -1;
    b->valid = 0;
    b->width = b->height = b->stride = b->size = b->format = 0;
    b->pitch = b->rows = b->clamped = 0;
    b->usage = 0;
}

/* ---- b386/b392: first-frame dump and pixel analysis -----------------------
 * The renderer's software EGL stack writes the full UI into the composer's
 * client buffer.  When the screen only shows a black frame plus a coloured
 * bar it is impossible to tell "the UI really is like that" from "the buffer
 * metadata / layout is wrong" using the photo alone.  Map the dma-buf that was
 * actually scanned out and write it as P6 PPM (the real scanout pitch, width
 * pixels per row, rows full rows) plus a 1/5 preview for the small /metadata
 * mirror.  The same pass records exact colour, bbox and column statistics; a
 * small non-black region (for example the yellow bar) is also written at full
 * resolution when it fits the mirror budget.  Everything is diagnostic only
 * and never changes the scanout geometry.  The display stays portrait
 * 1880x3008; no rotation is applied.
 *
 * b392: b386 dumped only the first 3 present frames and all 3 were black, so
 * it could not tell "the scanned-out buffer alternates black/good" from "RS
 * had not drawn yet".  Every present now gets a cheap 64x64 content sample
 * (signature + sampled non-black) that is printed in the PRESENT log, the
 * first FRAME_SCAN_MAX presents get the full scan/stats, and any later present
 * whose sampled content changed gets another full scan.  Full-size PPM writes
 * are capped (FRAME_FULL_PPM_MAX) to bound the /data I/O; the small preview,
 * the detail crop and the stats are written for every scan. */
#define FRAME_LOG_DIR "/data/harmony-logs"
#define FRAME_SCAN_MAX 16            /* first 16 presents always get a full scan */
#define FRAME_CHANGE_SCAN_MAX 16     /* extra scans when the sampled content changed */
#define FRAME_SCAN_TOTAL (FRAME_SCAN_MAX + FRAME_CHANGE_SCAN_MAX)
#define FRAME_FULL_PPM_MAX 6         /* full-size PPM writes per process */
#define FRAME_SIG_GRID 64            /* signature sample grid (64x64 points) */
#define FRAME_SMALL_STEP 5
#define FRAME_DETAIL_CAP (300 * 1024)

struct frame_top { uint32_t c; uint64_t n; };

/* Cheap 64x64 sample of a presented frame.  `sig` detects content changes
 * without scanning 5.6 M pixels; sampled nonblack/total tells at a glance
 * whether this present is black (alternating black/good buffers, fallback to a
 * black layer, ...).  Feeds the PRESENT log and the dump decision. */
struct frame_sample { uint64_t sig; int nonblack; int total; int ok; };

static int32_t frame_rgb(int32_t fmt, const uint8_t *p, uint8_t out[3])
{
    switch (fmt) {
    case PIXEL_FMT_RGBA_8888:
    case PIXEL_FMT_RGBX_8888:
        out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
        return 0;
    case PIXEL_FMT_BGRA_8888:
    case PIXEL_FMT_BGRX_8888:
        out[0] = p[2]; out[1] = p[1]; out[2] = p[0];
        return 0;
    case PIXEL_FMT_RGB_565: {
        uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        out[0] = (uint8_t)(((v >> 11) & 0x1f) * 255 / 31);
        out[1] = (uint8_t)(((v >> 5) & 0x3f) * 255 / 63);
        out[2] = (uint8_t)((v & 0x1f) * 255 / 31);
        return 0;
    }
    default:
        return -1;
    }
}

/* Sample b->width x b->rows on a FRAME_SIG_GRID x FRAME_SIG_GRID lattice. */
static struct frame_sample frame_sample_buf(const vdi_buffer *b, int bpp,
                                            const uint8_t *map, int w, int h)
{
    struct frame_sample s = { 0, 0, 0, 0 };
    if (!map || w <= 0 || h <= 0 || bpp <= 0) return s;
    int sx = w > FRAME_SIG_GRID ? w / FRAME_SIG_GRID : 1;
    int sy = h > FRAME_SIG_GRID ? h / FRAME_SIG_GRID : 1;
    uint64_t v = 1469598103934665603ULL;
    for (int y = 0; y < h; y += sy) {
        const uint8_t *src = map + (size_t)y * (size_t)b->pitch;
        for (int x = 0; x < w; x += sx) {
            uint8_t rgb[3];
            if (frame_rgb(b->format, src + (size_t)x * (size_t)bpp, rgb) != 0)
                rgb[0] = rgb[1] = rgb[2] = 0;
            /* Same mix for all formats so a path-sensitive signature is
             * comparable across frames (the format is fixed per geometry). */
            v ^= (uint64_t)rgb[0]; v *= 1099511628211ULL;
            v ^= (uint64_t)rgb[1]; v *= 1099511628211ULL;
            v ^= (uint64_t)rgb[2]; v *= 1099511628211ULL;
            s.total++;
            if (rgb[0] || rgb[1] || rgb[2]) s.nonblack++;
        }
    }
    s.sig = v;
    s.ok = 1;
    return s;
}

static void frame_stats_line(char *buf, size_t cap, int n, uint64_t black,
                             uint64_t nearblack, uint64_t nonblack, int minx,
                             int miny, int maxx, int maxy, const struct frame_top *top,
                             int ntop, int rows, const uint32_t *cols, int width)
{
    int off = snprintf(buf, cap,
        "FRAME %d: black=%llu nearblack=%llu nonblack=%llu bbox=%d,%d..%d,%d top=",
        n, (unsigned long long)black, (unsigned long long)nearblack,
        (unsigned long long)nonblack, minx, miny, maxx, maxy);
    for (int i = 0; i < ntop && off < (int)cap - 24; i++)
        off += snprintf(buf + off, cap - (size_t)off, "%s%06x:%llu",
                        i ? "," : "", top[i].c, (unsigned long long)top[i].n);
    /* Vertical bars: columns in which more than half of the rows are non-black. */
    int runs = 0;
    for (int x = 0; x < width && runs < 6 && off < (int)cap - 40; ) {
        if (cols[x] * 2 <= (uint32_t)rows) { x++; continue; }
        int x0 = x;
        while (x < width && cols[x] * 2 > (uint32_t)rows) x++;
        uint32_t peak = 0;
        for (int k = x0; k < x; k++) if (cols[k] > peak) peak = cols[k];
        off += snprintf(buf + off, cap - (size_t)off, "%scols=%d-%d:%u",
                        runs ? "," : " bars ", x0, x - 1, peak);
        runs++;
    }
    if (off < (int)cap - 2) snprintf(buf + off, cap - (size_t)off, "\n");
}

static void frame_stats_file(int n, const char *text)
{
    (void)n;
    /* b394: also append straight into the /metadata mirror the device_info
     * collection reads.  b393's mirror was 3953 bytes of NUL even though the
     * stats strings were produced (kmsg has them), so paramd's whole-file
     * replace is no longer the only copy.  The first line of each scan also
     * names these paths. */
    static const char *const paths[] = {
        FRAME_LOG_DIR "/composer-frames.txt",
        "/metadata/gsi/dsu/logs/composer-frames.txt",
        "/metadata/gsi/dsu/composer-frames.txt",
    };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        FILE *f = fopen(paths[i], "a");
        if (!f) continue;
        fputs(text, f);
        fclose(f);
    }
}

/* b->pitch and b->rows are the exact geometry ADDFB2 just scanned out.
 * `out` always receives the cheap content sample (also when no full scan is
 * done) so present_locked() can put it in the PRESENT log. */
static void frame_dump(const vdi_buffer *b, uint32_t fb, const char *who,
                       struct frame_sample *out)
{
    static int dumped;
    static uint64_t last_sig;
    static int have_sig;
    static int full_dumped;
    struct frame_sample none = { 0, 0, 0, 0 };
    if (out) *out = none;
    if (!b || b->fd < 0 || b->width <= 0 || b->rows <= 0 || b->pitch <= 0) return;
    int bpp = 0;
    uint32_t fourcc = fourcc_for(b->format, &bpp);
    if (!fourcc) return;

    int64_t need = (int64_t)b->pitch * (int64_t)b->rows;
    if (need <= 0 || need > (int64_t)b->size) {
        klog("FRAME: skip: geometry %dx%d pitch=%d rows=%d need=%lld size=%d",
             b->width, b->rows, b->pitch, b->rows, (long long)need, b->size);
        return;
    }
    int64_t fstat_len = need;
    {
        struct stat st;
        if (fstat(b->fd, &st) == 0 && st.st_size > 0)
            fstat_len = (int64_t)st.st_size;
    }
    if (need > fstat_len) {
        klog("FRAME: skip: need=%lld > dma-buf size=%lld", (long long)need, (long long)fstat_len);
        return;
    }

    uint8_t *map = mmap(NULL, (size_t)need, PROT_READ, MAP_SHARED, b->fd, 0);
    if (map == MAP_FAILED)
        map = mmap(NULL, (size_t)need, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
    if (map == MAP_FAILED) {
        klog("FRAME: mmap fd=%d len=%lld failed errno=%d", b->fd, (long long)need, errno);
        return;
    }
    /* Optional cache sync (DMA_BUF_IOCTL_SYNC = _IOW('b', 0, __u64)); the MTK
     * system heap is normally cache-coherent, so a failure is ignored. */
    uint64_t sync = 1; /* DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ */
    (void)ioctl(b->fd, 0x40086200UL, &sync);

    int w = b->width, h = b->rows;
    struct frame_sample sm = frame_sample_buf(b, bpp, map, w, h);
    if (out) *out = sm;

    /* b392: scan the first 16 presents (all of them, even if identical), then
     * only frames whose sampled content changed.  Bounded by FRAME_SCAN_TOTAL
     * so a persistent black/good alternation cannot scan forever. */
    int scan = (dumped < FRAME_SCAN_MAX) ||
               (have_sig && sm.ok && sm.sig != last_sig && dumped < FRAME_SCAN_TOTAL);
    if (!scan) {
        uint64_t esync = 5; /* DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ */
        (void)ioctl(b->fd, 0x40086200UL, &esync);
        munmap(map, (size_t)need);
        return;
    }

    int n = ++dumped;
    last_sig = sm.sig;
    have_sig = 1;
    /* Old frame files from the previous process (or a previous scan budget):
     * unlink the whole b392 name range, not just the b386 1..3 set. */
    if (n == 1) {
        char pth[256];
        for (int i = 1; i <= FRAME_SCAN_TOTAL; i++) {
            snprintf(pth, sizeof pth, "%s/composer-frame-%d.ppm", FRAME_LOG_DIR, i);
            (void)unlink(pth);
            snprintf(pth, sizeof pth, "%s/composer-frame-%d-small.ppm", FRAME_LOG_DIR, i);
            (void)unlink(pth);
            snprintf(pth, sizeof pth, "%s/composer-frame-%d-detail.ppm", FRAME_LOG_DIR, i);
            (void)unlink(pth);
        }
        snprintf(pth, sizeof pth, "%s/composer-frames.txt", FRAME_LOG_DIR);
        (void)unlink(pth);
        (void)unlink("/metadata/gsi/dsu/logs/composer-frames.txt");
        (void)unlink("/metadata/gsi/dsu/composer-frames.txt");
    }

    int sw = (w + FRAME_SMALL_STEP - 1) / FRAME_SMALL_STEP;
    int sh = (h + FRAME_SMALL_STEP - 1) / FRAME_SMALL_STEP;
    uint8_t *row = malloc((size_t)w * 3);
    uint8_t *srow = malloc((size_t)sw * 3);
    uint32_t *cols = calloc((size_t)w, sizeof(uint32_t));
    if (!row || !srow || !cols) {
        klog("FRAME: malloc failed");
        free(row); free(srow); free(cols);
        munmap(map, (size_t)need);
        return;
    }

    /* Full-size PPM: the first three scans (b386 compatibility) and at most
     * FRAME_FULL_PPM_MAX content-change scans; the small preview and the
     * detail crop are written for every scan. */
    int want_full = (n <= 3) || (n > FRAME_SCAN_MAX && full_dumped < FRAME_FULL_PPM_MAX);
    if (want_full) full_dumped++;
    char full[256], small[256], fulltmp[260], smalltmp[260];
    snprintf(full, sizeof full, "%s/composer-frame-%d.ppm", FRAME_LOG_DIR, n);
    snprintf(small, sizeof small, "%s/composer-frame-%d-small.ppm", FRAME_LOG_DIR, n);
    snprintf(fulltmp, sizeof fulltmp, "%s.tmp", full);
    snprintf(smalltmp, sizeof smalltmp, "%s.tmp", small);
    FILE *ff = want_full ? fopen(fulltmp, "wb") : NULL;
    FILE *sf = fopen(smalltmp, "wb");
    if (ff) fprintf(ff, "P6\n%d %d\n255\n", w, h);
    if (sf) fprintf(sf, "P6\n%d %d\n255\n", sw, sh);

    long long t_scan0 = mono_us();
    uint64_t black = 0, nearblack = 0, nonblack = 0;
    uint64_t yellow = 0;
    uint64_t third_n[3] = {0, 0, 0}, third_x[3] = {0, 0, 0};
    int third_minx[3] = {w, w, w}, third_maxx[3] = {-1, -1, -1};
    int yminx = w, ymaxx = -1, yminy = h, ymaxy = -1;
    int minx = w, maxx = -1, miny = h, maxy = -1;
    struct frame_top top[8];
    int ntop = 0;

    for (int y = 0; y < h; y++) {
        const uint8_t *src = map + (size_t)y * (size_t)b->pitch;
        uint8_t *sout = srow;
        for (int x = 0; x < w; x++) {
            uint8_t rgb[3];
            if (frame_rgb(b->format, src + (size_t)x * (size_t)bpp, rgb) != 0)
                rgb[0] = rgb[1] = rgb[2] = 0;
            row[3 * x + 0] = rgb[0];
            row[3 * x + 1] = rgb[1];
            row[3 * x + 2] = rgb[2];
            if (x % FRAME_SMALL_STEP == 0) {
                *sout++ = rgb[0]; *sout++ = rgb[1]; *sout++ = rgb[2];
            }
            uint32_t c = ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2];
            if (c == 0) black++;
            else {
                nonblack++;
                cols[x]++;
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
            }
            if (rgb[0] <= 8 && rgb[1] <= 8 && rgb[2] <= 8) nearblack++;
            if (rgb[0] >= 180 && rgb[1] >= 180 && rgb[2] <= 80) {
                int t = (int)((int64_t)y * 3 / h); if (t > 2) t = 2;
                yellow++;
                third_n[t]++; third_x[t] += (uint64_t)x;
                if (x < third_minx[t]) third_minx[t] = x;
                if (x > third_maxx[t]) third_maxx[t] = x;
                if (x < yminx) yminx = x;
                if (x > ymaxx) ymaxx = x;
                if (y < yminy) yminy = y;
                if (y > ymaxy) ymaxy = y;
            }
            int found = 0;
            for (int i = 0; i < ntop; i++) {
                if (top[i].c == c) { top[i].n++; found = 1; break; }
            }
            if (!found) {
                if (ntop < 8) { top[ntop].c = c; top[ntop].n = 1; ntop++; }
            }
        }
        if (ff) fwrite(row, 1, (size_t)w * 3, ff);
        if (sf && y % FRAME_SMALL_STEP == 0)
            fwrite(srow, 1, (size_t)sw * 3, sf);
    }
    if (ff) fclose(ff);
    if (sf) fclose(sf);
    if (ff) rename(fulltmp, full);
    if (sf) {
        rename(smalltmp, small);
        /* b394: keep the most recent preview under a stable name so a single
         * mirrored file always shows the newest presented frame (the b393
         * black+square frame was #9 and its detail was not mirrored). */
        char last[256];
        snprintf(last, sizeof last, "%s/composer-frame-last-small.ppm", FRAME_LOG_DIR);
        (void)unlink(last);
        (void)link(small, last);
    }

    /* Full-resolution detail of the yellow mask, else of the non-black bbox,
     * only when it fits the small mirror budget. */
    int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
    int have_detail = 0;
    if (yellow > 0 && ymaxx >= yminx) {
        dx0 = yminx - 8; dy0 = yminy - 8; dx1 = ymaxx + 8; dy1 = ymaxy + 8;
        have_detail = 1;
    } else if (nonblack > 0 && maxx >= minx) {
        dx0 = minx - 8; dy0 = miny - 8; dx1 = maxx + 8; dy1 = maxy + 8;
        have_detail = 1;
    }
    if (have_detail) {
        if (dx0 < 0) dx0 = 0;
        if (dy0 < 0) dy0 = 0;
        if (dx1 >= w) dx1 = w - 1;
        if (dy1 >= h) dy1 = h - 1;
        int cw = dx1 - dx0 + 1, ch = dy1 - dy0 + 1;
        int64_t detail_bytes = (int64_t)cw * ch * 3;
        if (cw > 0 && ch > 0 && detail_bytes <= FRAME_DETAIL_CAP) {
            char detail[256], detailtmp[260];
            snprintf(detail, sizeof detail, "%s/composer-frame-%d-detail.ppm", FRAME_LOG_DIR, n);
            snprintf(detailtmp, sizeof detailtmp, "%s.tmp", detail);
            FILE *df = fopen(detailtmp, "wb");
            if (df) {
                fprintf(df, "P6\n%d %d\n255\n", cw, ch);
                uint8_t *drow = malloc((size_t)cw * 3);
                if (drow) {
                    for (int y = dy0; y <= dy1; y++) {
                        const uint8_t *src = map + (size_t)y * (size_t)b->pitch;
                        for (int x = 0; x < cw; x++) {
                            uint8_t rgb[3];
                            if (frame_rgb(b->format, src + (size_t)(dx0 + x) * (size_t)bpp, rgb) != 0)
                                rgb[0] = rgb[1] = rgb[2] = 0;
                            drow[3 * x + 0] = rgb[0];
                            drow[3 * x + 1] = rgb[1];
                            drow[3 * x + 2] = rgb[2];
                        }
                        fwrite(drow, 1, (size_t)cw * 3, df);
                    }
                    klog("FRAME %d: detail %d,%d..%d,%d (%dx%d, %lld bytes)%s", n, dx0, dy0,
                         dx1, dy1, cw, ch, (long long)detail_bytes,
                         yellow > 0 ? " yellow" : " nonblack");
                    free(drow);
                }
                fclose(df);
                rename(detailtmp, detail);
                char lastd[256];
                snprintf(lastd, sizeof lastd, "%s/composer-frame-last-detail.ppm", FRAME_LOG_DIR);
                (void)unlink(lastd);
                (void)link(detail, lastd);
            }
        }
    }

    sync = 5; /* DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ */
    (void)ioctl(b->fd, 0x40086200UL, &sync);
    munmap(map, (size_t)need);

    char line[512];
    snprintf(line, sizeof line,
             "FRAME %d: %dx%d pitch=%d rows=%d fmt=%d who=%s fb=%u sig=%016llx snb=%d/%d "
             "files=%s scan=%s took_us=%lld\n",
             n, w, h, b->pitch, h, b->format, who, fb,
             (unsigned long long)sm.sig, sm.nonblack, sm.total,
             want_full ? "full+small" : "small",
             n <= FRAME_SCAN_MAX ? "first16" : "change", mono_us() - t_scan0);
    klog("%s", line);
    frame_stats_file(n, line);
    frame_stats_line(line, sizeof line, n, black, nearblack, nonblack, minx, miny,
                     maxx, maxy, top, ntop, h, cols, w);
    /* klog's buffer is 400 bytes; emit the stats in two halves if long. */
    klog("%.380s", line);
    frame_stats_file(n, line);
    if (yellow > 0) {
        int x0 = third_n[0] ? (int)(third_x[0] / third_n[0]) : -1;
        int x1 = third_n[1] ? (int)(third_x[1] / third_n[1]) : -1;
        int x2 = third_n[2] ? (int)(third_x[2] / third_n[2]) : -1;
        snprintf(line, sizeof line,
                 "FRAME %d: yellow=%llu bbox=%d,%d..%d,%d x3=%d,%d,%d xruns=%d-%d,%d-%d,%d-%d\n",
                 n, (unsigned long long)yellow, yminx, yminy, ymaxx, ymaxy,
                 x0, x1, x2, third_minx[0], third_maxx[0], third_minx[1],
                 third_maxx[1], third_minx[2], third_maxx[2]);
        klog("%.380s", line);
        frame_stats_file(n, line);
    }

    free(row);
    free(srow);
    free(cols);
}

/* Record a received BufferHandle. Duplicates the dma-buf fd, takes ownership of
 * the acquire fence (no dup), and validates geometry/stride/size/format.
 *
 * b384 evidence: the donor BufferHandle carried w=1880 h=3008 stride=7680 but
 * size=22908928, while allocator_host's heap trace showed the real dma-buf
 * allocation length is 22908928 = 7616*3008.  The stride field over-reports
 * the row pitch by 64 bytes (64-pixel/256-byte alignment instead of the
 * allocation's 16-pixel/64-byte alignment).  Trusting stride*height would
 * either reject every frame (the b384 state) or, if simply allowed, make
 * ADDFB2 read past the end of the allocation.  Derive the effective pitch from
 * the real dma-buf length when stride*height does not fit, and keep the full
 * height only when the derived pitch is sane.  Only if no full-height pitch
 * works do we clamp the displayed rows (which legacy SETCRTC may reject,
 * because the fb must cover the mode). */
static int buf_set(vdi_buffer *b, const void *opaque, int32_t fence, const char *tag)
{
    if (!opaque) {
        buf_clear(b);
        if (fence >= 0) close(fence);
        return OK;
    }

    abi_buffer_handle in;
    memcpy(&in, opaque, sizeof in);

    long long fsize = -1;
    if (in.fd >= 0) {
        struct stat st;
        if (fstat(in.fd, &st) == 0) fsize = (long long)st.st_size;
    }

    struct kbuf_log_state *lg = (tag && tag[0] == 'c') ? &kbuf_client : &kbuf_layer;
    int geom_changed = (lg->width != in.width || lg->height != in.height ||
                        lg->stride != in.stride || lg->size != in.size ||
                        lg->format != in.format || lg->usage != in.usage);
    if (lg->n < 8 || geom_changed || (lg->n % 512) == 0) {
        long long pitch_by_rows = in.height > 0 ? (long long)in.size / in.height : 0;
        long long need = (long long)in.stride * (long long)in.height;
        klog("KBUF %s fd=%d w=%d h=%d stride=%d size=%d fmt=%d usage=%x fstat=%lld pitch=size/h=%lld need=stride*h=%lld size%%stride=%lld",
             tag, in.fd, in.width, in.height, in.stride, in.size, in.format,
             (unsigned)(in.usage & 0xffffffffu), fsize, pitch_by_rows, need,
             in.stride > 0 ? (long long)in.size % (long long)in.stride : 0LL);
        if (lg->rawn == 0 || geom_changed) {
            int32_t w[14];
            memcpy(w, opaque, sizeof w);
            klog("RAW14 %s: %d %d %d %d %d %d %d %d %d %d %d %d %d %d", tag,
                 w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
                 w[8], w[9], w[10], w[11], w[12], w[13]);
            ++lg->rawn;
        }
        lg->width = in.width;
        lg->height = in.height;
        lg->stride = in.stride;
        lg->size = in.size;
        lg->format = in.format;
        lg->usage = in.usage;
    }
    ++lg->n;

    if (in.fd < 0) {
        klog("%s: invalid BufferHandle fd=%d", tag, in.fd);
        return PARAM_ERR;
    }
    if (in.width <= 0 || in.height <= 0 || in.stride <= 0 || in.size <= 0) {
        klog("%s: invalid geometry w=%d h=%d stride=%d size=%d", tag,
             in.width, in.height, in.stride, in.size);
        return PARAM_ERR;
    }
    if (in.width > 16384 || in.height > 16384 || in.stride > (1 << 20)) {
        klog("%s: geometry out of range w=%d h=%d stride=%d", tag,
             in.width, in.height, in.stride);
        return PARAM_ERR;
    }
    int bpp = 0;
    uint32_t fourcc = fourcc_for(in.format, &bpp);
    if (!fourcc) {
        klog("%s: unsupported format=%d", tag, in.format);
        return PARAM_ERR;
    }
    if (in.stride < in.width * bpp) {
        klog("%s: bad stride=%d for width=%d bpp=%d", tag, in.stride, in.width, bpp);
        return PARAM_ERR;
    }

    int64_t avail = in.size;
    if (fsize > 0 && fsize < avail) {
        /* The dma-buf length is authoritative: never trust a larger handle
         * size than the mapping actually has. */
        klog("%s: dma-buf fstat=%lld < handle size=%d; using fstat", tag, fsize, in.size);
        avail = fsize;
    }
    int32_t pitch = in.stride;
    int32_t rows = in.height;
    int clamped = 0;
    int64_t need = (int64_t)in.stride * (int64_t)in.height;
    if (avail < need) {
        int64_t pmin = (int64_t)in.width * bpp;
        int64_t p_by_rows = avail / (int64_t)in.height;
        if (p_by_rows >= pmin && p_by_rows <= in.stride) {
            /* The allocation was sized for a smaller row pitch than the handle
             * advertises.  Scan out at the real pitch, keeping every row. */
            pitch = (int32_t)p_by_rows;
            rows = in.height;
            clamped = 1;
        } else {
            /* No full-height pitch fits: display only the rows the allocation
             * actually contains.  Safe against OOB, though SETCRTC may reject an
             * fb shorter than the mode. */
            rows = (int32_t)(avail / (int64_t)in.stride);
            clamped = 2;
        }
        if (rows <= 0 || (int64_t)pitch * rows > avail) {
            klog("%s: bad size=%lld < stride*height=%lld (w=%d h=%d stride=%d) cannot clamp",
                 tag, (long long)avail, (long long)need, in.width, in.height, in.stride);
            return PARAM_ERR;
        }
        klog("%s: CLAMPED avail=%lld < stride*height=%lld: handle stride=%d -> pitch=%d rows=%d (%s)",
             tag, (long long)avail, (long long)need, in.stride, pitch, rows,
             clamped == 1 ? "pitch=size/height" : "rows=size/stride");
    }
    if (fence >= 0 && fcntl(fence, F_GETFD) < 0) {
        klog("%s: invalid acquire fence fd=%d errno=%d", tag, fence, errno);
        return FD_ERR;
    }
    int dupfd = fcntl(in.fd, F_DUPFD_CLOEXEC, 0);
    if (dupfd < 0) {
        klog("%s: dup dma-buf fd=%d failed errno=%d", tag, in.fd, errno);
        return FD_ERR;
    }

    buf_clear(b);
    b->fd = dupfd;
    b->acquire = fence;          /* ownership transferred */
    b->width = in.width;
    b->height = rows;
    b->stride = in.stride;       /* as reported, for diagnostics */
    b->size = (int32_t)avail;
    b->format = in.format;
    b->usage = in.usage;
    b->pitch = pitch;
    b->rows = rows;
    b->clamped = clamped;
    b->valid = 1;
    return OK;
}

/* ---- b392: page-flip helpers.  Caller holds mtx. ---- */

/* Wait up to timeout_ms for the pending PAGE_FLIP's completion event, draining
 * every other DRM event on the fd (a superseded flip's stale event, vblank
 * events).  On success the fb the flip replaced is removed with RMFB and cur_fb
 * becomes the new fb; the caller can then trust that the old dma-buf is no
 * longer scanned out.  Returns 1 only when our event arrived. */
static int flip_wait_locked(int timeout_ms)
{
    if (!flip_pending_fb) return 0;
    long long deadline = mono_us() + (long long)timeout_ms * 1000;
    int got = 0;
    for (;;) {
        long long left = deadline - mono_us();
        int wait_ms = left > 0 ? (int)(left / 1000) : 0;
        if (wait_ms > 50) wait_ms = 50;
        struct pollfd pfd;
        pfd.fd = drm_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            if (mono_us() >= deadline) break;
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            continue;
        }
        unsigned char evbuf[512];
        ssize_t n = read(drm_fd, evbuf, sizeof evbuf);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (mono_us() >= deadline) break;
                continue;
            }
            break;
        }
        if (n == 0) break;
        ssize_t off = 0;
        while (off + (ssize_t)sizeof(struct drm_event) <= n) {
            const struct drm_event *ev =
                (const struct drm_event *)(const void *)(evbuf + off);
            if (ev->length < sizeof(struct drm_event) ||
                off + (ssize_t)ev->length > n)
                break;
            if (ev->type == DRM_EVENT_FLIP_COMPLETE &&
                ev->length >= sizeof(struct drm_event_vblank)) {
                const struct drm_event_vblank *vb =
                    (const struct drm_event_vblank *)(const void *)ev;
                if (vb->user_data == flip_pending_seq) {
                    got = 1;
                    break;
                }
                /* Stale event from a flip superseded by SETCRTC: the fb it
                 * carried is already gone, so only drain it. */
            }
            off += ev->length;
        }
        if (got) break;
        if (mono_us() >= deadline) break;
    }
    if (got) {
        uint32_t old = flip_pending_old;
        uint32_t nf = flip_pending_fb;
        if (old && old != nf) {
            uint32_t id = old;
            if (ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &id) && flip_logs < 8)
                klog("PAGE_FLIP: RMFB old fb=%u failed errno=%d", id, errno);
        }
        cur_fb = nf;
        flip_pending_fb = 0;
        flip_pending_old = 0;
        flip_pending_seq = 0;
    }
    return got;
}

/* ---- b403: black-frame protection ("keep last good frame") ----------------
 *
 * The user asked that a desktop refresh never blacks the panel, so a
 * bring-up observation is not mistaken for a crash.  RS/HWC occasionally hands
 * over a client target that samples as fully black (b399: 10 of 21 presents
 * snb=0/4352; the b39x boots also showed snb=2 and snb=30 = status-bar-only
 * frames, i.e. 0.05% / 0.69% of the 64x64 lattice).  Holding the last frame
 * that had real content keeps the panel lit while the producer catches up.
 *
 * Rules (deliberately conservative):
 *  - the sample is taken on the *client* buffer (b), i.e. the same surface the
 *    1080p upscale path derives its scan buffer from, before any DRM call;
 *  - a frame counts as black when fewer than 1.0% of the lattice samples are
 *    non-black (snb=0/4352, snb=2/4352 and snb=30/4352 all qualify; a real
 *    desktop frame is 4352/4352 and the b399 partial frames were >=3552);
 *  - protection only applies after a good frame has actually been presented
 *    AND the last presented frame was good, so the boot black phase still
 *    switches to the first frame normally (no deadlock on "first frame");
 *  - on a skip the buffer is *not* imported (no PRIME/ADDFB2/page-flip) and is
 *    handed straight back with OK, so there is no framebuffer to RMFB and the
 *    CRTC keeps scanning the held fb; cur_fb / flip_pending_* are untouched;
 *  - a later good frame goes through the normal path and replaces the held fb;
 *    the held fb is only RMFB'd there, by the existing SETCRTC/flip cleanup;
 *  - opt-out: /data/service/el1/public/kpad/allow_black_frame (present =>
 *    protection off, every frame is presented as before).
 *
 * This is an observation aid only: SKIP-black lines are logged separately from
 * PRESENT, with both signatures and snb, so a held frame is never reported as
 * a fresh presentation. */
#define PRESENT_BLACK_PERMILLE 10        /* < 1.0% non-black = black frame */
static int black_valid;                  /* a good frame is on screen */
static int black_last_good = 1;          /* last presented frame was good */
static uint32_t black_fb;                /* held fb id (== cur_fb) */
static int black_fd = -1;                /* fd of the held frame (buffer cycling) */
static uint64_t black_sig;               /* its content signature */
static int black_snb, black_total;
static unsigned long long black_skips;   /* frames held back */
static unsigned long long black_seen;    /* black frames seen (held or shown) */
static unsigned long long black_shown;   /* black frames actually presented */
static int black_logs, black_show_logs;
static int black_optout_logged;

/* b425: reliable, kmsg-independent diagnostics.  The b424 boot lost almost
 * every harmony-composer line from the kernel ring (only the ADDFB2 lines
 * survived: "PRESENT ok = 0" was a capture artefact, not a present failure), so
 * the present/skip decision could not be read at all.  Every present and every
 * skip-black now appends one line to /data/harmony-logs/composer-stats.log (and
 * the /metadata mirror the device_info collection reads); a summary line is
 * written at least every 2 s or every 32 presents:
 *   b425 ev=present n=1 ok=1 fb=38 buf=1080x1728 scan=1080x1728 scaled=0
 *        path=flip snb=0/4160 mode=native render=1880x3008 panel=1880x3008 ...
 *   b425 ev=skip n=7 snb=0/4160 consec=2 skips=2 blacks=2 guard=snb0 ...
 */
#define STATS_LOG "/data/harmony-logs/composer-stats.log"
#define STATS_MIRROR "/metadata/gsi/dsu/logs/composer-stats.log"
#define BLACK_FORCE_PRESENT 60   /* b425: never hold more than N frames */
static long long stats_last_ms;
static int stats_events;
static int black_consecutive;      /* b425: consecutive held (skipped) frames */
static int black_force_logged;
static int geom_mismatch_logged;

static void stats_line(const char *fmt, ...)
{
    char buf[640];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof buf - 3) n = (int)sizeof buf - 3;
    buf[n++] = '\n';
    buf[n] = 0;
    static const char *const paths[] = { STATS_LOG, STATS_MIRROR };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        FILE *f = fopen(paths[i], "a");
        if (!f) continue;
        fputs(buf, f);
        fclose(f);
    }
    if (stats_events++ == 0)
        klog("composer-stats: writing %s (b425: present/skip every frame, beat every 2 s / 32 presents)",
             STATS_LOG);
}

/* b425: 1080p/1.5K keep the b403 permille guard; native (render == panel) only
 * holds a frame when it samples as *fully* black (snb == 0), because the 64x64
 * lattice threshold is not trusted at 3K and a false positive holds the panel
 * black forever while every frame is dropped. */
static int black_guard_native(void)
{
    return scale_enabled == 0 && render_w == panel_w && render_h == panel_h &&
           panel_w > 0 && panel_h > 0;
}

/* Threshold in permille of non-black lattice samples; default 10 = 1.0%.
 * Overridable at runtime for the next bring-up round without a rebuild:
 * /data/service/el1/public/kpad/black_frame_permille ("0" = only a fully
 * black frame snb==0 counts, "5" = 0.5%, the b399 status-bar frames are
 * 0.69%, the b403 default 1.0% also holds those). */
static int black_permille = PRESENT_BLACK_PERMILLE;
static int black_permille_reads;

static int black_threshold(void)
{
    if (black_permille_reads++ == 0 || (black_permille_reads % 1024) == 0) {
        int fd = open("/data/service/el1/public/kpad/black_frame_permille", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[16];
            ssize_t n = read(fd, buf, sizeof buf - 1);
            close(fd);
            if (n > 0) {
                buf[n] = 0;
                int v = atoi(buf);
                if (v >= 0 && v <= 1000) black_permille = v;
            }
        }
    }
    return black_permille;
}

static int black_guard_disabled(void)
{
    if (access("/data/service/el1/public/kpad/allow_black_frame", F_OK) == 0) {
        if (!black_optout_logged) {
            black_optout_logged = 1;
            klog("PRESENT black-guard: disabled by /data/service/el1/public/kpad/allow_black_frame");
        }
        return 1;
    }
    return 0;
}

/* mmap + 64x64 lattice sample of `b` only (no frame dump, no scan file). */
static struct frame_sample frame_sample_quick(const vdi_buffer *b)
{
    struct frame_sample s = { 0, 0, 0, 0 };
    if (!b || b->fd < 0 || b->width <= 0 || b->rows <= 0 || b->pitch <= 0) return s;
    int bpp = 0;
    if (!fourcc_for(b->format, &bpp)) return s;
    int64_t need = (int64_t)b->pitch * (int64_t)b->rows;
    if (need <= 0 || need > (int64_t)b->size) return s;
    uint8_t *map = mmap(NULL, (size_t)need, PROT_READ, MAP_SHARED, b->fd, 0);
    if (map == MAP_FAILED)
        map = mmap(NULL, (size_t)need, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
    if (map == MAP_FAILED) return s;
    uint64_t sync = 1; /* DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ */
    (void)ioctl(b->fd, 0x40086200UL, &sync);
    s = frame_sample_buf(b, bpp, map, b->width, b->rows);
    uint64_t esync = 5; /* DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ */
    (void)ioctl(b->fd, 0x40086200UL, &esync);
    munmap(map, (size_t)need);
    return s;
}

/* Import the pending frame and scan it out. Called from Commit() only.
 * Caller holds mtx. */
static int present_locked(void)
{
    vdi_buffer *b = NULL;
    const char *who = "none";
    const char *src = "none";
    char srcbuf[48];
    uint32_t picked_layer = 0;
    if (client_buf.valid) { b = &client_buf; who = "client"; src = "client_buf"; }
    else {
        /* b391: per-layer table.  Full client composition always supplies the
         * client target; this fallback only keeps a layer buffer scannable if
         * the client target never arrived for this frame.  b392 logs exactly
         * which source was used so an alternating black/good buffer can be
         * traced to client_buf or to this fallback. */
        for (int i = 0; i < VDI_MAX_LAYERS; i++) {
            if (g_layers[i].in_use && g_layers[i].buf.valid) {
                b = &g_layers[i].buf;
                who = "layer";
                picked_layer = g_layers[i].id;
                break;
            }
        }
        if (b) {
            snprintf(srcbuf, sizeof srcbuf, "layer-scan id=%u", picked_layer);
            src = srcbuf;
        }
    }
    if (!b) {
        if (!no_buffer_logged) {
            no_buffer_logged = 1;
            klog("COMMIT: no buffer yet (nothing to present)");
        }
        return OK;
    }
    if (ensure_drm_locked()) return FAIL;
    long long t_present0 = mono_us();

    int verbose = present_attempts < 32;
    ++present_attempts;
    if (!first_present_logged) {
        first_present_logged = 1;
        klog("PRESENT first: after_load_ms=%lld conn=%u crtc=%u mode=%s %dx%d",
             vdi_load_us ? (mono_us() - vdi_load_us) / 1000 : -1,
             conn_id, crtc_id, mode.name, panel_w, panel_h);
    }

    /* Wait for the producer's acquire fence, then release our reference.  The
     * fence fd and the wait duration go into the PRESENT log (b392): a wrong
     * or slow fence is a different explanation for a black frame than a
     * modeset, so it must be visible next to the present path. */
    int acq_fd = b->acquire;
    int acq_wait_us = 0;
    if (b->acquire >= 0) {
        int f = b->acquire;
        b->acquire = -1;
        long long w0 = mono_us();
        int wr = wait_fence(f);
        acq_wait_us = (int)(mono_us() - w0);
        if (wr) {
            klog("FENCE %s wait failed fd=%d errno=%d wait_us=%d", who, f, errno, acq_wait_us);
            close(f);
            return FAIL;
        }
        close(f);
    }

    int bpp = 0;
    uint32_t fourcc = fourcc_for(b->format, &bpp);
    if (!fourcc) {
        klog("COMMIT %s: unsupported format=%d", who, b->format);
        return PARAM_ERR;
    }
    if (b->pitch < b->width * bpp || b->rows <= 0 ||
        (int64_t)b->pitch * (int64_t)b->rows > (int64_t)b->size) {
        klog("COMMIT %s: unsafe scanout geometry %dx%d pitch=%d rows=%d size=%d (handle stride=%d)",
             who, b->width, b->height, b->pitch, b->rows, b->size, b->stride);
        return PARAM_ERR;
    }
    /* b403: decide black/good before touching DRM (sample the client buffer;
     * the 1080p scan buffer is derived from it, so the decision is identical
     * for the scaled and the native path). */
    struct frame_sample pre = frame_sample_quick(b);
    int pre_black = pre.ok && pre.total > 0 &&
                    (pre.nonblack * 1000 < pre.total * black_threshold());
    if (pre_black) black_seen++;
    /* b425: in native mode only a fully black frame (snb == 0) may be held,
     * and never more than BLACK_FORCE_PRESENT in a row. */
    int native_guard = black_guard_native();
    int skip_candidate = pre_black && (!native_guard || pre.ok);
    if (native_guard && pre_black && pre.nonblack != 0) {
        if (black_force_logged < 8) {
            black_force_logged++;
            klog("PRESENT black-guard native: snb=%d/%d is not zero; presenting instead of holding (b425)",
                 pre.nonblack, pre.total);
        }
        skip_candidate = 0;
    }
    if (skip_candidate && black_consecutive >= BLACK_FORCE_PRESENT) {
        if (black_force_logged < 8) {
            black_force_logged++;
            klog("PRESENT black-guard: %d consecutive holds reached; forcing this frame through (b425)",
                 black_consecutive);
        }
        skip_candidate = 0;
    }
    if (skip_candidate && black_valid && black_last_good && !black_guard_disabled()) {
        black_skips++;
        black_consecutive++;
        if (black_logs++ < 32 || (black_skips % 256) == 0) {
            klog("PRESENT skip-black (hold last good fb=%u sig=%016llx snb=%d/%d) "
                 "in who=%s src=%s fd=%d held_fd=%d %dx%d fmt=%d sig=%016llx snb=%d/%d permille=%d n=%d skips=%llu took_us=%lld",
                 black_fb, (unsigned long long)black_sig, black_snb, black_total,
                 who, src, b->fd, black_fd, b->width, b->rows, b->format,
                 (unsigned long long)pre.sig, pre.nonblack, pre.total, black_threshold(),
                 present_attempts, black_skips, mono_us() - t_present0);
        }
        stats_line("b425 ev=skip n=%d snb=%d/%d consec=%d skips=%llu blacks=%llu "
                   "guard=%s mode=%s render=%dx%d panel=%dx%d buf=%dx%d fb=%u path=hold held_fb=%u",
                   present_attempts, pre.nonblack, pre.total, black_consecutive, black_skips,
                   black_seen, native_guard ? "native-snb0" : "permille", display_mode_name,
                   render_w, render_h, panel_w, panel_h, b->width, b->rows, black_fb, black_fb);
        /* Nothing was imported: the client keeps/reuses this buffer, no
         * ADDFB2 exists for it, the held fb stays on the CRTC. */
        return OK;
    }
    black_consecutive = 0;
    if (pre_black) black_shown++;

    /* b394: the client buffer may be the virtualised 1080p/1.5K surface; scan
     * out a dma-heap buffer scaled to the real panel mode instead. */
    vdi_buffer scan = *b;
    int scaled = 0;
    /* b425: scale whenever the client buffer is not the panel geometry - not
     * only when 1080p/1.5K was selected.  Before this, a renderer that still
     * believed the screen was 1080x1728 (see display_probe_from_query) had its
     * 1080p buffer scanned out unscaled on a 1880x3008 CRTC and the panel
     * stayed black; now it is upscaled instead. */
    if (b->width != panel_w || b->rows != panel_h) {
        if (!geom_mismatch_logged) {
            geom_mismatch_logged = 1;
            klog("PRESENT geometry: client %dx%d != panel %dx%d (mode=%s scale_enabled=%d) (b425)",
                 b->width, b->rows, panel_w, panel_h, display_mode_name, scale_enabled);
        }
        if (scaler_prepare_locked(b, &scan) == 0) {
            scaled = 1;
        } else if (!scale_fail_logged) {
            scale_fail_logged = 1;
            klog("PRESENT scale: unavailable; scanning %dx%d source directly", b->width, b->rows);
        }
    }
    vdi_buffer *sb = scaled ? &scan : b;
    int sbpp = 0;
    uint32_t sfourcc = fourcc_for(sb->format, &sbpp);
    if (!sfourcc) {
        klog("COMMIT %s: scaler output format=%d unsupported", who, sb->format);
        return PARAM_ERR;
    }

    struct drm_prime_handle ph;
    memset(&ph, 0, sizeof ph);
    ph.fd = sb->fd;
    if (ioctl(drm_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph)) {
        int e = errno;
        klog("PRIME fd=%d failed errno=%d (%s)", sb->fd, e, strerror(e));
        return FAIL;
    }
    if (verbose) klog("PRIME fd=%d -> handle=%u", sb->fd, ph.handle);

    if (!present_setup_logged) {
        present_setup_logged = 1;
        klog("PRESENT setup: display conn=%u crtc=%u mode=%s %dx%d render=%dx%d (fb %dx%d pitch=%d rows=%d, handle stride=%d%s)",
             conn_id, crtc_id, mode.name, panel_w, panel_h, render_w, render_h,
             sb->width, sb->height, sb->pitch, sb->rows, sb->stride, sb->clamped ? ", clamped" : "");
    }
    struct drm_mode_fb_cmd2 fbc;
    memset(&fbc, 0, sizeof fbc);
    fbc.width = (uint32_t)sb->width;
    fbc.height = (uint32_t)sb->rows;
    fbc.pixel_format = sfourcc;
    fbc.handles[0] = ph.handle;
    fbc.pitches[0] = (uint32_t)sb->pitch;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &fbc)) {
        int e = errno;
        klog("ADDFB2 failed errno=%d (%s) %dx%d pitch=%d rows=%d handle_stride=%d fmt=%d fourcc=%08x",
             e, strerror(e), sb->width, sb->height, sb->pitch, sb->rows, sb->stride,
             sb->format, sfourcc);
        uint32_t ofourcc = opaque_fourcc_for(sb->format);
        if (!ofourcc || ofourcc == fourcc) {
            gem_close(ph.handle);
            return FAIL;
        }
        /* Some display engines reject the alpha format but accept its opaque
         * twin; the client target is fully opaque so this preserves colours. */
        fbc.pixel_format = ofourcc;
        fbc.fb_id = 0;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &fbc)) {
            int e2 = errno;
            klog("ADDFB2 failed (opaque retry) errno=%d (%s) fourcc=%08x",
                 e2, strerror(e2), ofourcc);
            gem_close(ph.handle);
            return FAIL;
        }
        klog("ADDFB2 ok (opaque retry) fb=%u fourcc=%08x", fbc.fb_id, ofourcc);
        sfourcc = ofourcc;
    } else if (verbose) {
        klog("ADDFB2 ok fb=%u fourcc=%08x", fbc.fb_id, sfourcc);
    }
    /* The framebuffer holds its own GEM reference; do not retain the handle.
     * Keeping it would leave a stale handle id after a later GEM_CLOSE. */
    gem_close(ph.handle);
    ph.handle = 0;

    /* b392: a modeset is only needed for the first frame of a geometry (the
     * CRTC has to be brought up), after a geometry/format change, or when the
     * driver rejected PAGE_FLIP.  Every other frame uses PAGE_FLIP so the DSI
     * panel is not blanked by a SETCRTC on each refresh. */
    int geom_same = mode_set_valid &&
                    mode_set_w == (int)fbc.width && mode_set_h == (int)fbc.height &&
                    mode_set_pitch == (int)fbc.pitches[0] && mode_set_fourcc == sfourcc;
    int modeset = 1;
    const char *path = "setcrtc";
    if (geom_same && flip_supported != 0) {
        if (flip_pending_fb && !flip_wait_locked(200)) {
            /* The flip submitted by an earlier commit still has no event.
             * Stop flipping for the rest of the session: the synchronous
             * SETCRTC below re-establishes the scanout on a known fb. */
            flip_timeout++;
            flip_supported = 0;
            if (flip_timeout_logs++ < 8)
                klog("PAGE_FLIP still pending from an earlier frame (fb=%u, timeouts=%llu); SETCRTC fallback",
                     flip_pending_fb, flip_timeout);
        }
        if (flip_supported != 0 && !flip_pending_fb) {
            struct drm_mode_crtc_page_flip pf;
            memset(&pf, 0, sizeof pf);
            pf.crtc_id = crtc_id;
            pf.fb_id = fbc.fb_id;
            pf.flags = DRM_MODE_PAGE_FLIP_EVENT;
            pf.user_data = ++flip_seq_ctr;
            if (ioctl(drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
                flip_pending_fb = fbc.fb_id;
                flip_pending_old = cur_fb;
                flip_pending_seq = pf.user_data;
                if (flip_logs++ < 8)
                    klog("PAGE_FLIP ok fb=%u replaces=%u seq=%llu",
                         fbc.fb_id, cur_fb, (unsigned long long)pf.user_data);
                if (flip_wait_locked(VDI_FLIP_WAIT_MS)) {
                    flip_ok++;
                    modeset = 0;
                    path = "flip";
                } else {
                    /* Queued: the fb will be shown on the next vblank, but the
                     * event did not arrive inside the budget.  Keep the old fb
                     * booked as pending; the next present retries the wait. */
                    flip_timeout++;
                    modeset = 0;
                    path = "flip-pending";
                    if (flip_timeout_logs++ < 8)
                        klog("PAGE_FLIP event timeout (%d ms) fb=%u; flip queued, old fb=%u kept",
                             VDI_FLIP_WAIT_MS, fbc.fb_id, flip_pending_old);
                }
            } else {
                int e = errno;
                flip_fail++;
                /* A kernel/driver without primary-plane flips answers one of
                 * these; remember it and keep the old SETCRTC path.  EBUSY and
                 * similar are transient: just fall back for this frame. */
                if (e == EINVAL || e == ENOTTY || e == EOPNOTSUPP ||
                    e == ENOSYS || e == ENOTSUP)
                    flip_supported = 0;
                if (flip_fail_logs++ < 8)
                    klog("PAGE_FLIP failed errno=%d (%s) fb=%u%s; using SETCRTC",
                         e, strerror(e), fbc.fb_id,
                         flip_supported == 0 ? " (disabled for this session)" : "");
            }
        }
    }
    if (modeset) {
        /* Legacy SETCRTC: first frame, geometry change, or no PAGE_FLIP. */
        struct drm_mode_crtc set;
        memset(&set, 0, sizeof set);
        set.crtc_id = crtc_id;
        set.fb_id = fbc.fb_id;
        set.mode = mode;
        set.mode_valid = 1;
        set.count_connectors = 1;
        set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn_id;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &set)) {
            int e = errno;
            klog("SETCRTC failed fb=%u errno=%d (%s)", fbc.fb_id, e, strerror(e));
            if (flip_pending_fb == fbc.fb_id) {
                /* our own pending flip: drop the bookkeeping; a late event is
                 * drained as stale by the next flip_wait_locked() */
                flip_pending_fb = 0;
                flip_pending_old = 0;
                flip_pending_seq = 0;
            }
            ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &fbc.fb_id);
            return FAIL;
        }
        setcrtc_count++;
        /* A successful SETCRTC is synchronous: after it returns the CRTC scans
         * fbc.fb_id, so the previous fb and any superseded pending fb can be
         * removed now. */
        if (flip_pending_fb && flip_pending_fb != fbc.fb_id) {
            uint32_t id = flip_pending_fb;
            if (ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &id) && flip_logs < 8)
                klog("SETCRTC: RMFB superseded flip fb=%u failed errno=%d", id, errno);
        }
        flip_pending_fb = 0;
        flip_pending_old = 0;
        flip_pending_seq = 0;
        if (cur_fb && cur_fb != fbc.fb_id) {
            uint32_t id = cur_fb;
            if (ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &id)) { }
        }
        cur_fb = fbc.fb_id;
        mode_set_valid = 1;
        mode_set_w = (int)fbc.width;
        mode_set_h = (int)fbc.height;
        mode_set_pitch = (int)fbc.pitches[0];
        mode_set_fourcc = sfourcc;
        path = setcrtc_count == 1 ? "setcrtc-first" :
               (flip_supported == 0 ? "setcrtc" : "setcrtc-geom");
        if (setcrtc_count <= 4 || (setcrtc_count % 256) == 0)
            klog("SETCRTC ok #%llu fb=%u %ux%u pitch=%u path=%s",
                 setcrtc_count, fbc.fb_id, fbc.width, fbc.height, fbc.pitches[0], path);
    }
    if (cur_gem) { gem_close(cur_gem); cur_gem = 0; }  /* only selftest's fb keeps one */
    cur_gem = 0;

    /* b386/b392: the frame is on screen; sample it on every present and copy
     * the exact scanned-out buffer (pitch/rows used by ADDFB2) for the first
     * FRAME_SCAN_MAX presents and for later content changes. */
    struct frame_sample sm = { 0, 0, 0, 0 };
    frame_dump(b, fbc.fb_id, who, &sm);
    /* b403: this frame is now on screen; remember it when it has content. */
    if (pre.ok) {
        if (pre_black) {
            black_last_good = 0;
            if (black_show_logs++ < 16)
                klog("PRESENT black-shown n=%d fb=%u fd=%d sig=%016llx snb=%d/%d (no good frame to hold yet, path=%s)",
                     present_attempts, fbc.fb_id, b->fd, (unsigned long long)pre.sig,
                     pre.nonblack, pre.total, path);
        } else {
            black_valid = 1;
            black_last_good = 1;
            black_fb = fbc.fb_id;
            black_fd = b->fd;
            black_sig = pre.sig;
            black_snb = pre.nonblack;
            black_total = pre.total;
        }
    }
    if (sm.ok && sm.nonblack > 0 && !first_content_logged) {
        first_content_logged = 1;
        klog("PRESENT first-content n=%d after_load_ms=%lld snb=%d/%d",
             present_attempts, vdi_load_us ? (mono_us() - vdi_load_us) / 1000 : -1,
             sm.nonblack, sm.total);
    }
    int beat = (present_attempts == 1) || ((present_attempts % 256) == 0);
    if (beat)
        klog("PRESENT beat n=%d %s src=%s fb=%u %dx%d pitch=%d rows=%d size=%d clamped=%d "
             "path=%s flips=%llu sets=%llu flipfail=%llu conn=%u crtc=%u sig=%016llx snb=%d/%d skips=%llu blacks=%llu took_us=%lld",
             present_attempts, who, src, fbc.fb_id, sb->width, sb->height, sb->pitch,
             sb->rows, sb->size, sb->clamped, path, flip_ok, setcrtc_count, flip_fail,
             conn_id, crtc_id, (unsigned long long)sm.sig, sm.nonblack, sm.total,
             black_skips, black_seen, mono_us() - t_present0);

    {
        long long now_ms = mono_us() / 1000;
        if (stats_events == 0 || (now_ms - stats_last_ms) >= 2000 ||
            (present_attempts % 32) == 0) {
            stats_last_ms = now_ms;
            stats_line("b425 ev=present n=%d ok=1 fb=%u buf=%dx%d scan=%dx%d scaled=%d "
                       "path=%s src=%s snb=%d/%d sig=%016llx mode=%s render=%dx%d panel=%dx%d "
                       "skips=%llu blacks=%llu seen=%llu flips=%llu sets=%llu flipfail=%llu took_us=%lld",
                       present_attempts, fbc.fb_id, b->width, b->rows, sb->width, sb->rows, scaled,
                       path, src, sm.nonblack, sm.total, (unsigned long long)sm.sig,
                       display_mode_name, render_w, render_h, panel_w, panel_h,
                       black_skips, black_shown, black_seen, flip_ok, setcrtc_count, flip_fail,
                       mono_us() - t_present0);
        }
    }
    if (verbose) {
        if (!scaled && (b->width != panel_w || b->rows != panel_h))
            klog("PRESENT note: buffer %dx%d pitch=%d rows=%d (handle stride=%d) != mode %dx%d (legacy SETCRTC: no scaling/rotation)",
                 b->width, b->height, b->pitch, b->rows, b->stride, panel_w, panel_h);
        klog("PRESENT ok %s fb=%u %dx%d pitch=%d rows=%d fmt=%d fourcc=%08x mode=%s%s "
             "path=%s src=%s acq=%d wait_us=%d sig=%016llx snb=%d/%d took_us=%lld",
             who, fbc.fb_id, sb->width, sb->height, sb->pitch, sb->rows, sb->format, sfourcc,
             mode.name, sb->clamped ? " (clamped)" : "",
             path, src, acq_fd, acq_wait_us, (unsigned long long)sm.sig, sm.nonblack, sm.total,
             mono_us() - t_present0);
    }
    return OK;
}

static void *vblank_loop(void *arg)
{
    (void)arg;
    struct timespec ts = { 0, 16666666 };
    while (vblank_run) {
        nanosleep(&ts, NULL);
        if (vblank_enabled && vblank_cb) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            vblank_cb(0, (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec, vblank_data);
        }
    }
    return NULL;
}

/* The 1.5 composer service only dlsyms the flat VDI function table and never
 * calls InitDisplay (it is absent from LoadVdiFuncPart1/2/3).  The reference
 * PJZ110 VDI therefore starts its vblank thread lazily from EnableVsync().
 * Do the same here for both registration paths so RegDisplayVBlankCallback +
 * SetDisplayVsyncEnabled(1) actually deliver callbacks.  Idempotent; caller
 * holds mtx (or has not published the pointers yet, in which case the lock
 * also orders the callback/data stores). */
static void vblank_ensure_started_locked(void)
{
    if (vblank_started) return;
    vblank_started = 1;
    if (pthread_create(&vblank_tid, NULL, vblank_loop, NULL) != 0) {
        vblank_started = 0;
        klog("vblank thread create failed");
    } else {
        klog("vblank thread started (vsync/reg path)");
    }
}

/* Replace the contents of a caller-owned vector without leaking its capacity. */
static int vec_assign(abi_vec *v, const void *elem, size_t esize, size_t n)
{
    if (!v) return PARAM_ERR;
    size_t need = esize * n;
    size_t cap = 0;
    if (v->b && v->c && (char *)v->c >= (char *)v->b)
        cap = (size_t)((char *)v->c - (char *)v->b);
    if (cap < need) {
        void *buf = malloc(need ? need : 1);
        if (!buf) return FAIL;
        v->b = buf;
        v->c = (char *)buf + need;
    }
    if (need) memcpy(v->b, elem, need);
    v->e = (char *)v->b + need;
    return OK;
}

/* ---- exported VDI ---- */

int32_t InitDisplay(uint32_t dev)
{
    (void)dev;
    pthread_mutex_lock(&mtx);
    int ret = ensure_drm_locked();
    if (!ret) vblank_ensure_started_locked();
    if (!ret) klog("InitDisplay ok");
    else klog("InitDisplay failed ret=%d", ret);
    pthread_mutex_unlock(&mtx);
    return ret;
}

int32_t DeinitDisplay(uint32_t dev) { (void)dev; klog("DeinitDisplay"); return OK; }

int32_t RegHotPlugCallback(void (*cb)(uint32_t, bool, void *), void *data)
{
    klog("RegHotPlugCallback");
    if (cb) cb(0, true, data);
    return OK;
}

int32_t GetDisplayCapability(uint32_t dev, abi_display_capability *info)
{
    (void)dev;
    if (!info) return PARAM_ERR;
    display_probe_from_query();          /* b425: never answer 1080x1728 for a 1880x3008 panel */
    klog("GetDisplayCapability render=%dx%d panel=%dx%d mode=%s",
         render_w ? render_w : 1080, render_h ? render_h : 1728, panel_w, panel_h, display_mode_name);
    info->type = 10;
    info->phyWidth = (uint32_t)(render_w ? render_w : 1080);
    info->phyHeight = (uint32_t)(render_h ? render_h : 1728);
    info->supportLayers = 1;
    info->virtualDispCount = 0;
    info->supportWriteBack = false;
    info->propertyCount = 0;
    return OK;
}

int32_t GetDisplaySupportedModes(uint32_t dev, abi_vec *modes)
{
    (void)dev;
    display_probe_from_query();          /* b425 */
    klog("GetDisplaySupportedModes render=%dx%d",
         render_w ? render_w : 1080, render_h ? render_h : 1728);
    abi_mode_info m;
    memset(&m, 0, sizeof m);
    m.width = render_w ? render_w : 1080;
    m.height = render_h ? render_h : 1728;
    m.freshRate = 60;
    m.id = 0;
    return vec_assign(modes, &m, sizeof m, 1);
}

int32_t GetDisplayMode(uint32_t dev, uint32_t *mode_id)
{
    (void)dev;
    klog("GetDisplayMode");
    if (!mode_id) return PARAM_ERR;
    *mode_id = 0;
    return OK;
}

int32_t SetDisplayMode(uint32_t dev, uint32_t mode_id)
{
    (void)dev;
    klog("SetDisplayMode %u", mode_id);
    return mode_id == 0 ? OK : NOT_SUPPORT;
}

int32_t GetDisplayPowerStatus(uint32_t dev, int32_t *status)
{
    (void)dev;
    if (!status) return PARAM_ERR;
    /* OHOS DispPowerStatus: 0=ON, 1=STANDBY, 2=SUSPEND, 3=OFF
     * (display_composer_type.h, Apache-2.0).  The old code returned 1 for ON
     * and treated 1 as ON, so SetDisplayPowerStatus(POWER_STATUS_ON=0) left
     * power_on false and queries reported STANDBY while the panel was on. */
    *status = power_on ? 0 : 3;
    return OK;
}

int32_t SetDisplayPowerStatus(uint32_t dev, int32_t status)
{
    (void)dev;
    klog("SetDisplayPowerStatus %d", status);
    power_on = (status == 0);
    return OK;
}

int32_t GetDisplayBacklight(uint32_t dev, uint32_t *level)
{
    (void)dev;
    if (!level) return PARAM_ERR;
    pthread_mutex_lock(&mtx);
    if (!bl_ready) backlight_probe();
    *level = backlight;
    pthread_mutex_unlock(&mtx);
    return OK;
}

int32_t SetDisplayBacklight(uint32_t dev, uint32_t level)
{
    (void)dev;
    pthread_mutex_lock(&mtx);
    if (!bl_ready) backlight_probe();
    uint32_t next = level > bl_logical_max ? bl_logical_max : level;
    if (!bl_max || !bl_dir[0]) {
        /* No LCD backlight node: keep the level so GetDisplayBacklight agrees;
         * the renderer can still scan out. */
        backlight = next;
        if (bl_logs++ < 8)
            klog("SetDisplayBacklight %u -> logical=%u (no sysfs backlight node)", level, next);
        pthread_mutex_unlock(&mtx);
        return OK;
    }
    uint32_t phys = scale_u32(next, bl_logical_max, bl_max);
    char path[280], val[16];
    snprintf(path, sizeof path, "%s/brightness", bl_dir);
    int n = snprintf(val, sizeof val, "%u", phys);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    int w = -1, e = 0;
    if (fd >= 0) {
        w = (int)write(fd, val, (size_t)n);
        e = errno;
        close(fd);
    } else {
        e = errno;
    }
    if (w != n) {
        if (bl_logs++ < 8)
            klog("SetDisplayBacklight %u: write %s=%u failed w=%d errno=%d",
                 level, path, phys, w, e);
        pthread_mutex_unlock(&mtx);
        return FAIL;
    }
    if (bl_logs++ < 8)
        klog("SetDisplayBacklight %u -> logical=%u panel=%u/%u node=%s",
             level, next, phys, bl_max, bl_dir);
    backlight = next;
    pthread_mutex_unlock(&mtx);
    return OK;
}

int32_t GetDisplayProperty(uint32_t a, uint32_t b, uint64_t *c) { (void)a; (void)b; (void)c; return NOT_SUPPORT; }
int32_t SetDisplayProperty(uint32_t a, uint32_t b, uint64_t c) { (void)a; (void)b; (void)c; return NOT_SUPPORT; }

/* ---- HDI display composer v1.4 / v1.5 VDI additions (b389) ----
 *
 * libdisplay_composer_service_1.5.z.so resolves these flat names from this
 * library with dlsym in LoadVdiFuncPart3.  A missing symbol leaves the adapter
 * pointer null, and the service then returns -2 (FD_ERR) for the whole call:
 * RS logged "GetDisplayClientTargetProperty_ failed, error code is -2" 71
 * times in b388.  Signatures follow drivers_interface
 * display/composer v1_4/v1_5 (Apache-2.0):
 *   GetDisplayClientTargetProperty(devId, int32_t &pixelFormat, int32_t &dataspace)
 *   GetPanelPowerStatus(devId, PanelPowerStatus &status)  (0=ON, 1=OFF)
 *   GetDisplayConnectionType(devId, DisplayConnectionType &type) (0=INTERNAL)
 *   SetDisplayColorGamut(devId, ColorGamut gamut)
 *   GetDisplayVCPFeature(devId, uint8_t code, uint16_t &cur, uint16_t &max, int32_t &err)
 *   SetDisplayVCPFeature(devId, uint8_t code, uint16_t value)
 *   GetLayerColor(devId, layerId, LayerColor &color)  (LayerColor: 4 bytes)
 * The VDI is C ABI: every C++ reference arrives as a pointer. */
static int ctprop_logs, pwrstat_logs, conntype_logs, vcp_logs, layercolor_logs;

int32_t GetDisplayClientTargetProperty(uint32_t dev, int32_t *pixelFormat, int32_t *dataspace)
{
    (void)dev;
    if (!pixelFormat || !dataspace) return PARAM_ERR;
    /* RS uses the target pixelFormat to build the FrameBuffer (client target)
     * request config.  RGBA_8888 / dataspace 0 is what the client layers and
     * this VDI's scanout path expect; returning success also keeps RS out of
     * the ComputeTargetPixelFormat() fallback. */
    *pixelFormat = PIXEL_FMT_RGBA_8888;
    *dataspace = 0;
    if (ctprop_logs++ < 4)
        klog("GetDisplayClientTargetProperty -> fmt=%d dataspace=%d", *pixelFormat, *dataspace);
    return OK;
}

int32_t SetClientBufferCacheCount(uint32_t dev, uint32_t count)
{
    (void)dev;
    (void)count;
    /* The service owns the client buffer cache (DeviceCache); no VDI-side
     * cache is kept, so this is accepted and ignored. */
    return OK;
}

int32_t GetPanelPowerStatus(uint32_t dev, int32_t *status)
{
    (void)dev;
    if (!status) return PARAM_ERR;
    /* v1_4 PanelPowerStatus: 0=ON, 1=OFF (BUTT=2). */
    *status = power_on ? 0 : 1;
    if (pwrstat_logs++ < 4)
        klog("GetPanelPowerStatus -> %d", *status);
    return OK;
}

int32_t GetDisplayConnectionType(uint32_t dev, int32_t *outType)
{
    (void)dev;
    display_probe_from_query();          /* b425: keep the probe order irrelevant */
    if (!outType) return PARAM_ERR;
    /* v1_4 DisplayConnectionType: 0=INTERNAL, 1=EXTERNAL. */
    *outType = 0;
    if (conntype_logs++ < 4)
        klog("GetDisplayConnectionType -> internal");
    return OK;
}

int32_t SetDisplayColorGamut(uint32_t dev, int32_t gamut)
{
    (void)dev;
    (void)gamut;
    /* No gamut LUT on the MTK legacy KMS path; accept as SRGB. */
    return OK;
}

int32_t GetDisplayVCPFeature(uint32_t dev, uint8_t vcpCode, uint16_t *cur,
                             uint16_t *max, int32_t *replyError)
{
    (void)dev;
    (void)vcpCode;
    if (cur) *cur = 0;
    if (max) *max = 0;
    if (replyError) *replyError = 0;
    if (vcp_logs++ < 4)
        klog("GetDisplayVCPFeature code=%u", (unsigned)vcpCode);
    return OK;
}

int32_t SetDisplayVCPFeature(uint32_t dev, uint8_t vcpCode, uint16_t value)
{
    (void)dev;
    (void)vcpCode;
    (void)value;
    return OK;
}

int32_t GetLayerColor(uint32_t dev, uint32_t id, void *color)
{
    (void)dev;
    (void)id;
    if (color) memset(color, 0, 4);  /* LayerColor {r,g,b,a} */
    if (layercolor_logs++ < 4)
        klog("GetLayerColor id=%u", id);
    return OK;
}

int32_t SetDisplayClientBuffer(uint32_t dev, const void *buffer, int32_t fence)
{
    (void)dev;
    pthread_mutex_lock(&mtx);
    int ret;
    if (buffer == NULL && client_buf.valid) {
        /* b391: HdiOutput::FlushScreen() passes buffer=nullptr plus the cache
         * index when the FrameBuffer buffer is reused (hdi_output.cpp:485);
         * the HDI service resolves the index through DeviceCache, but if the
         * nullptr is forwarded we must keep the already recorded handle.  The
         * fence is still this frame's acquire fence. */
        if (fence >= 0) {
            if (client_buf.acquire >= 0) close(client_buf.acquire);
            client_buf.acquire = fence;
        }
        ret = OK;
    } else {
        ret = buf_set(&client_buf, buffer, fence, "client");
    }
    if (ret == OK && !client_deferred_logged && client_buf.valid) {
        client_deferred_logged = 1;
        klog("SetDisplayClientBuffer: stored fd=%d %dx%d stride=%d fmt=%d fence=%d%s; present deferred to Commit",
             client_buf.fd, client_buf.width, client_buf.height, client_buf.stride,
             client_buf.format, client_buf.acquire,
             buffer == NULL ? " (kept: null handle from cache)" : "");
    }
    pthread_mutex_unlock(&mtx);
    return ret;
}

int32_t SetDisplayClientCrop(uint32_t dev, const abi_irect *rect) { (void)dev; (void)rect; return OK; }
int32_t SetDisplayClientDamage(uint32_t dev, abi_vec *rects) { (void)dev; (void)rects; return OK; }

int32_t SetDisplayVsyncEnabled(uint32_t dev, bool enabled)
{
    (void)dev;
    klog("SetDisplayVsyncEnabled %d", (int)enabled);
    pthread_mutex_lock(&mtx);
    vblank_enabled = enabled ? 1 : 0;
    if (enabled) vblank_ensure_started_locked();
    pthread_mutex_unlock(&mtx);
    return OK;
}

int32_t RegDisplayVBlankCallback(uint32_t dev, void (*cb)(uint32_t, uint64_t, void *), void *data)
{
    (void)dev;
    klog("RegDisplayVBlankCallback");
    pthread_mutex_lock(&mtx);
    vblank_cb = cb;
    vblank_data = data;
    vblank_ensure_started_locked();
    pthread_mutex_unlock(&mtx);
    return OK;
}

int32_t GetDisplayCompChange(uint32_t dev, abi_vec *layers, abi_vec *types)
{
    (void)dev;
    /* b391: report every live layer as GRAPHIC_COMPOSITION_CLIENT.  The HDI
     * reference (vdi_base/src/hdi_display.cpp:125-143) pushes ALL layers into
     * mChangeLayers after PrepareDisplayLayers, so HdiOutput::UpdateLayerCompType
     * can set the composition type on each HdiLayer.  This VDI can only do
     * client composition, so every layer is CLIENT (0): RS's DrawLayers then
     * really draws the layers into the FrameBuffer and FlushScreen gets a
     * non-empty compClientLayers (which is where fbAcquireFence is merged). */
    uint32_t ids[VDI_MAX_LAYERS];
    int32_t ts[VDI_MAX_LAYERS];
    int n = 0;
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < VDI_MAX_LAYERS; i++) {
        if (!g_layers[i].in_use) continue;
        ids[n] = g_layers[i].id;
        ts[n] = VDI_COMPOSITION_CLIENT;
        n++;
    }
    pthread_mutex_unlock(&mtx);
    if (n == 0 || comp_change_logs < 4 || (comp_change_logs % 256) == 0)
        klog("GetDisplayCompChange: n=%d type=client(%d)", n, VDI_COMPOSITION_CLIENT);
    comp_change_logs++;
    int r = vec_assign(layers, ids, sizeof ids[0], (size_t)n);
    int r2 = vec_assign(types, ts, sizeof ts[0], (size_t)n);
    return r ? r : r2;
}

int32_t GetDisplayReleaseFence(uint32_t dev, abi_vec *layers, abi_vec *fences)
{
    (void)dev;
    /* b391: one entry per live layer (the old code answered {1} only, so every
     * other layer id the HDI knows about never got a release fence and its
     * buffer was never handed back).  SETCRTC is synchronous here, so -1
     * ("nothing pending") is the correct fence for each layer. */
    uint32_t ids[VDI_MAX_LAYERS];
    int32_t fs[VDI_MAX_LAYERS];
    int n = 0;
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < VDI_MAX_LAYERS; i++) {
        if (!g_layers[i].in_use) continue;
        ids[n] = g_layers[i].id;
        fs[n] = -1;
        n++;
    }
    pthread_mutex_unlock(&mtx);
    int r = vec_assign(layers, ids, sizeof ids[0], (size_t)n);
    int r2 = vec_assign(fences, fs, sizeof fs[0], (size_t)n);
    return r ? r : r2;
}

int32_t CreateLayer(uint32_t dev, const abi_layer_info *info, uint32_t *id)
{
    (void)dev;
    pthread_mutex_lock(&mtx);
    uint32_t nid = 0;
    vdi_layer *s = layer_alloc_locked(&nid);
    int n = layer_count_locked();
    pthread_mutex_unlock(&mtx);
    if (s) {
        klog("CreateLayer %dx%d type=%d -> id=%u (live=%d)",
             info ? info->width : -1, info ? info->height : -1,
             info ? info->type : -1, nid, n);
    } else {
        klog("CreateLayer: table full (%d live), id 0", n);
    }
    if (id) *id = nid;
    return s ? OK : FAIL;
}

int32_t DestroyLayer(uint32_t dev, uint32_t id)
{
    (void)dev;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(id);
    if (s) {
        buf_clear(&s->buf);
        s->in_use = 0;
        s->id = 0;
        s->buf.fd = -1;
        s->buf.acquire = -1;
    } else {
        klog("DestroyLayer: unknown id=%u", id);
    }
    int n = layer_count_locked();
    pthread_mutex_unlock(&mtx);
    if (s) klog("DestroyLayer id=%u (live=%d)", id, n);
    return OK;
}

/* Layer properties are forwarded by HdiLayer::SetHdiLayerInfo() per id.  They
 * do not drive the scanout here (the frame is the client target), but keeping
 * them per id makes the table truthful and gives DestroyLayer something to
 * drop; none of them may fail the HDI call. */
int32_t SetLayerAlpha(uint32_t d, uint32_t i, const abi_layer_alpha *a)
{
    (void)d;
    if (!a) return OK;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s) s->alpha = *a;
    pthread_mutex_unlock(&mtx);
    return OK;
}
int32_t SetLayerRegion(uint32_t d, uint32_t i, const abi_irect *r)
{
    (void)d;
    if (!r) return OK;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s) s->crop = *r;    /* region/crop are equivalent for a scanout-less VDI */
    pthread_mutex_unlock(&mtx);
    return OK;
}
int32_t SetLayerCrop(uint32_t d, uint32_t i, const abi_irect *r)
{
    (void)d;
    if (!r) return OK;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s) s->crop = *r;
    pthread_mutex_unlock(&mtx);
    return OK;
}
int32_t SetLayerZorder(uint32_t d, uint32_t i, uint32_t z)
{
    (void)d;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s) s->zorder = z;
    pthread_mutex_unlock(&mtx);
    return OK;
}
int32_t SetLayerPreMulti(uint32_t d, uint32_t i, bool p) { (void)d; (void)i; (void)p; return OK; }
int32_t SetLayerTransformMode(uint32_t d, uint32_t i, int32_t t) { (void)d; (void)i; (void)t; return OK; }
int32_t SetLayerCompositionType(uint32_t d, uint32_t i, int32_t t)
{
    (void)d;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s) s->comp_type = t;
    pthread_mutex_unlock(&mtx);
    return OK;
}
int32_t SetLayerBlendType(uint32_t d, uint32_t i, int32_t t) { (void)d; (void)i; (void)t; return OK; }
int32_t SetLayerMaskInfo(uint32_t d, uint32_t i, int32_t m) { (void)d; (void)i; (void)m; return OK; }
int32_t SetLayerColor(uint32_t d, uint32_t i, const void *c) { (void)d; (void)i; (void)c; return OK; }
int32_t SetLayerDirtyRegion(uint32_t d, uint32_t i, const abi_vec *r)
{
    (void)d;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s && r) s->dirty = (int)((const char *)r->e - (const char *)r->b);
    pthread_mutex_unlock(&mtx);
    return OK;
}
int32_t SetLayerVisibleRegion(uint32_t d, uint32_t i, abi_vec *r)
{
    (void)d;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(i);
    if (s && r) s->visible = (int)((const char *)r->e - (const char *)r->b);
    pthread_mutex_unlock(&mtx);
    return OK;
}

int32_t SetLayerBuffer(uint32_t dev, uint32_t id, const void *buffer, int32_t fence)
{
    (void)dev;
    pthread_mutex_lock(&mtx);
    vdi_layer *s = layer_by_id_locked(id);
    int ret;
    if (s) {
        ret = buf_set(&s->buf, buffer, fence, "layer");
    } else {
        /* Unknown id: never happens with the b391 id allocation, but do not
         * fail a HDI call over it.  Count and log the first few. */
        if (unknown_layer_logs++ < 8)
            klog("SetLayerBuffer: unknown id=%u (ignored)", id);
        ret = OK;
    }
    if (ret == OK && buffer && layer_buf_logs < 4 && s) {
        layer_buf_logs++;
        klog("SetLayerBuffer id=%u: stored fd=%d %dx%d stride=%d pitch=%d rows=%d fmt=%d fence=%d%s; present deferred to Commit",
             id, s->buf.fd, s->buf.width, s->buf.height, s->buf.stride,
             s->buf.pitch, s->buf.rows, s->buf.format, s->buf.acquire,
             s->buf.clamped ? " clamped" : "");
    }
    pthread_mutex_unlock(&mtx);
    return ret;
}

int32_t PrepareDisplayLayers(uint32_t dev, bool *needFlush)
{
    (void)dev;
    int n = 0;
    pthread_mutex_lock(&mtx);
    n = layer_count_locked();
    pthread_mutex_unlock(&mtx);
    klog("PrepareDisplayLayers layers=%d -> client", n);
    if (needFlush) *needFlush = true;   /* force client composition */
    return OK;
}

int32_t Commit(uint32_t dev, int32_t *fence)
{
    (void)dev;
    /* The reference VDI returns dup(clientLayer->GetReleaseFenceFd()) here.
     * This VDI scans out with the legacy synchronous SETCRTC, so when Commit
     * returns the frame is already on the CRTC and there is no pending fence:
     * -1 ("no fence") is the honest answer.  HdiOutput then releases the
     * FrameBuffer immediately (hdi_output.cpp CommitAndGetReleaseFence), which
     * is safe for a synchronous flip. */
    if (fence) *fence = -1;
    pthread_mutex_lock(&mtx);
    int ret = present_locked();
    pthread_mutex_unlock(&mtx);
    return ret;
}

int32_t CreateVirtualDisplay(uint32_t a, uint32_t b, int32_t *c, uint32_t *d) { (void)a; (void)b; (void)c; (void)d; return NOT_SUPPORT; }
int32_t DestroyVirtualDisplay(uint32_t a) { (void)a; return NOT_SUPPORT; }
int32_t SetVirtualDisplayBuffer(uint32_t a, const void *b, int32_t c) { (void)a; (void)b; (void)c; return NOT_SUPPORT; }

__attribute__((destructor)) static void vdi_fini(void)
{
    buf_clear(&client_buf);
    for (int i = 0; i < VDI_MAX_LAYERS; i++) {
        if (!g_layers[i].in_use) continue;
        buf_clear(&g_layers[i].buf);
        g_layers[i].in_use = 0;
    }
    if (drm_fd >= 0) {
        if (cur_fb) {
            uint32_t fb = cur_fb;
            ioctl(drm_fd, DRM_IOCTL_RMFB, &fb);
            cur_fb = 0;
        }
        if (flip_pending_fb) {
            uint32_t fb = flip_pending_fb;
            ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &fb);
            flip_pending_fb = 0;
            flip_pending_old = 0;
            flip_pending_seq = 0;
        }
        if (cur_gem) {
            gem_close(cur_gem);
            cur_gem = 0;
        }
        close(drm_fd);
        drm_fd = -1;
    }
}

/* Do not add DisplayComposerImplGetInstance/Release here.
 *
 * The "[load_hdi] do_dlsym failed: Symbol not found: DisplayComposerImplRelease"
 * line names so=/vendor/lib64/libdisplay_composer_service_1.5.z.so: the HDI
 * loader resolves <Module>ImplGetInstance/ImplRelease inside the donor service
 * library, which exports only DisplayComposerImplGetInstance.  The donor tree
 * has no DisplayComposerImplRelease at all, so this lookup fails on the donor
 * device too and is the loader's optional cleanup hook, not a VDI gap.
 * This library is opened by DisplayComposerService::LoadVdiSo (plain dlopen)
 * and consumed through the 40 flat VDI C functions, exactly as the reference
 * pjz110_composer_vdi.cpp does.  Adding a NULL-returning GetInstance here
 * would be worse than omitting it: if any loader path ever picks it up, the
 * service would get a null impl instead of falling back to the C table. */
