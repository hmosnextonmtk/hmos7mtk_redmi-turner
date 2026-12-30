// libdisplay_composer_vdi_impl.z.so replacement for the Redmi K Pad.
//
// HarmonyOS 7's composer_host dlopens this library and drives it through the
// flat C symbols exported by the VDI. The donor (Kirin) implementation talks to
// Kirin display hardware; this one drives the media/MTK KMS through the legacy
// DRM interface (the only one this kernel exposes: no atomic properties, no
// fbdev).
//
// Composition strategy: client composition only. render_service draws the whole
// frame into the client target buffer, we import it as a DRM framebuffer and
// present it with DRM_IOCTL_MODE_SETCRTC. That matches what the panel needs and
// avoids depending on plane/atomic support we do not have.
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/mman.h>
#include <time.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

#ifndef DRM_IOCTL_RMFB
#define DRM_IOCTL_RMFB DRM_IOWR(0xBB, unsigned int)
#endif

#ifndef DRM_IOCTL_MODE_CREATE_BLOB
struct drm_mode_create_blob_fallback { uint64_t data; uint32_t length; uint32_t blob_id; };
#define DRM_IOCTL_MODE_CREATE_BLOB DRM_IOWR(0xBD, struct drm_mode_create_blob_fallback)
#endif

namespace {

constexpr int32_t OK = 0;
constexpr int32_t FAIL = -1;
constexpr int32_t PARAM_ERR = -2;
constexpr int32_t NOT_SUPPORT = -3;

int drm_fd = -1;
uint32_t conn_id = 0, crtc_id = 0;
struct drm_mode_modeinfo mode;
int panel_w = 0, panel_h = 0;
uint32_t cur_fb = 0;        /* fb currently scanned out */
uint32_t cur_gem = 0;
int client_fd = -1;
int bw = 0, bh = 0, bstride = 0, bformat = 0;
bool power_on = true;
uint32_t backlight = 128;

pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

void klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void klog(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char line[600];
        int n = snprintf(line, sizeof line, "harmony-composer: %s\n", buf);
        if (write(fd, line, n) < 0) { /* best effort */ }
        close(fd);
    }
}

int ensure_card0()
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

int find_display()
{
    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return -1;
    uint32_t *crtcs = (uint32_t *)calloc(res.count_crtcs ? res.count_crtcs : 1, 4);
    uint32_t *conns = (uint32_t *)calloc(res.count_connectors ? res.count_connectors : 1, 4);
    uint32_t *encs = (uint32_t *)calloc(res.count_encoders ? res.count_encoders : 1, 4);
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return -1;
    if (!res.count_crtcs || !res.count_connectors) return -1;

    for (uint32_t i = 0; i < res.count_connectors && !conn_id; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        struct drm_mode_modeinfo *modes = (struct drm_mode_modeinfo *)calloc(c.count_modes ? c.count_modes : 1, sizeof *modes);
        uint32_t *ce = (uint32_t *)calloc(c.count_encoders ? c.count_encoders : 1, 4);
        uint32_t *cp = (uint32_t *)calloc(c.count_props ? c.count_props : 1, 4);
        uint64_t *cv = (uint64_t *)calloc(c.count_props ? c.count_props : 1, 8);
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)ce;
        c.props_ptr = (uint64_t)(uintptr_t)cp;
        c.prop_values_ptr = (uint64_t)(uintptr_t)cv;
        if (!ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) && c.connection == 1 && c.count_modes) {
            conn_id = c.connector_id;
            mode = modes[0];
        }
        free(modes); free(ce); free(cp); free(cv);
    }
    if (!conn_id) { free(crtcs); free(conns); free(encs); return -1; }
    crtc_id = crtcs[0];
    panel_w = mode.hdisplay; panel_h = mode.vdisplay;
    free(crtcs); free(conns); free(encs);
    klog("display conn=%u crtc=%u mode=%s %dx%d", conn_id, crtc_id, mode.name, panel_w, panel_h);
    return 0;
}

/* The BufferHandle layout differs between HarmonyOS builds, so discover the
 * fields instead of trusting an offset: the backing fd is the only int32 in the
 * struct that PRIME can import, and the geometry follows from the panel mode. */
