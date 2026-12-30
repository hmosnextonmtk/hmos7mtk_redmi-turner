// Minimal DRM/KMS scanout probe (kernel uapi only, no libdrm).
// Draws a solid colour on the panel via the legacy SETCRTC path.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <signal.h>
#include <sys/wait.h>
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

/* Once our buffer is on screen the kernel-log painter is no longer needed and
 * would fight us for the CRTC, so stop it. */
static void stop_console(void)
{
    DIR *d = opendir("/proc");
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        char path[64], comm[64] = "";
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        int f = open(path, O_RDONLY | O_CLOEXEC);
        if (f < 0)
            continue;
        ssize_t n = read(f, comm, sizeof comm - 1);
        close(f);
        if (n <= 0)
            continue;
        comm[n] = 0;
        char *nl = strchr(comm, '\n');
        if (nl)
            *nl = 0;
        if (strcmp(comm, "drm_console") == 0) {
            kill(atoi(e->d_name), SIGTERM);
            printf("splash: stopped drm_console pid %s\n", e->d_name);
        }
    }
    closedir(d);
}

/* composer_host being alive is enough: the composer needs DRM master/CRTC,
 * and our splash must not hold them forever (it can no longer wait for
 * composer_ready, which only appears after InitDisplay succeeds). */
static int composer_alive(void)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64], comm[64] = {0};
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        FILE *f = fopen(path, "r");
        if (f) {
            if (fgets(comm, sizeof comm, f) && strncmp(comm, "composer_host", 13) == 0) found = 1;
            fclose(f);
        }
        if (!found) {
            /* b368: the paramd-owned composer_host keeps comm="hdf_devhost"
             * (only the argv carries "-n composer_host"); checking comm alone
             * missed it, so splash never yielded, the respawned splash in
             * dsu_init_kpad took DRM master again after the hdfprobe's foreign
             * host exited, and the composer would fail SETCRTC with EACCES. */
            char cl[512];
            snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
            int cfd = open(path, O_RDONLY | O_CLOEXEC);
            if (cfd >= 0) {
                ssize_t n = read(cfd, cl, sizeof cl - 1);
                close(cfd);
                if (n > 0) {
                    cl[n] = 0;
                    if (memmem(cl, (size_t)n, "composer_host", 13) != NULL) found = 1;
                }
            }
        }
        if (found) break;
    }
    closedir(d);
    return found;
}


/* b406 (WP1): publish the boot animation boot events.  Our splash replaces
 * /system/bin/bootanimation (bin/bootanimation.real, which sets
 * bootevent.bootanimation.started/ready/finished and eventually
 * bootevent.boot.completed), so until now nobody published them: init kept
 * waiting and bootevent.boot.completed never appeared (10 init cfgs wait for
 * it, powermgr never registers its key monitor).
 * /system/bin/param talks to paramd (the parameter service in this image). */
