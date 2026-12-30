// Minimal DRM/KMS scanout probe (kernel uapi only, no libdrm).
// Draws a solid colour on the panel via the legacy SETCRTC path.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

static int fd;

static int get_res(struct drm_mode_card_res *out, uint32_t **crtcs, uint32_t **conns, uint32_t **encs)
{
    memset(out, 0, sizeof *out);
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, out)) { perror("GETRESOURCES"); return -1; }
    *crtcs = calloc(out->count_crtcs ? out->count_crtcs : 1, 4);
    *conns = calloc(out->count_connectors ? out->count_connectors : 1, 4);
    *encs  = calloc(out->count_encoders ? out->count_encoders : 1, 4);
    out->crtc_id_ptr = (uint64_t)(uintptr_t)*crtcs;
    out->connector_id_ptr = (uint64_t)(uintptr_t)*conns;
    out->encoder_id_ptr = (uint64_t)(uintptr_t)*encs;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, out)) { perror("GETRESOURCES2"); return -1; }
    return 0;
}

/* Android creates /dev nodes from ueventd, which is not running in the
 * first-stage context: build the DRM node ourselves from sysfs. */
static int ensure_card0(void)
{
    struct stat st;
    if (!stat("/dev/dri/card0", &st)) return 0;
    mkdir("/dev/dri", 0755);
    int f = open("/sys/class/drm/card0/dev", O_RDONLY | O_CLOEXEC);
    if (f < 0) { perror("open sysfs card0/dev"); return -1; }
    char b[64] = {0};
    ssize_t n = read(f, b, sizeof b - 1);
    close(f);
    if (n <= 0) { printf("card0 dev file empty\n"); return -1; }
    unsigned maj, min;
    if (sscanf(b, "%u:%u", &maj, &min) != 2) { printf("bad dev string '%s'\n", b); return -1; }
    if (mknod("/dev/dri/card0", S_IFCHR | 0666, makedev(maj, min))) {
        perror("mknod card0");
        return -1;
    }
    printf("created /dev/dri/card0 = %u:%u\n", maj, min);
    return 0;
}

int main(int argc, char **argv)
{
    int hold = (argc > 1) ? atoi(argv[1]) : 10;
    uint32_t color = 0xFFFF0000; /* XRGB8888 = blue in little endian */
    if (argc > 2) color = (uint32_t)strtoul(argv[2], NULL, 0);

    ensure_card0();
    fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open card0"); return 1; }
    printf("card0 opened\n");

    struct drm_mode_card_res res;
    uint32_t *crtcs = NULL, *conns = NULL, *encs = NULL;
    if (get_res(&res, &crtcs, &conns, &encs)) return 1;
    printf("crtcs=%u connectors=%u encoders=%u\n", res.count_crtcs, res.count_connectors, res.count_encoders);

    uint32_t chosen_conn = 0, chosen_enc = 0, chosen_crtc = 0;
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);

    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) { perror("GETCONNECTOR"); continue; }
        struct drm_mode_modeinfo *modes = calloc(c.count_modes ? c.count_modes : 1, sizeof *modes);
        uint32_t *cenc = calloc(c.count_encoders ? c.count_encoders : 1, 4);
        uint32_t *cprops = calloc(c.count_props ? c.count_props : 1, 4);
        uint64_t *cvals = calloc(c.count_props ? c.count_props : 1, 8);
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)cenc;
        c.props_ptr = (uint64_t)(uintptr_t)cprops;
        c.prop_values_ptr = (uint64_t)(uintptr_t)cvals;
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) { perror("GETCONNECTOR2"); free(modes); free(cenc); continue; }
        printf("connector %u type %u status %u modes %u\n", c.connector_id, c.connector_type, c.connection, c.count_modes);
        if (c.connection == 1 && c.count_modes > 0 && !chosen_conn) {
            chosen_conn = c.connector_id;
            chosen_enc = c.encoder_id;
            mode = modes[0];
        }
        free(modes); free(cenc); free(cprops); free(cvals);
    }
    if (!chosen_conn) { printf("no connected connector\n"); return 1; }
    printf("connector=%u encoder=%u mode=%s %ux%u\n", chosen_conn, chosen_enc, mode.name, mode.hdisplay, mode.vdisplay);

    struct drm_mode_get_encoder enc;
    memset(&enc, 0, sizeof enc);
    enc.encoder_id = chosen_enc;
    if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc)) { perror("GETENCODER"); return 1; }
    int idx = -1;
    for (uint32_t i = 0; i < res.count_crtcs; i++)
        if (enc.possible_crtcs & (1u << i)) { idx = (int)i; break; }
    if (idx < 0) { printf("no crtc\n"); return 1; }
    chosen_crtc = crtcs[idx];
    printf("crtc=%u (possible_crtcs=0x%x)\n", chosen_crtc, enc.possible_crtcs);

    struct drm_mode_create_dumb cd;
    memset(&cd, 0, sizeof cd);
    cd.width = mode.hdisplay; cd.height = mode.vdisplay; cd.bpp = 32;
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("CREATE_DUMB"); return 1; }
    printf("dumb handle=%u pitch=%u size=%llu\n", cd.handle, cd.pitch, (unsigned long long)cd.size);

    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof fb);
    fb.width = cd.width; fb.height = cd.height; fb.pitch = cd.pitch; fb.bpp = 32; fb.depth = 24;
    fb.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb)) { perror("ADDFB"); return 1; }
    printf("fb_id=%u\n", fb.fb_id);

    struct drm_mode_map_dumb md;
    memset(&md, 0, sizeof md);
    md.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) { perror("MAP_DUMB"); return 1; }
    void *map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
    if (map == MAP_FAILED) { perror("mmap"); return 1; }
    uint32_t *px = map;
    for (uint64_t i = 0; i < cd.size / 4; i++) px[i] = color;
    msync(map, cd.size, MS_SYNC);
    printf("filled 0x%08x\n", color);

    struct drm_mode_crtc set;
    memset(&set, 0, sizeof set);
    set.crtc_id = chosen_crtc;
    set.fb_id = fb.fb_id;
    set.mode = mode;
    set.mode_valid = 1;
    set.count_connectors = 1;
    set.set_connectors_ptr = (uint64_t)(uintptr_t)&chosen_conn;
    if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set)) {
        printf("SETCRTC failed: %s (errno %d)\n", strerror(errno), errno);
        return 2;
    }
    printf("SETCRTC ok, holding %ds\n", hold);
    fflush(stdout);
    sleep(hold);
    printf("done\n");
    return 0;
}