bool import_buffer(const void *handle, uint32_t *out_fb, uint32_t *out_gem)
{
    const int32_t *w = (const int32_t *)handle;
    int fd = -1;
    for (int i = 0; i < 14; i++) {
        int cand = w[i];
        if (cand < 0 || cand > 4095) continue;
        struct drm_prime_handle ph;
        memset(&ph, 0, sizeof ph);
        ph.fd = cand;
        if (ioctl(drm_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph)) continue;
        fd = cand;
        *out_gem = ph.handle;
        break;
    }
    if (fd < 0) { klog("import: no dma-buf fd found in handle"); return false; }

    int width = 0, height = 0, stride = 0;
    for (int i = 0; i < 14; i++) {
        if (w[i] == panel_w) width = w[i];
        if (w[i] == panel_h) height = w[i];
        if (w[i] > panel_w * 4 - 64 && w[i] < panel_w * 4 + 64) stride = w[i];
    }
    if (!width || !height) { klog("import: geometry not found"); { struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = *out_gem; ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc); } return false; }
    if (!stride) stride = width * 4;

    uint32_t fourcc = DRM_FORMAT_XRGB8888;
    uint32_t handles[4] = { *out_gem, 0, 0, 0 };
    uint32_t pitches[4] = { (uint32_t)stride, 0, 0, 0 };
    uint32_t offsets[4] = { 0, 0, 0, 0 };
    struct drm_mode_fb_cmd2 fbc;
    memset(&fbc, 0, sizeof fbc);
    fbc.width = width; fbc.height = height; fbc.pixel_format = fourcc;
    fbc.flags = 0;
    memcpy(fbc.handles, handles, sizeof handles);
    memcpy(fbc.pitches, pitches, sizeof pitches);
    memcpy(fbc.offsets, offsets, sizeof offsets);
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &fbc)) {
        klog("ADDFB2 failed: %s", strerror(errno));
        { struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = *out_gem; ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc); }
        return false;
    }
    *out_fb = fbc.fb_id;
    return true;
}

int present_buffer(const void *handle)
{
    uint32_t fb = 0, gem = 0;
    if (!import_buffer(handle, &fb, &gem)) return FAIL;

    struct drm_mode_crtc set;
    memset(&set, 0, sizeof set);
    set.crtc_id = crtc_id;
    set.fb_id = fb;
    set.mode = mode;
    set.mode_valid = 1;
    set.count_connectors = 1;
    set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn_id;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &set)) {
        klog("SETCRTC failed: %s", strerror(errno));
        ioctl(drm_fd, DRM_IOCTL_RMFB, &fb);
        { struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = gem; ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc); }
        return FAIL;
    }
    if (cur_fb) ioctl(drm_fd, DRM_IOCTL_RMFB, &cur_fb);
    if (cur_gem) { struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = cur_gem; ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc); }
    cur_fb = fb; cur_gem = gem;
    return OK;
}

/* ---------- vblank ---------- */
void (*vblank_cb)(uint32_t, uint64_t, void *) = nullptr;
void *vblank_data = nullptr;
volatile bool vblank_enabled = false;
volatile bool vblank_run = true;

void *vblank_thread(void *)
{
    struct timespec ts = { 0, 16666666 };
    while (vblank_run) {
        nanosleep(&ts, nullptr);
        if (vblank_enabled && vblank_cb) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t ns = (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
            vblank_cb(0, ns, vblank_data);
        }
    }
    return nullptr;
}

pthread_t vblank_tid;
bool vblank_started = false;

}  // namespace

/* ---------- OHOS types (libc++ layout) ---------- */
#include <string>
#include <vector>

struct PropertyObject { std::string name; uint32_t propId; uint64_t value; };
struct DisplayCapability {
    std::string name;
    int32_t type;
    uint32_t phyWidth, phyHeight, supportLayers, virtualDispCount;
    bool supportWriteBack;
    uint32_t propertyCount;
    std::vector<PropertyObject> props;
};
struct DisplayModeInfo { int32_t width; int32_t height; uint32_t freshRate; int32_t id; } __attribute__((aligned(8)));
struct IRect { int32_t x, y, w, h; };
struct LayerAlpha { bool enGlobalAlpha; bool enPixelAlpha; uint8_t globalAlpha; uint8_t gAlpha; };
struct LayerInfo { int32_t width, height, type, bpp, pixFormat; } __attribute__((aligned(8)));

