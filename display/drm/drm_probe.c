// drm_probe: one-shot, read-only KMS + LCD panel/backlight evidence dump for
// the Redmi K Pad (MT6991, 1880x3008, 450 dpi, LCD, Android kernel 6.6).
//
// It answers the questions the composer VDI cannot answer while it is not
// being called yet:
//   * which DRM connectors exist, their type (DSI/eDP/DP), status and modes
//     (name, resolution, refresh, clock, flags, mode type, preferred flag);
//   * encoders and the CRTC each one permits, current CRTC fb/mode and the
//     property set of every DRM object (in particular: is there a connector
//     "brightness" property like the OnePlus 13 OLED panel has?);
//   * whether atomic KMS is usable and which plane formats exist;
//   * what /sys/class/backlight, /sys/class/leds, /sys/class/drm and
//     /sys/class/graphics expose inside the guest (the backlight node is the
//     LCD-specific piece: lcd-backlight vs panel0-backlight);
//   * whether the backlight brightness file is writable (sysfs mount flags).
//
// Everything is written to stdout and, prefixed with "kpad-drm: ", to
// /dev/kmsg.  paramd redirects stdout to /dev/drm-probe.log and copies that to
// /metadata/gsi/dsu/logs/drm-probe.log.
//
// The probe never becomes DRM master and never issues a modeset: it only calls
// GETRESOURCES / GETCONNECTOR / GETENCODER / GETCRTC / GETPLANE / GETPROPERTY /
// GET_CAP / VERSION and SET_CLIENT_CAP on its own fd.  The only write to the
// filesystem is mknod("/dev/dri/card0") if the bridge has not created it yet.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

static int kmsg_fd = -1;

static void out(const char *fmt, ...)
{
    char b[1200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof b - 1)
        n = (int)sizeof b - 1;
    fwrite(b, 1, (size_t)n, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    if (kmsg_fd < 0)
        kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kmsg_fd >= 0) {
        char line[1300];
        int m = snprintf(line, sizeof line, "kpad-drm: %.*s\n", n, b);
        if (m > 0) {
            ssize_t w = write(kmsg_fd, line, (size_t)m);
            (void)w;
        }
    }
}

static int read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        n--;
    buf[n] = 0;
    return 0;
}

static long read_long(const char *path, long fallback)
{
    char b[64];
    if (read_text(path, b, sizeof b))
        return fallback;
    char *end = NULL;
    long v = strtol(b, &end, 10);
    return end == b ? fallback : v;
}

static const char *conn_type_name(unsigned t)
{
    switch (t) {
    case 1: return "VGA";
    case 2: return "DVI-I";
    case 3: return "DVI-D";
    case 4: return "DVI-A";
    case 5: return "Composite";
    case 6: return "SVIDEO";
    case 7: return "LVDS";
    case 8: return "Component";
    case 9: return "9PinDIN";
    case 10: return "DP";
    case 11: return "HDMI-A";
    case 12: return "HDMI-B";
    case 13: return "TV";
    case 14: return "eDP";
    case 15: return "Virtual";
    case 16: return "DSI";
    case 17: return "DPI";
    case 18: return "Writeback";
    case 19: return "SPI";
    case 20: return "USB";
    default: return "unknown";
    }
}

static const char *conn_status_name(int s)
{
    switch (s) {
    case 0: return "unknown";
    case 1: return "connected";
    case 2: return "disconnected";
    default: return "?";
    }
}

static const char *enc_type_name(unsigned t)
{
    switch (t) {
    case 0: return "NONE";
    case 1: return "DAC";
    case 2: return "TMDS";
    case 3: return "LVDS";
    case 4: return "TVDAC";
    case 5: return "Virtual";
    case 6: return "DSI";
    case 7: return "DPMST";
    case 8: return "DPI";
    default: return "?";
    }
}

