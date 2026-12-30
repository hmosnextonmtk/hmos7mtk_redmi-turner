// DRM/KMS atomic scanout probe for the Redmi K Pad (MT6991 / mediatek-drm).
// Pure kernel uapi (no libdrm): pick the connected DSI connector, allocate a
// dumb buffer, create a mode blob and commit atomically with ALLOW_MODESET.
//
//   drm_scanout [hold_seconds] [xrgb_colour]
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

#ifndef DRM_PLANE_TYPE_PRIMARY
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR  2
#define DRM_PLANE_TYPE_OVERLAY 0
#endif

#ifndef DRM_IOCTL_MODE_CREATE_BLOB
struct drm_mode_create_blob_fallback {
    uint64_t data;
    uint32_t length;
    uint32_t blob_id;
};
#define DRM_IOCTL_MODE_CREATE_BLOB DRM_IOWR(0xBD, struct drm_mode_create_blob_fallback)
#endif

static int fd;

struct prop {
    uint32_t id;
    uint64_t value;
    char name[DRM_PROP_NAME_LEN];
};

static int obj_props(uint32_t obj_id, uint32_t obj_type, struct prop **out, int *count)
{
    struct drm_mode_obj_get_properties req;
    memset(&req, 0, sizeof req);
    req.obj_id = obj_id;
    req.obj_type = obj_type;
    if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &req)) return -1;
    uint32_t n = req.count_props;
    uint32_t *ids = calloc(n ? n : 1, 4);
    uint64_t *vals = calloc(n ? n : 1, 8);
    req.props_ptr = (uint64_t)(uintptr_t)ids;
    req.prop_values_ptr = (uint64_t)(uintptr_t)vals;
    if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &req)) { free(ids); free(vals); return -1; }
    struct prop *p = calloc(n ? n : 1, sizeof *p);
    for (uint32_t i = 0; i < n; i++) {
        struct drm_mode_get_property q;
        memset(&q, 0, sizeof q);
        q.prop_id = ids[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &q)) continue;
        p[i].id = ids[i];
        p[i].value = vals[i];
        memcpy(p[i].name, q.name, sizeof p[i].name);
    }
    free(ids); free(vals);
    *out = p; *count = (int)n;
    return 0;
}

static uint32_t find_prop(struct prop *p, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(p[i].name, name)) return p[i].id;
    return 0;
}

static uint64_t prop_value(struct prop *p, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(p[i].name, name)) return p[i].value;
    return 0;
}

static void dump_props(const char *tag, uint32_t id, struct prop *p, int n)
{
    printf("%s %u: %d props:", tag, id, n);
    for (int i = 0; i < n; i++) printf(" %s=%llu", p[i].name, (unsigned long long)p[i].value);
    printf("\n");
}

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
    if (mknod("/dev/dri/card0", S_IFCHR | 0666, makedev(maj, min))) { perror("mknod card0"); return -1; }
    printf("created /dev/dri/card0 = %u:%u\n", maj, min);
    return 0;
}

