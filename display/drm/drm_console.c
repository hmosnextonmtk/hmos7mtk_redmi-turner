// drm_console: draw the kernel log onto the K Pad's panel through legacy KMS.
//
//   drm_console [seconds]
//
// Why: the panel on MT6991 is only reachable through the legacy DRM interface
// (no atomic properties, no fbdev). This program owns crtc 116, keeps two dumb
// buffers and re-submits them with SETCRTC, which is the only refresh path this
// kernel supports. Text comes from /dev/kmsg so it doubles as an on-screen
// boot console while HarmonyOS initialises.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include "font8x16.h"

#ifndef DRM_IOCTL_MODE_CREATE_BLOB
struct drm_mode_create_blob_fallback { uint64_t data; uint32_t length; uint32_t blob_id; };
#define DRM_IOCTL_MODE_CREATE_BLOB DRM_IOWR(0xBD, struct drm_mode_create_blob_fallback)
#endif

#define MAXCOLS 235
#define MAXROWS 188
#define MAXLINES 200
#define LINELEN 512

static int drmfd;
static unsigned char *fb[2];
static size_t fb_size;
static uint32_t fb_id[2];
static uint32_t active_crtc;
static struct drm_mode_modeinfo gmode;
static uint32_t gconn;
static int width, height, pitch;
static char lines[MAXLINES][LINELEN];
static int line_count;
static int scroll_top;

static void put_px(unsigned char *b, int x, int y, uint32_t c)
{
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    *(uint32_t *)(b + (size_t)y * pitch + (size_t)x * 4) = c;
}

static void draw_char(unsigned char *b, int x0, int y0, char ch, int scale, uint32_t fg)
{
    int idx = (unsigned char)ch;
    if (idx < 32 || idx > 126) idx = '?';
    const unsigned char *g = font8x16[idx - 32];
    for (int y = 0; y < 16; y++) {
        unsigned char bits = g[y];
        for (int x = 0; x < 8; x++) {
            if (!(bits & (1 << (7 - x)))) continue;
            for (int dy = 0; dy < scale; dy++)
                for (int dx = 0; dx < scale; dx++)
                    put_px(b, x0 + x * scale + dx, y0 + y * scale + dy, fg);
        }
    }
}