static const char *fourcc_name(uint32_t f)
{
    switch (f) {
    case DRM_FORMAT_XRGB8888: return "XRGB8888";
    case DRM_FORMAT_ARGB8888: return "ARGB8888";
    case DRM_FORMAT_XBGR8888: return "XBGR8888";
    case DRM_FORMAT_ABGR8888: return "ABGR8888";
    case DRM_FORMAT_RGBX8888: return "RGBX8888";
    case DRM_FORMAT_RGBA8888: return "RGBA8888";
    case DRM_FORMAT_BGRX8888: return "BGRX8888";
    case DRM_FORMAT_BGRA8888: return "BGRA8888";
    case DRM_FORMAT_RGB565: return "RGB565";
    case DRM_FORMAT_BGR565: return "BGR565";
    case DRM_FORMAT_RGB888: return "RGB888";
    case DRM_FORMAT_BGR888: return "BGR888";
    case DRM_FORMAT_NV12: return "NV12";
    case DRM_FORMAT_NV21: return "NV21";
    case DRM_FORMAT_YUYV: return "YUYV";
    case DRM_FORMAT_UYVY: return "UYVY";
    case DRM_FORMAT_P010: return "P010";
    default: return NULL;
    }
}

#define MAX_PROPS 128

/* Print every property attached to a CRTC or plane (and report "brightness"). */
static int dump_obj_props(int fd, uint32_t obj_id, uint32_t obj_type,
                          unsigned long long *values, uint32_t n_values,
                          int indent, const char *tag)
{
    uint32_t ids[MAX_PROPS];
    uint64_t vals[MAX_PROPS];
    struct drm_mode_obj_get_properties op;
    memset(&op, 0, sizeof op);
    op.obj_id = obj_id;
    op.obj_type = obj_type;
    op.props_ptr = (uint64_t)(uintptr_t)ids;
    op.prop_values_ptr = (uint64_t)(uintptr_t)vals;
    op.count_props = MAX_PROPS;
    if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) {
        out("%*s%s props: ioctl failed errno=%d", indent, "", tag, errno);
        return 0;
    }
    uint32_t n = op.count_props;
    if (n > MAX_PROPS)
        n = MAX_PROPS;
    int has_brightness = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct drm_mode_get_property p;
        memset(&p, 0, sizeof p);
        p.prop_id = ids[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p)) {
            out("%*sprop id=%u (GETPROPERTY failed errno=%d) value=%llu", indent, "",
                ids[i], errno, (unsigned long long)vals[i]);
            continue;
        }
        out("%*sprop id=%u name=%s flags=0x%x value=%llu", indent, "", ids[i], p.name,
            p.flags, (unsigned long long)vals[i]);
        if (!strcmp(p.name, "brightness"))
            has_brightness = 1;
    }
    (void)values;
    (void)n_values;
    return has_brightness;
}

static void list_dir(const char *path, const char *tag)
{
    DIR *d = opendir(path);
    if (!d) {
        out("%s: opendir %s failed errno=%d", tag, path, errno);
        return;
    }
    char line[1000];
    int len = snprintf(line, sizeof line, "%s:", tag);
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        count++;
        if (len > (int)sizeof line - 80) {
            out("%s", line);
            len = snprintf(line, sizeof line, "%s:", tag);
        }
        len += snprintf(line + len, sizeof line - (size_t)len, " %s", e->d_name);
    }
    closedir(d);
    if (len > (int)sizeof line - 1)
        len = (int)sizeof line - 1;
    line[len] = 0;
    out("%s (count=%d)", line, count);
}

static void dump_one_backlight(const char *dir, const char *kind)
{
    char path[300];
    snprintf(path, sizeof path, "/sys/class/%s/%s/brightness", kind, dir);
    long brightness = read_long(path, -1);
    snprintf(path, sizeof path, "/sys/class/%s/%s/max_brightness", kind, dir);
    long max = read_long(path, -1);
    snprintf(path, sizeof path, "/sys/class/%s/%s/actual_brightness", kind, dir);
    long actual = read_long(path, -1);
    snprintf(path, sizeof path, "/sys/class/%s/%s/type", kind, dir);
    char type[64] = "";
    read_text(path, type, sizeof type);
    snprintf(path, sizeof path, "/sys/class/%s/%s/bl_power", kind, dir);
    long power = read_long(path, -1);
    snprintf(path, sizeof path, "/sys/class/%s/%s/brightness", kind, dir);
    int acc = access(path, W_OK);
    int wfd = open(path, O_WRONLY | O_CLOEXEC);
    int werr = wfd < 0 ? errno : 0;
    if (wfd >= 0)
        close(wfd);
    out("bl: kind=%s node=%s brightness=%ld max=%ld actual=%ld type=%s bl_power=%ld "
        "access_w=%d open_w=%d errno=%d",
        kind, dir, brightness, max, actual, type[0] ? type : "?", power,
        acc == 0 ? 1 : 0, wfd >= 0 ? 1 : 0, werr);
}