int main(int argc, char **argv)
{
    int hold = (argc > 1) ? atoi(argv[1]) : 8;
    uint32_t color = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 0) : 0xFF00FF00;

    printf("drm_scanout build v5-db (double-buffer SETCRTC)\n");
    ensure_card0();
    fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open card0"); return 1; }

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) { perror("GETRESOURCES"); return 1; }
    uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, 4);
    uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, 4);
    uint32_t *encs = calloc(res.count_encoders ? res.count_encoders : 1, 4);
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) { perror("GETRESOURCES2"); return 1; }
    printf("crtcs=%u connectors=%u encoders=%u\n", res.count_crtcs, res.count_connectors, res.count_encoders);

    uint32_t conn_id = 0;
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        struct drm_mode_modeinfo *modes = calloc(c.count_modes ? c.count_modes : 1, sizeof *modes);
        uint32_t *cenc = calloc(c.count_encoders ? c.count_encoders : 1, 4);
        uint32_t *cprops = calloc(c.count_props ? c.count_props : 1, 4);
        uint64_t *cvals = calloc(c.count_props ? c.count_props : 1, 8);
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)cenc;
        c.props_ptr = (uint64_t)(uintptr_t)cprops;
        c.prop_values_ptr = (uint64_t)(uintptr_t)cvals;
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) { free(modes); free(cenc); free(cprops); free(cvals); continue; }
        printf("connector %u type %u status %u modes %u\n", c.connector_id, c.connector_type, c.connection, c.count_modes);
        if (c.connection == 1 && c.count_modes > 0 && !conn_id) { conn_id = c.connector_id; mode = modes[0]; }
        free(modes); free(cenc); free(cprops); free(cvals);
    }
    if (!conn_id) { printf("no connected connector\n"); return 1; }
    printf("using connector %u mode %s %ux%u\n", conn_id, mode.name, mode.hdisplay, mode.vdisplay);
    {
        struct drm_mode_get_connector c2;
        memset(&c2, 0, sizeof c2);
        c2.connector_id = conn_id;
        if (!ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c2) && c2.count_encoders) {
            uint32_t *e = calloc(c2.count_encoders, 4);
            uint32_t *pp = calloc(c2.count_props, 4);
            uint64_t *pv = calloc(c2.count_props, 8);
            struct drm_mode_modeinfo *mm = calloc(c2.count_modes, sizeof *mm);
            c2.encoders_ptr = (uint64_t)(uintptr_t)e;
            c2.props_ptr = (uint64_t)(uintptr_t)pp;
            c2.prop_values_ptr = (uint64_t)(uintptr_t)pv;
            c2.modes_ptr = (uint64_t)(uintptr_t)mm;
            if (!ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c2)) {
                printf("connector %u attached encoder=%u encoders=%u:", conn_id, c2.encoder_id, c2.count_encoders);
                for (uint32_t i = 0; i < c2.count_encoders; i++) {
                    struct drm_mode_get_encoder ee;
                    memset(&ee, 0, sizeof ee);
                    ee.encoder_id = e[i];
                    if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &ee)) continue;
                    printf(" [enc %u type %u crtc %u possible 0x%x]", e[i], ee.encoder_type, ee.crtc_id, ee.possible_crtcs);
                }
                printf("\n");
            }
            free(e); free(pp); free(pv); free(mm);
        }
    }

    struct drm_mode_create_dumb cd;
    memset(&cd, 0, sizeof cd);
    cd.width = mode.hdisplay; cd.height = mode.vdisplay; cd.bpp = 32;
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("CREATE_DUMB"); return 1; }
    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof fb);
    fb.width = cd.width; fb.height = cd.height; fb.pitch = cd.pitch; fb.bpp = 32; fb.depth = 24; fb.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb)) { perror("ADDFB"); return 1; }
    struct drm_mode_map_dumb md;
    memset(&md, 0, sizeof md);
    md.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) { perror("MAP_DUMB"); return 1; }
    void *map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
    if (map == MAP_FAILED) { perror("mmap"); return 1; }
    uint32_t *px = map;
    for (uint64_t i = 0; i < cd.size / 4; i++) px[i] = color;
    msync(map, cd.size, MS_SYNC);
    printf("fb %u %ux%u pitch %u colour 0x%08x\n", fb.fb_id, cd.width, cd.height, cd.pitch, color);

    struct drm_mode_create_blob blob;
    memset(&blob, 0, sizeof blob);
    blob.data = (uint64_t)(uintptr_t)&mode;
    blob.length = sizeof mode;
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_BLOB, &blob)) { perror("CREATE_BLOB"); return 1; }
    printf("mode blob %u\n", blob.blob_id);

    struct prop *cprops = NULL; int cn = 0;
    if (obj_props(conn_id, DRM_MODE_OBJECT_CONNECTOR, &cprops, &cn)) { perror("conn props"); return 1; }
    dump_props("connector", conn_id, cprops, cn);
    uint32_t conn_crtc_id = find_prop(cprops, cn, "CRTC_ID");
    printf("connector CRTC_ID prop=%u\n", conn_crtc_id);

    int committed = 0;
    uint32_t active_crtc = 0;
    /* Always dump CRTC properties so we know which API this driver supports. */
    for (uint32_t ci = 0; ci < res.count_crtcs; ci++) {
        struct prop *kp = NULL; int kn = 0;
        if (!obj_props(crtcs[ci], DRM_MODE_OBJECT_CRTC, &kp, &kn)) {
            dump_props("crtc", crtcs[ci], kp, kn);
            free(kp);
        }
    }

    if (!conn_crtc_id) {
        /* no atomic connector binding: fall back to the legacy SETCRTC ioctl,
         * which binds connector+crtc without asking for an encoder id. */
        for (uint32_t ci = 0; ci < res.count_crtcs; ci++) {
            struct drm_mode_crtc set;
            memset(&set, 0, sizeof set);
            set.crtc_id = crtcs[ci];
            set.fb_id = fb.fb_id;
            set.mode = mode;
            set.mode_valid = 1;
            set.count_connectors = 1;
            set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn_id;
            if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set)) {
                printf("legacy SETCRTC crtc %u failed: %s (%d)\n", crtcs[ci], strerror(errno), errno);
            } else {
                printf("legacy SETCRTC crtc %u ok\n", crtcs[ci]);
                active_crtc = crtcs[ci];
                committed = 1;
                break;
            }
        }
        if (committed) goto animate;
        printf("legacy path failed too\n");
        return 2;
    }

    for (uint32_t ci = 0; ci < res.count_crtcs && !committed; ci++) {
        uint32_t crtc_id = crtcs[ci];
        struct prop *kprops = NULL; int kn = 0;
        if (obj_props(crtc_id, DRM_MODE_OBJECT_CRTC, &kprops, &kn)) continue;
        dump_props("crtc", crtc_id, kprops, kn);
        uint32_t p_mode = find_prop(kprops, kn, "MODE_ID");
        uint32_t p_active = find_prop(kprops, kn, "ACTIVE");
        if (!p_mode || !p_active) { free(kprops); continue; }

        struct drm_mode_get_plane_res pres;
        memset(&pres, 0, sizeof pres);
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres)) { free(kprops); continue; }
        uint32_t *planes = calloc(pres.count_planes ? pres.count_planes : 1, 4);
        pres.plane_id_ptr = (uint64_t)(uintptr_t)planes;
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres)) { free(planes); free(kprops); continue; }

        uint32_t plane_id = 0;
        struct prop *pprops = NULL; int pn = 0;
        for (uint32_t pi = 0; pi < pres.count_planes; pi++) {
            struct drm_mode_get_plane pl;
            memset(&pl, 0, sizeof pl);
            pl.plane_id = planes[pi];
            if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &pl)) continue;
            if (!(pl.possible_crtcs & (1u << ci))) continue;
            struct prop *cand = NULL; int ccn = 0;
            if (obj_props(planes[pi], DRM_MODE_OBJECT_PLANE, &cand, &ccn)) continue;
            uint64_t type = prop_value(cand, ccn, "type");
            if (type == DRM_PLANE_TYPE_PRIMARY) {
                dump_props("plane", planes[pi], cand, ccn);
                plane_id = planes[pi]; pprops = cand; pn = ccn; break;
            }
            free(cand);
        }
        free(planes);
        if (!plane_id) { free(kprops); continue; }

        uint32_t p_fb = find_prop(pprops, pn, "FB_ID");
        uint32_t p_pcrtc = find_prop(pprops, pn, "CRTC_ID");
        uint32_t p_srcx = find_prop(pprops, pn, "SRC_X");
        uint32_t p_srcy = find_prop(pprops, pn, "SRC_Y");
        uint32_t p_srcw = find_prop(pprops, pn, "SRC_W");
        uint32_t p_srch = find_prop(pprops, pn, "SRC_H");
        uint32_t p_crtcx = find_prop(pprops, pn, "CRTC_X");
        uint32_t p_crtcy = find_prop(pprops, pn, "CRTC_Y");
        uint32_t p_crtcw = find_prop(pprops, pn, "CRTC_W");
        uint32_t p_crtch = find_prop(pprops, pn, "CRTC_H");
        if (!p_fb || !p_pcrtc || !p_srcw || !p_crtcw) { free(kprops); free(pprops); continue; }

        uint32_t objs[3] = { conn_id, crtc_id, plane_id };
        uint32_t counts[3] = { 1, 2, 10 };
        uint32_t props[13] = {
            conn_crtc_id,
            p_mode, p_active,
            p_fb, p_pcrtc, p_srcx, p_srcy, p_srcw, p_srch, p_crtcx, p_crtcy, p_crtcw, p_crtch
        };
        uint64_t vals[13] = {
            crtc_id,
            blob.blob_id, 1,
            fb.fb_id, crtc_id,
            0, 0, ((uint64_t)mode.hdisplay) << 16, ((uint64_t)mode.vdisplay) << 16,
            0, 0, mode.hdisplay, mode.vdisplay
        };
        struct drm_mode_atomic at;
        memset(&at, 0, sizeof at);
        at.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
        at.count_objs = 3;
        at.objs_ptr = (uint64_t)(uintptr_t)objs;
        at.count_props_ptr = (uint64_t)(uintptr_t)counts;
        at.props_ptr = (uint64_t)(uintptr_t)props;
        at.prop_values_ptr = (uint64_t)(uintptr_t)vals;
        if (ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &at)) {
            printf("crtc %u atomic failed: %s (%d)\n", crtc_id, strerror(errno), errno);
        } else {
            printf("crtc %u atomic ok (plane %u fb %u)\n", crtc_id, plane_id, fb.fb_id);
            active_crtc = crtc_id;
            committed = 1;
        }
        free(kprops); free(pprops);
    }
    if (!committed) { printf("all crtc attempts failed\n"); return 2; }