static void render(unsigned char *b, const char *status)
{
    const uint32_t bg = 0xFF101010, fg = 0xFFE0E0E0, hdr = 0xFF6ECB3E;
    for (size_t i = 0; i < fb_size / 4; i++) ((uint32_t *)b)[i] = bg;

    const int scale = 2;               /* 16x32 per cell */
    const int cw = 8 * scale, ch = 16 * scale;
    int cols = width / cw, rows = height / ch - 2;

    /* header */
    char head[LINELEN];
    snprintf(head, sizeof head, "%s", status ? status : "");
    for (int i = 0; head[i] && i < cols; i++) draw_char(b, i * cw, 0, head[i], scale, hdr);
    for (int i = 0; i < cols; i++) draw_char(b, i * cw, ch, '-', scale, hdr);

    int first = line_count > rows ? line_count - rows : 0;
    if (scroll_top > 0 && scroll_top < first) first = scroll_top;
    for (int r = 0; r < rows && first + r < line_count; r++) {
        const char *s = lines[first + r];
        for (int i = 0; s[i] && i < cols; i++) {
            if (s[i] == '\\') continue;
            draw_char(b, i * cw, (r + 2) * ch, s[i], scale, fg);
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

static int setup_drm(void)
{
    if (ensure_card0()) return -1;
    drmfd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (drmfd < 0) return -1;

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (ioctl(drmfd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return -1;
    uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, 4);
    uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, 4);
    uint32_t *encs = calloc(res.count_encoders ? res.count_encoders : 1, 4);
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
    if (ioctl(drmfd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return -1;
    if (!res.count_crtcs || !res.count_connectors) return -1;

    gconn = 0;
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (ioctl(drmfd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        struct drm_mode_modeinfo *modes = calloc(c.count_modes ? c.count_modes : 1, sizeof *modes);
        uint32_t *ce = calloc(c.count_encoders ? c.count_encoders : 1, 4);
        uint32_t *cp = calloc(c.count_props ? c.count_props : 1, 4);
        uint64_t *cv = calloc(c.count_props ? c.count_props : 1, 8);
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)ce;
        c.props_ptr = (uint64_t)(uintptr_t)cp;
        c.prop_values_ptr = (uint64_t)(uintptr_t)cv;
        if (!ioctl(drmfd, DRM_IOCTL_MODE_GETCONNECTOR, &c) && c.connection == 1 && c.count_modes) {
            gconn = c.connector_id; gmode = modes[0];
        }
        free(modes); free(ce); free(cp); free(cv);
        if (gconn) break;
    }
    if (!gconn) return -1;
    width = gmode.hdisplay; height = gmode.vdisplay;

    for (int i = 0; i < 2; i++) {
        struct drm_mode_create_dumb cd;
        memset(&cd, 0, sizeof cd);
        cd.width = width; cd.height = height; cd.bpp = 32;
        if (ioctl(drmfd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) return -1;
        struct drm_mode_fb_cmd fbcmd;
        memset(&fbcmd, 0, sizeof fbcmd);
        fbcmd.width = cd.width; fbcmd.height = cd.height; fbcmd.pitch = cd.pitch;
        fbcmd.bpp = 32; fbcmd.depth = 24; fbcmd.handle = cd.handle;
        if (ioctl(drmfd, DRM_IOCTL_MODE_ADDFB, &fbcmd)) return -1;
        struct drm_mode_map_dumb md;
        memset(&md, 0, sizeof md);
        md.handle = cd.handle;
        if (ioctl(drmfd, DRM_IOCTL_MODE_MAP_DUMB, &md)) return -1;
        void *m = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, drmfd, md.offset);
        if (m == MAP_FAILED) return -1;
        fb[i] = m; fb_size = cd.size; fb_id[i] = fbcmd.fb_id; pitch = cd.pitch;
        if (i == 0) {
            struct drm_mode_crtc set;
            memset(&set, 0, sizeof set);
            set.crtc_id = crtcs[0]; set.fb_id = fbcmd.fb_id; set.mode = gmode;
            set.mode_valid = 1; set.count_connectors = 1;
            set.set_connectors_ptr = (uint64_t)(uintptr_t)&gconn;
            if (ioctl(drmfd, DRM_IOCTL_MODE_SETCRTC, &set)) {
                for (uint32_t k = 1; k < res.count_crtcs; k++) {
                    memset(&set, 0, sizeof set);
                    set.crtc_id = crtcs[k]; set.fb_id = fbcmd.fb_id; set.mode = gmode;
                    set.mode_valid = 1; set.count_connectors = 1;
                    set.set_connectors_ptr = (uint64_t)(uintptr_t)&gconn;
                    if (!ioctl(drmfd, DRM_IOCTL_MODE_SETCRTC, &set)) { active_crtc = crtcs[k]; break; }
                }
            } else {
                active_crtc = crtcs[0];
            }
        }
    }
    return active_crtc ? 0 : -1;
}

static void present(int which)
{
    struct drm_mode_crtc set;
    memset(&set, 0, sizeof set);
    set.crtc_id = active_crtc;
    set.fb_id = fb_id[which ? 1 : 0];
    set.mode = gmode;
    set.mode_valid = 1;
    set.count_connectors = 1;
    set.set_connectors_ptr = (uint64_t)(uintptr_t)&gconn;
    ioctl(drmfd, DRM_IOCTL_MODE_SETCRTC, &set);
}

static void add_line(const char *s)
{
    if (line_count >= MAXLINES) {
        memmove(lines, lines + 1, sizeof lines - LINELEN);
        line_count = MAXLINES - 1;
    }
    strncpy(lines[line_count], s, LINELEN - 1);
    lines[line_count][LINELEN - 1] = 0;
    line_count++;
}

int main(int argc, char **argv)
{
    int seconds = (argc > 1) ? atoi(argv[1]) : 3600;
    if (setup_drm()) { fprintf(stderr, "drm_console: setup failed: %s\n", strerror(errno)); return 1; }

    int kmsg = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    char buf[4096];
    time_t start = time(NULL);
    int cur = 0;
    time_t last = 0;

    add_line("drm_console: panel owned by DSU bridge (legacy KMS, crtc active)");
    add_line("HarmonyOS boot console - kernel log mirrored below");
    add_line("---");

    for (;;) {
        time_t now = time(NULL);
        if ((int)(now - start) > seconds) break;

        if (kmsg >= 0) {
            for (int i = 0; i < 64; i++) {
                ssize_t n = read(kmsg, buf, sizeof buf - 1);
                if (n <= 0) break;
                buf[n] = 0;
                char *semi = strchr(buf, ';');
                char *msg = semi ? semi + 1 : buf;
                char *nl = strchr(msg, '\n');
                if (nl) *nl = 0;
                add_line(msg);
            }
        }
        if (now != last) {
            char status[160];
            struct tm tm;
            localtime_r(&now, &tm);
            snprintf(status, sizeof status, "K Pad / HarmonyOS DSU  %02d:%02d:%02d  lines:%d",
                     tm.tm_hour, tm.tm_min, tm.tm_sec, line_count);
            render(fb[cur], status);
            present(cur);
            cur ^= 1;
            last = now;
        }
        usleep(200000);
    }
    return 0;
}