static void dump_backlights(void)
{
    DIR *d = opendir("/sys/class/backlight");
    int n = 0;
    if (!d) {
        out("bl: /sys/class/backlight not readable errno=%d", errno);
    } else {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            n++;
            dump_one_backlight(e->d_name, "backlight");
        }
        closedir(d);
        out("bl: /sys/class/backlight entries=%d", n);
    }
    d = opendir("/sys/class/leds");
    if (!d) {
        out("leds: /sys/class/leds not readable errno=%d", errno);
        return;
    }
    char line[1000];
    int len = snprintf(line, sizeof line, "leds: /sys/class/leds names:");
    int count = 0, lcdish = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        count++;
        if (len > (int)sizeof line - 80) {
            out("%s", line);
            len = snprintf(line, sizeof line, "leds: names:");
        }
        len += snprintf(line + len, sizeof line - (size_t)len, " %s", e->d_name);
        if (strstr(e->d_name, "lcd") || strstr(e->d_name, "backlight") ||
            strstr(e->d_name, "display")) {
            lcdish++;
            dump_one_backlight(e->d_name, "leds");
        }
    }
    closedir(d);
    if (len > (int)sizeof line - 1)
        len = (int)sizeof line - 1;
    line[len] = 0;
    out("%s (count=%d lcd-like=%d)", line, count, lcdish);
}