static void splash_set_param(const char *name, const char *value)
{
    pid_t pid = fork();
    if (pid == 0) {
        char *a[] = { "/system/bin/param", "set", (char *)name, (char *)value, NULL };
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        execv(a[0], a);
        _exit(127);
    }
    if (pid > 0) {
        int st = 0;
        for (int i = 0; i < 40; i++) {
            if (waitpid(pid, &st, WNOHANG) == pid) break;
            usleep(50000);
        }
    }
    printf("splash: param %s=%s\n", name, value);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int hold = (argc > 1) ? atoi(argv[1]) : 30;
    uint32_t color = 0xFFFF0000; /* XRGB8888 = blue in little endian */
    if (argc > 2) color = (uint32_t)strtoul(argv[2], NULL, 0);

    if (composer_alive()) {
        printf("splash: composer_host already up, not painting\n");
        return 0;
    }
    splash_set_param("bootevent.bootanimation.started", "true");
    ensure_card0();
    fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open card0"); return 1; }
    printf("splash: card0 opened\n");
    fflush(stdout);
    /* The kernel-log painter owns DRM master; drop it first, then claim it. */
    stop_console();
    usleep(300000);
    if (ioctl(fd, DRM_IOCTL_SET_MASTER, 0) != 0)
        printf("SET_MASTER failed: %s\n", strerror(errno));
    else
        printf("SET_MASTER ok\n");
    fflush(stdout);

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
    /* Custom splash: vertical gradient with a bright accent band, so the
     * panel shows something we drew rather than raw kernel text. */
    uint32_t w = cd.width, h = cd.height;
    uint32_t pitch = cd.pitch / 4;
    uint32_t *px = map;
    /* The panel scans the buffer rotated by 90 degrees (the mode is 1880x3008
     * while the glass is 3008x1880), so drive the gradient along x and put the
     * accent band across y to make it look right on screen. */
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t t = (uint32_t)((uint64_t)x * 255 / (w ? w : 1));
            uint32_t r = (16 * (255 - t) + 88 * t) / 255;
            uint32_t g = (20 * (255 - t) + 52 * t) / 255;
            uint32_t b = (46 * (255 - t) + 190 * t) / 255;
            uint32_t c = (r << 16) | (g << 8) | b;
            /* emblem: ring plus a short bar, centred */
            int dx = (int)x - (int)(w / 2);
            int dy = (int)y - (int)(h / 2);
            int d2 = dx * dx + dy * dy;
            int rr = (int)(h / 7);
            if (d2 < rr * rr && d2 > (rr - 22) * (rr - 22))
                c = 0x00FFFFFF;
            if (dx > -6 && dx < 6 && dy > -(rr / 2) && dy < rr / 2)
                c = 0x00FFFFFF;
            int band = (y > h / 2 - 6 && y < h / 2 + 6);
            if (band)
                c = 0x00FFFFFF;
            px[(uint64_t)y * pitch + x] = c;
        }
    }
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
    /* The display may still be owned by the bootloader or another CRTC, so try
     * every CRTC until one accepts the mode (this is what makes the console
     * painter work), then keep re-submitting so the panel stays on our buffer. */
    int ok = 0;
    for (uint32_t k = 0; k < res.count_crtcs && !ok; k++) {
        set.crtc_id = crtcs[k];
        for (int attempt = 0; attempt < 3 && !ok; attempt++) {
            if (!ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set)) {
                chosen_crtc = crtcs[k];
                ok = 1;
            } else {
                printf("SETCRTC crtc=%u attempt=%d failed: %s\n",
                       crtcs[k], attempt, strerror(errno));
                usleep(200000);
            }
        }
    }
    if (!ok) {
        printf("SETCRTC failed on every crtc, restoring console\n");
        fflush(stdout);
        char *a[] = { "/system/bin/drm_console", "1500", NULL };
        execv(a[0], a);
        return 2;
    }
    printf("SETCRTC ok crtc=%u, holding %ds\n", chosen_crtc, hold);
    fflush(stdout);
    splash_set_param("bootevent.bootanimation.ready", "true");
    for (int sec = 0; hold <= 0 || sec < hold; sec++) {
        if (access("/metadata/gsi/dsu/composer_ready", F_OK) == 0) {
            printf("splash: composer is driving the panel, stepping aside\n");
            fflush(stdout);
            splash_set_param("bootevent.bootanimation.finished", "true");
            return 0;
        }
        if (composer_alive()) {
            printf("splash: composer_host is up, releasing DRM master and exiting\n");
            fflush(stdout);
            (void)ioctl(fd, DRM_IOCTL_DROP_MASTER, 0);
            splash_set_param("bootevent.bootanimation.finished", "true");
            return 0;
        }
        /* b355: only /metadata/gsi/dsu/composer_ready (written by the VDI
         * after a successful display discovery) means the composer owns the
         * panel.  The old /data/harmony-logs copy was created empty by the
         * bridge at every boot, so splash always stepped aside immediately and
         * its supervisor repainted the gradient every 30 s. */
        msync(map, cd.size, MS_SYNC);
        ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set);
        sleep(1);
    }
    printf("splash: hold elapsed, marking bootanimation.finished\n");
    splash_set_param("bootevent.bootanimation.finished", "true");
    printf("done\n");
    return 0;
}