animate:
    printf("holding %ds (double-buffer SETCRTC animation)\n", hold);

    /* Second frame buffer: legacy drivers refresh reliably through SETCRTC,
     * while page flips need a clean atomic state that this kernel lacks. */
    struct drm_mode_create_dumb cd2;
    memset(&cd2, 0, sizeof cd2);
    cd2.width = cd.width; cd2.height = cd.height; cd2.bpp = 32;
    struct drm_mode_fb_cmd fb2;
    memset(&fb2, 0, sizeof fb2);
    struct drm_mode_map_dumb md2;
    memset(&md2, 0, sizeof md2);
    uint32_t *buf2 = NULL;
    if (!ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd2)) {
        fb2.width = cd2.width; fb2.height = cd2.height; fb2.pitch = cd2.pitch;
        fb2.bpp = 32; fb2.depth = 24; fb2.handle = cd2.handle;
        md2.handle = cd2.handle;
        if (!ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb2) &&
            !ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md2)) {
            void *m2 = mmap(NULL, cd2.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md2.offset);
            if (m2 != MAP_FAILED) buf2 = m2;
        }
    }
    printf("second fb: %u (buf %s)\n", fb2.fb_id, buf2 ? "ok" : "unavailable");

    int fails = 0;
    for (int t = 0; t < hold; t++) {
        int use_second = (t & 1) && buf2;
        uint32_t *buf = use_second ? buf2 : map;
        uint32_t fb_id = use_second ? fb2.fb_id : fb.fb_id;
        uint64_t size = use_second ? cd2.size : cd.size;
        uint32_t c = (t & 1) ? 0xFF0000FFu : 0xFF00FF00u; /* red / green */
        for (uint64_t i = 0; i < size / 4; i++) buf[i] = c;
        msync(buf, size, MS_SYNC);

        struct drm_mode_crtc set2;
        memset(&set2, 0, sizeof set2);
        set2.crtc_id = active_crtc;
        set2.fb_id = fb_id;
        set2.mode = mode;
        set2.mode_valid = 1;
        set2.count_connectors = 1;
        set2.set_connectors_ptr = (uint64_t)(uintptr_t)&conn_id;
        if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set2)) {
            fails++;
            if (fails <= 3) printf("refresh %d failed: %s (%d)\n", t, strerror(errno), errno);
        }
        usleep(500000);
    }
    printf("animation done, refresh failures=%d\n", fails);
    printf("done\n");
    return 0;
}