using HotPlugCb = void (*)(uint32_t, bool, void *);
using VBlankCb = void (*)(uint32_t, uint64_t, void *);

/* ---------- exported VDI ---------- */
extern "C" {

int32_t InitDisplay(uint32_t dev)
{
    (void)dev;
    pthread_mutex_lock(&lock);
    if (drm_fd >= 0) { pthread_mutex_unlock(&lock); return OK; }
    ensure_card0();
    drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (drm_fd < 0) { klog("open card0: %s", strerror(errno)); pthread_mutex_unlock(&lock); return FAIL; }
    if (find_display()) { klog("display discovery failed"); close(drm_fd); drm_fd = -1; pthread_mutex_unlock(&lock); return FAIL; }
    if (!vblank_started) { vblank_started = true; pthread_create(&vblank_tid, nullptr, vblank_thread, nullptr); }
    klog("InitDisplay ok");
    pthread_mutex_unlock(&lock);
    return OK;
}

int32_t DeinitDisplay(uint32_t dev)
{
    (void)dev;
    klog("DeinitDisplay");
    return OK;
}

int32_t RegHotPlugCallback(HotPlugCb cb, void *data)
{
    klog("RegHotPlugCallback");
    if (cb) cb(0, true, data);
    return OK;
}

int32_t GetDisplayCapability(uint32_t dev, DisplayCapability *info)
{
    (void)dev;
    if (!info) return PARAM_ERR;
    klog("GetDisplayCapability");
    info->name = "kpad_dsi";
    info->type = 10;                  /* donor's internal panel */
    info->phyWidth = panel_w ? panel_w : 1880;
    info->phyHeight = panel_h ? panel_h : 3008;
    info->supportLayers = 1;
    info->virtualDispCount = 0;
    info->supportWriteBack = false;
    info->propertyCount = 0;
    return OK;
}

int32_t GetDisplaySupportedModes(uint32_t dev, std::vector<DisplayModeInfo> *modes)
{
    (void)dev;
    klog("GetDisplaySupportedModes");
    if (!modes) return PARAM_ERR;
    DisplayModeInfo m { panel_w ? panel_w : 1880, panel_h ? panel_h : 3008, 60, 0 };
    modes->assign(1, m);
    return OK;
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
    *status = power_on ? 1 : 0;
    return OK;
}

int32_t SetDisplayPowerStatus(uint32_t dev, int32_t status)
{
    (void)dev;
    klog("SetDisplayPowerStatus %d", status);
    power_on = (status == 1);
    return OK;
}

int32_t GetDisplayBacklight(uint32_t dev, uint32_t *level)
{
    (void)dev;
    if (!level) return PARAM_ERR;
    *level = backlight;
    return OK;
}

int32_t SetDisplayBacklight(uint32_t dev, uint32_t level)
{
    (void)dev;
    klog("SetDisplayBacklight %u", level);
    backlight = level;
    return OK;
}

int32_t GetDisplayProperty(uint32_t a, uint32_t b, uint64_t *c) { (void)a; (void)b; (void)c; return NOT_SUPPORT; }
int32_t SetDisplayProperty(uint32_t a, uint32_t b, uint64_t c) { (void)a; (void)b; (void)c; return NOT_SUPPORT; }

int32_t SetDisplayClientBuffer(uint32_t dev, const void *buffer, int32_t fence)
{
    (void)dev; (void)fence;
    pthread_mutex_lock(&lock);
    if (buffer) {
        const int32_t *w = (const int32_t *)buffer;
        klog("SetDisplayClientBuffer words: %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13]);
        if (present_buffer(buffer) != OK) { pthread_mutex_unlock(&lock); return FAIL; }
    }
    pthread_mutex_unlock(&lock);
    return OK;
}

int32_t SetDisplayClientCrop(uint32_t dev, const IRect *rect) { (void)dev; (void)rect; return OK; }
int32_t SetDisplayClientDamage(uint32_t dev, std::vector<IRect> *rects) { (void)dev; (void)rects; return OK; }

int32_t SetDisplayVsyncEnabled(uint32_t dev, bool enabled)
{
    (void)dev;
    klog("SetDisplayVsyncEnabled %d", (int)enabled);
    vblank_enabled = enabled;
    return OK;
}

int32_t RegDisplayVBlankCallback(uint32_t dev, VBlankCb cb, void *data)
{
    (void)dev;
    klog("RegDisplayVBlankCallback");
    vblank_cb = cb;
    vblank_data = data;
    return OK;
}

int32_t GetDisplayCompChange(uint32_t dev, std::vector<uint32_t> *layers, std::vector<int32_t> *types)
{
    (void)dev;
    if (layers) layers->clear();
    if (types) types->clear();
    return OK;
}

int32_t GetDisplayReleaseFence(uint32_t dev, std::vector<uint32_t> *layers, std::vector<int32_t> *fences)
{
    (void)dev;
    if (layers) layers->clear();
    if (fences) fences->clear();
    return OK;
}

int32_t CreateLayer(uint32_t dev, const LayerInfo *info, uint32_t *id)
{
    (void)dev;
    klog("CreateLayer %dx%d type=%d", info ? info->width : -1, info ? info->height : -1, info ? info->type : -1);
    if (id) *id = 1;
    return OK;
}

int32_t DestroyLayer(uint32_t dev, uint32_t id) { (void)dev; (void)id; return OK; }
int32_t SetLayerAlpha(uint32_t d, uint32_t i, const LayerAlpha *a) { (void)d; (void)i; (void)a; return OK; }
int32_t SetLayerRegion(uint32_t d, uint32_t i, const IRect *r) { (void)d; (void)i; (void)r; return OK; }
int32_t SetLayerCrop(uint32_t d, uint32_t i, const IRect *r) { (void)d; (void)i; (void)r; return OK; }
int32_t SetLayerZorder(uint32_t d, uint32_t i, uint32_t z) { (void)d; (void)i; (void)z; return OK; }
int32_t SetLayerPreMulti(uint32_t d, uint32_t i, bool p) { (void)d; (void)i; (void)p; return OK; }
int32_t SetLayerTransformMode(uint32_t d, uint32_t i, int32_t t) { (void)d; (void)i; (void)t; return OK; }
int32_t SetLayerCompositionType(uint32_t d, uint32_t i, int32_t t) { (void)d; (void)i; (void)t; return OK; }
int32_t SetLayerBlendType(uint32_t d, uint32_t i, int32_t t) { (void)d; (void)i; (void)t; return OK; }
int32_t SetLayerMaskInfo(uint32_t d, uint32_t i, int32_t m) { (void)d; (void)i; (void)m; return OK; }
int32_t SetLayerColor(uint32_t d, uint32_t i, const void *c) { (void)d; (void)i; (void)c; return OK; }
int32_t SetLayerDirtyRegion(uint32_t d, uint32_t i, const std::vector<IRect> *r) { (void)d; (void)i; (void)r; return OK; }
int32_t SetLayerVisibleRegion(uint32_t d, uint32_t i, std::vector<IRect> *r) { (void)d; (void)i; (void)r; return OK; }

int32_t SetLayerBuffer(uint32_t dev, uint32_t id, const void *buffer, int32_t fence)
{
    (void)dev; (void)fence;
    pthread_mutex_lock(&lock);
    klog("SetLayerBuffer id=%u", id);
    if (buffer) present_buffer(buffer);
    pthread_mutex_unlock(&lock);
    return OK;
}

int32_t PrepareDisplayLayers(uint32_t dev, bool *needFlush)
{
    (void)dev;
    klog("PrepareDisplayLayers");
    if (needFlush) *needFlush = true;   /* client composition only */
    return OK;
}

int32_t Commit(uint32_t dev, int32_t *fence)
{
    (void)dev;
    if (fence) *fence = -1;
    return OK;
}

int32_t CreateVirtualDisplay(uint32_t a, uint32_t b, int32_t *c, uint32_t *d) { (void)a; (void)b; (void)c; (void)d; return NOT_SUPPORT; }
int32_t DestroyVirtualDisplay(uint32_t a) { (void)a; return NOT_SUPPORT; }
int32_t SetVirtualDisplayBuffer(uint32_t a, const void *b, int32_t c) { (void)a; (void)b; (void)c; return NOT_SUPPORT; }

}  // extern "C"