static void dump_drm_sysfs(void)
{
    char b[1024];
    if (read_text("/sys/class/drm/version", b, sizeof b) == 0)
        out("sysfs: /sys/class/drm/version=%s", b);
    else
        out("sysfs: /sys/class/drm/version unreadable errno=%d", errno);
    DIR *d = opendir("/sys/class/drm");
    if (!d) {
        out("sysfs: /sys/class/drm unreadable errno=%d", errno);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "card", 4))
            continue;
        char path[300], status[64] = "?", enabled[64] = "?", dpms[64] = "?";
        char modes[256] = "";
        snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
        read_text(path, status, sizeof status);
        snprintf(path, sizeof path, "/sys/class/drm/%s/enabled", e->d_name);
        read_text(path, enabled, sizeof enabled);
        snprintf(path, sizeof path, "/sys/class/drm/%s/dpms", e->d_name);
        read_text(path, dpms, sizeof dpms);
        snprintf(path, sizeof path, "/sys/class/drm/%s/modes", e->d_name);
        int mfd = open(path, O_RDONLY | O_CLOEXEC);
        int mcount = 0;
        if (mfd >= 0) {
            char mb[1024];
            ssize_t mn = read(mfd, mb, sizeof mb - 1);
            close(mfd);
            if (mn > 0) {
                mb[mn] = 0;
                char *save = NULL;
                char *ln = strtok_r(mb, "\n", &save);
                while (ln && mcount < 3) {
                    size_t used = strlen(modes);
                    snprintf(modes + used, sizeof modes - used, "%s%s",
                             mcount ? " | " : "", ln);
                    mcount++;
                    ln = strtok_r(NULL, "\n", &save);
                }
            }
        }
        out("sysfs: drm %s status=%s enabled=%s dpms=%s first_modes=[%s]",
            e->d_name, status, enabled, dpms, modes);
    }
    closedir(d);
    char link[256] = "";
    ssize_t n = readlink("/sys/class/drm/card0/device/driver", link, sizeof link - 1);
    if (n > 0) {
        link[n] = 0;
        out("sysfs: card0 driver=%s", link);
    } else {
        out("sysfs: card0 driver link unreadable errno=%d", errno);
    }
    if (read_text("/sys/class/drm/card0/device/uevent", b, sizeof b) == 0) {
        /* uevent is multiline; print the DRIVER/OF_COMPATIBLE fields only */
        char *line = b;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl)
                *nl = 0;
            if (!strncmp(line, "DRIVER=", 7) || !strncmp(line, "OF_COMPATIBLE", 13) ||
                !strncmp(line, "OF_NAME=", 8) || !strncmp(line, "PRODUCT=", 8))
                out("sysfs: card0 uevent %s", line);
            line = nl ? nl + 1 : NULL;
        }
    }
    list_dir("/sys/class/graphics", "sysfs: graphics");
    list_dir("/dev/dri", "sysfs: /dev/dri");
    char dev[64] = "";
    if (read_text("/sys/class/drm/card0/dev", dev, sizeof dev) == 0)
        out("sysfs: /sys/class/drm/card0/dev=%s", dev);
    else
        out("sysfs: /sys/class/drm/card0/dev unreadable errno=%d", errno);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    struct utsname u;
    if (uname(&u) == 0)
        out("drm_probe lcd v1 kernel=%s %s pid=%d uid=%d", u.release, u.machine, getpid(), getuid());
    else
        out("drm_probe lcd v1 pid=%d uid=%d", getpid(), getuid());
    {
        char b[256] = "";
        size_t used = 0;
        if (read_text("/proc/cmdline", b, sizeof b) == 0) {
            for (const char *p = b; *p && used < 200; p++)
                if (!strncmp(p, "androidboot.hardware=", 21) ||
                    !strncmp(p, "androidboot.bootdevice=", 23) ||
                    !strncmp(p, "androidboot.hardware.platform=", 30)) {
                    const char *sp = strchr(p, ' ');
                    size_t n = sp ? (size_t)(sp - p) : strlen(p);
                    if (n > 90)
                        n = 90;
                    memcpy(b + used, p, n);
                    used += n;
                    b[used++] = ' ';
                }
            b[used] = 0;
            if (used)
                out("drm_probe bootargs: %s", b);
        }
    }

    dump_drm_sysfs();
    dump_backlights();

    /* Make sure card0 is available (the bridge normally creates it). */
    if (access("/dev/dri/card0", F_OK)) {
        char dev[64] = "";
        if (read_text("/sys/class/drm/card0/dev", dev, sizeof dev) == 0) {
            unsigned maj, min;
            if (sscanf(dev, "%u:%u", &maj, &min) == 2) {
                mkdir("/dev/dri", 0755);
                int r = mknod("/dev/dri/card0", S_IFCHR | 0666, makedev(maj, min));
                out("card0: mknod %u:%u rc=%d errno=%d", maj, min, r, r ? errno : 0);
            }
        }
    }
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        fd = open("/dev/dri/card0", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        out("card0: open failed errno=%d (%s)", errno, strerror(errno));
        return 0;
    }
    struct stat st;
    if (!fstat(fd, &st))
        out("card0: opened rdev=%u:%u", major(st.st_rdev), minor(st.st_rdev));

    struct drm_version ver;
    memset(&ver, 0, sizeof ver);
    char vname[64] = "", vdate[64] = "", vdesc[256] = "";
    ver.name = vname;
    ver.name_len = sizeof vname - 1;
    ver.date = vdate;
    ver.date_len = sizeof vdate - 1;
    ver.desc = vdesc;
    ver.desc_len = sizeof vdesc - 1;
    if (ioctl(fd, DRM_IOCTL_VERSION, &ver) == 0) {
        vname[sizeof vname - 1] = 0;
        vdate[sizeof vdate - 1] = 0;
        vdesc[sizeof vdesc - 1] = 0;
        out("version: driver=%s date=%s desc=%s major=%d minor=%d patch=%d",
            vname[0] ? vname : "?", vdate[0] ? vdate : "?", vdesc[0] ? vdesc : "?",
            ver.version_major, ver.version_minor, ver.version_patchlevel);
    } else {
        out("version: ioctl failed errno=%d", errno);
    }

    static const struct { uint64_t cap; const char *name; } caps[] = {
        { 0x1, "DUMB_BUFFER" }, { 0x2, "VBLANK_HIGH_CRTC" },
        { 0x3, "DUMB_PREFERRED_DEPTH" }, { 0x4, "DUMB_PREFER_SHADOW" },
        { 0x5, "PRIME" }, { 0x6, "TIMESTAMP_MONOTONIC" },
        { 0x7, "ASYNC_PAGE_FLIP" }, { 0x8, "CURSOR_WIDTH" },
        { 0x9, "CURSOR_HEIGHT" }, { 0x10, "ADDFB2_MODIFIERS" },
        { 0x11, "PAGE_FLIP_TARGET" }, { 0x12, "CRTC_IN_VBLANK_EVENT" },
        { 0x13, "SYNCOBJ" }, { 0x14, "SYNCOBJ_TIMELINE" },
        { 0x15, "ATOMIC_ASYNC_PAGE_FLIP" },
    };
    struct drm_get_cap cap;
    for (unsigned i = 0; i < sizeof caps / sizeof caps[0]; i++) {
        memset(&cap, 0, sizeof cap);
        cap.capability = caps[i].cap;
        if (ioctl(fd, DRM_IOCTL_GET_CAP, &cap) == 0)
            out("cap: %s=%llu", caps[i].name, (unsigned long long)cap.value);
        else
            out("cap: %s=ERR errno=%d", caps[i].name, errno);
    }

    struct drm_set_client_cap sc;
    memset(&sc, 0, sizeof sc);
    sc.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
    sc.value = 1;
    int up = ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &sc);
    out("client_cap: UNIVERSAL_PLANES rc=%d errno=%d", up, up ? errno : 0);
    memset(&sc, 0, sizeof sc);
    sc.capability = DRM_CLIENT_CAP_ATOMIC;
    sc.value = 1;
    int at = ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &sc);
    out("client_cap: ATOMIC rc=%d errno=%d (%s)", at, at ? errno : 0,
        at ? strerror(errno) : "supported");

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
        out("resources: first ioctl failed errno=%d", errno);
        close(fd);
        return 0;
    }
    uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, sizeof *crtcs);
    uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, sizeof *conns);
    uint32_t *encs = calloc(res.count_encoders ? res.count_encoders : 1, sizeof *encs);
    uint32_t *fbs = calloc(res.count_fbs ? res.count_fbs : 1, sizeof *fbs);
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
    res.fb_id_ptr = (uint64_t)(uintptr_t)fbs;
    res.count_crtcs = res.count_crtcs;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
        out("resources: second ioctl failed errno=%d", errno);
        close(fd);
        return 0;
    }
    out("resources: fbs=%u crtcs=%u connectors=%u encoders=%u min=%ux%u max=%ux%u",
        res.count_fbs, res.count_crtcs, res.count_connectors, res.count_encoders,
        res.min_width, res.min_height, res.max_width, res.max_height);
    {
        char line[1000];
        int len = snprintf(line, sizeof line, "resources: crtc_ids=");
        for (uint32_t i = 0; i < res.count_crtcs; i++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %u", crtcs[i]);
        len += snprintf(line + len, sizeof line - (size_t)len, " connector_ids=");
        for (uint32_t i = 0; i < res.count_connectors; i++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %u", conns[i]);
        len += snprintf(line + len, sizeof line - (size_t)len, " encoder_ids=");
        for (uint32_t i = 0; i < res.count_encoders; i++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %u", encs[i]);
        out("%s", line);
    }

    /* ---- connectors: every mode and every property ---- */
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof c);
        c.connector_id = conns[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
            out("conn: id=%u GETCONNECTOR failed errno=%d", conns[i], errno);
            continue;
        }
        uint32_t nmodes = c.count_modes, nprops = c.count_props, nenc = c.count_encoders;
        struct drm_mode_modeinfo *modes = calloc(nmodes ? nmodes : 1, sizeof *modes);
        uint32_t *eids = calloc(nenc ? nenc : 1, sizeof *eids);
        uint32_t *pids = calloc(nprops ? nprops : 1, sizeof *pids);
        uint64_t *pvals = calloc(nprops ? nprops : 1, sizeof *pvals);
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.encoders_ptr = (uint64_t)(uintptr_t)eids;
        c.props_ptr = (uint64_t)(uintptr_t)pids;
        c.prop_values_ptr = (uint64_t)(uintptr_t)pvals;
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) {
            out("conn: id=%u second GETCONNECTOR failed errno=%d", conns[i], errno);
            free(modes); free(eids); free(pids); free(pvals);
            continue;
        }
        char cname[64];
        if (c.connector_type_id >= 1)
            snprintf(cname, sizeof cname, "%s-%u", conn_type_name(c.connector_type),
                     c.connector_type_id);
        else
            snprintf(cname, sizeof cname, "%s", conn_type_name(c.connector_type));
        out("conn: id=%u name=%s type=%u type_id=%u status=%d(%s) enc_id=%u "
            "mm=%ux%u subpixel=%u modes=%u props=%u encoders=%u",
            c.connector_id, cname, c.connector_type, c.connector_type_id,
            c.connection, conn_status_name(c.connection), c.encoder_id,
            c.mm_width, c.mm_height, c.subpixel, c.count_modes, c.count_props,
            c.count_encoders);
        {
            char line[600];
            int len = snprintf(line, sizeof line, "conn: id=%u encoders=", c.connector_id);
            for (uint32_t j = 0; j < nenc; j++)
                len += snprintf(line + len, sizeof line - (size_t)len, " %u", eids[j]);
            out("%s", line);
        }
        int pref = -1;
        for (uint32_t j = 0; j < nmodes; j++) {
            struct drm_mode_modeinfo *m = &modes[j];
            if (m->type & DRM_MODE_TYPE_PREFERRED)
                pref = (int)j;
            out("conn: id=%u mode[%u] name=\"%s\" %ux%u vrefresh=%u clock=%u "
                "htotal=%u vtotal=%u hskew=%u vscan=%u flags=0x%x "
                "type=0x%x%s%s%s",
                c.connector_id, j, m->name, m->hdisplay, m->vdisplay, m->vrefresh,
                m->clock, m->htotal, m->vtotal, m->hskew, m->vscan,
                m->flags, m->type,
                (m->type & DRM_MODE_TYPE_PREFERRED) ? " PREFERRED" : "",
                (m->type & DRM_MODE_TYPE_DRIVER) ? " DRIVER" : "",
                (m->flags & DRM_MODE_FLAG_INTERLACE) ? " INTERLACE" : "");
        }
        out("conn: id=%u preferred_mode_index=%d preferred_name=\"%s\"", c.connector_id,
            pref, pref >= 0 ? modes[pref].name : "-");
        int has_brightness = 0;
        for (uint32_t j = 0; j < nprops; j++) {
            struct drm_mode_get_property p;
            memset(&p, 0, sizeof p);
            p.prop_id = pids[j];
            if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p)) {
                out("conn: id=%u prop id=%u GETPROPERTY failed errno=%d value=%llu",
                    c.connector_id, pids[j], errno, (unsigned long long)pvals[j]);
                continue;
            }
            out("conn: id=%u prop id=%u name=%s flags=0x%x value=%llu",
                c.connector_id, pids[j], p.name, p.flags, (unsigned long long)pvals[j]);
            if (!strcmp(p.name, "brightness"))
                has_brightness = 1;
        }
        if (has_brightness)
            out("conn: id=%u HAS_BRIGHTNESS_PROPERTY", c.connector_id);
        else
            out("conn: id=%u no brightness property (OLED connector property absent)", c.connector_id);
        free(modes); free(eids); free(pids); free(pvals);
    }

    /* ---- encoders ---- */
    for (uint32_t i = 0; i < res.count_encoders; i++) {
        struct drm_mode_get_encoder e;
        memset(&e, 0, sizeof e);
        e.encoder_id = encs[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &e)) {
            out("enc: id=%u GETENCODER failed errno=%d", encs[i], errno);
            continue;
        }
        out("enc: id=%u type=%u(%s) crtc_id=%u possible_crtcs=0x%x possible_clones=0x%x",
            e.encoder_id, e.encoder_type, enc_type_name(e.encoder_type), e.crtc_id,
            e.possible_crtcs, e.possible_clones);
    }

    /* ---- CRTCs: current fb/mode/connectors and properties ---- */
    for (uint32_t i = 0; i < res.count_crtcs; i++) {
        struct drm_mode_crtc cr;
        memset(&cr, 0, sizeof cr);
        cr.crtc_id = crtcs[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &cr)) {
            out("crtc: id=%u GETCRTC failed errno=%d", crtcs[i], errno);
            continue;
        }
        uint32_t nc = cr.count_connectors;
        uint32_t *cc = calloc(nc ? nc : 1, sizeof *cc);
        if (nc) {
            cr.set_connectors_ptr = (uint64_t)(uintptr_t)cc;
            if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &cr)) {
                out("crtc: id=%u second GETCRTC failed errno=%d", crtcs[i], errno);
                free(cc);
                continue;
            }
        }
        char cl[256] = "";
        int len = 0;
        for (uint32_t j = 0; j < nc && len < (int)sizeof cl - 8; j++)
            len += snprintf(cl + len, sizeof cl - (size_t)len, " %u", cc[j]);
        out("crtc: id=%u fb_id=%u x=%u y=%u mode_valid=%u connectors=%u[%s] mode=\"%s\" "
            "%ux%u@%u flags=0x%x type=0x%x",
            cr.crtc_id, cr.fb_id, cr.x, cr.y, cr.mode_valid, cr.count_connectors, cl,
            cr.mode.name, cr.mode.hdisplay, cr.mode.vdisplay, cr.mode.vrefresh,
            cr.mode.flags, cr.mode.type);
        free(cc);
        dump_obj_props(fd, crtcs[i], DRM_MODE_OBJECT_CRTC, NULL, 0, 2, "crtc");
    }

    /* ---- planes (set of universal planes above; may fail on old kernels) ---- */
    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0) {
        uint32_t np = pr.count_planes;
        uint32_t *pids = calloc(np ? np : 1, sizeof *pids);
        pr.plane_id_ptr = (uint64_t)(uintptr_t)pids;
        if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0) {
            out("planes: count=%u", pr.count_planes);
            for (uint32_t i = 0; i < pr.count_planes; i++) {
                struct drm_mode_get_plane p;
                memset(&p, 0, sizeof p);
                p.plane_id = pids[i];
                if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &p)) {
                    out("plane: id=%u GETPLANE failed errno=%d", pids[i], errno);
                    continue;
                }
                uint32_t nf = p.count_format_types;
                uint32_t *fmts = calloc(nf ? nf : 1, sizeof *fmts);
                p.format_type_ptr = (uint64_t)(uintptr_t)fmts;
                if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &p)) {
                    out("plane: id=%u second GETPLANE failed errno=%d", pids[i], errno);
                    free(fmts);
                    continue;
                }
                char fl[700];
                int flen = 0;
                for (uint32_t j = 0; j < nf && flen < (int)sizeof fl - 16; j++) {
                    const char *nm = fourcc_name(fmts[j]);
                    if (nm)
                        flen += snprintf(fl + flen, sizeof fl - (size_t)flen, " %s", nm);
                    else
                        flen += snprintf(fl + flen, sizeof fl - (size_t)flen, " 0x%x", fmts[j]);
                }
                out("plane: id=%u crtc_id=%u fb_id=%u possible_crtcs=0x%x formats=%u[%s]",
                    p.plane_id, p.crtc_id, p.fb_id, p.possible_crtcs, p.count_format_types, fl);
                free(fmts);
                dump_obj_props(fd, pids[i], DRM_MODE_OBJECT_PLANE, NULL, 0, 2, "plane");
            }
        } else {
            out("planes: second GETPLANERESOURCES failed errno=%d", errno);
        }
        free(pids);
    } else {
        out("planes: GETPLANERESOURCES failed errno=%d", errno);
    }

    close(fd);
    return 0;
}
