/* b416: kpad input compatibility preload for the multimodalinput (MMI) service.
 *
 * b414/b415 evidence: MMI reports OnDeviceAdded + open_restricted for every
 * /dev/input/eventN and then libevdev_new_from_fd() fails for 8/8 devices
 * (input_compat.log: call pid=... comm=multimodalinput fd=23 rc=-1 dev=null),
 * so touch never reaches MMI.  The errno was additionally masked by a bug in
 * libiohook.so (errno = -syscall_return => EPERM for every failed ioctl);
 * b416 fixes libiohook and logs the raw ioctl result + errno here.
 *
 * What this library does, per process comm == "multimodalinput":
 *   1. normal path: b404/b405/b407 sanitising (disable min==max==0 optional
 *      ABS axes, add INPUT_PROP_DIRECT, add ABS_X/ABS_Y/BTN_TOUCH in memory).
 *   2. if libevdev_new_from_fd() fails:
 *      A) reopen the same /dev node with O_RDWR|O_NONBLOCK and retry; on
 *         success move the new file description onto MMI's fd (dup2) and
 *         point libevdev's fd field at it;
 *      B) otherwise synthesise the libevdev object from this kernel's sysfs
 *         description (name/phys/ids/properties + the NVTCapacitive ABS
 *         table) using libevdev_new()/libevdev_enable_event_code(), attach
 *         the fd and initialise the few internal fields this libevdev build
 *         needs, so libevdev_next_event() parses the real touch events.
 *      B is validated offline against the guest libevdev.z.so: the synthetic
 *      device reports name/absinfo/num_slots and consumes MT events from a
 *      pipe.
 *
 * Opt-out unchanged: /data/service/el1/public/kpad/no_input_compat.
 * Build id: "kpad-input-compat b404" (kept for the b404 build assertions)
 * plus "b416" recovery markers.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define KPAD_INPUT_BUILD "kpad-input-compat b404"
#define KPAD_INPUT_LOG "/data/harmony-logs/input_compat.log"
#define KPAD_INPUT_LOG_ALT "/data/local/tmp/input_compat.log"
#define KPAD_INPUT_OPTOUT "/data/service/el1/public/kpad/no_input_compat"
#define KPAD_INPUT_SYNTH_EVENTS 256

struct libevdev;

struct evdev_api {
    int (*new_from_fd)(int, struct libevdev **);
    int (*disable_event_code)(struct libevdev *, unsigned int, unsigned int);
    int (*has_event_code)(const struct libevdev *, unsigned int, unsigned int);
    int (*enable_property)(struct libevdev *, unsigned int);
    int (*enable_event_code)(struct libevdev *, unsigned int, unsigned int, const void *);
    int (*enable_event_type)(struct libevdev *, unsigned int);
    const struct input_absinfo *(*get_abs_info)(const struct libevdev *, unsigned int);
    struct libevdev *(*new_dev)(void);
    void (*free_dev)(struct libevdev *);
    int (*set_name)(struct libevdev *, const char *);
    int (*set_phys)(struct libevdev *, const char *);
    int (*set_id_bustype)(struct libevdev *, unsigned int);
    int (*set_id_vendor)(struct libevdev *, unsigned int);
    int (*set_id_product)(struct libevdev *, unsigned int);
    int (*set_id_version)(struct libevdev *, unsigned int);
};

static struct evdev_api api;
static pthread_once_t api_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static int log_fd = -1;
static int log_open_done;
static int in_mmi = -1;
static int dev_logged;
static int optout_logged;
static int fail_logged;

static void ic_log(const char *fmt, ...)
{
    char buf[640];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    pthread_mutex_lock(&log_lock);
    if (!log_open_done) {
        log_open_done = 1;
        log_fd = open(KPAD_INPUT_LOG, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (log_fd >= 0) {
            (void)fchmod(log_fd, 0666);
        } else {
            log_fd = open(KPAD_INPUT_LOG_ALT, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
            if (log_fd >= 0) (void)fchmod(log_fd, 0666);
            if (log_fd < 0) log_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
        }
    }
    if (log_fd >= 0) (void)write(log_fd, buf, (size_t)n);
    (void)write(2, buf, (size_t)n);
    pthread_mutex_unlock(&log_lock);
}

static int read_comm(char *out, size_t n)
{
    out[0] = 0;
    int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = read(fd, out, n - 1);
    close(fd);
    if (r <= 0) return -1;
    while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == ' ')) r--;
    out[r] = 0;
    return 0;
}

static char self_comm[64];

static int is_mmi(void)
{
    if (in_mmi < 0) {
        self_comm[0] = 0;
        (void)read_comm(self_comm, sizeof self_comm);
        in_mmi = (strcmp(self_comm, "multimodalinput") == 0) ? 1 : 0;
    }
    return in_mmi;
}

static int optout_present(void)
{
    if (access(KPAD_INPUT_OPTOUT, F_OK) != 0) return 0;
    if (!optout_logged) {
        optout_logged = 1;
        ic_log("%s: disabled by %s", KPAD_INPUT_BUILD, KPAD_INPUT_OPTOUT);
    }
    return 1;
}

static void resolve_api(void)
{
    void *lib = dlopen("libevdev.z.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("/system/lib64/libevdev.z.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        ic_log("%s: dlopen libevdev.z.so failed: %s", KPAD_INPUT_BUILD, dlerror());
        return;
    }
    api.new_from_fd = (int (*)(int, struct libevdev **))dlsym(lib, "libevdev_new_from_fd");
    api.disable_event_code = (int (*)(struct libevdev *, unsigned int, unsigned int))
        dlsym(lib, "libevdev_disable_event_code");
    api.has_event_code = (int (*)(const struct libevdev *, unsigned int, unsigned int))
        dlsym(lib, "libevdev_has_event_code");
    api.enable_property = (int (*)(struct libevdev *, unsigned int))dlsym(lib, "libevdev_enable_property");
    api.enable_event_code = (int (*)(struct libevdev *, unsigned int, unsigned int, const void *))
        dlsym(lib, "libevdev_enable_event_code");
    api.enable_event_type = (int (*)(struct libevdev *, unsigned int))
        dlsym(lib, "libevdev_enable_event_type");
    api.get_abs_info = (const struct input_absinfo *(*)(const struct libevdev *, unsigned int))
        dlsym(lib, "libevdev_get_abs_info");
    api.new_dev = (struct libevdev *(*)(void))dlsym(lib, "libevdev_new");
    api.free_dev = (void (*)(struct libevdev *))dlsym(lib, "libevdev_free");
    api.set_name = (int (*)(struct libevdev *, const char *))dlsym(lib, "libevdev_set_name");
    api.set_phys = (int (*)(struct libevdev *, const char *))dlsym(lib, "libevdev_set_phys");
    api.set_id_bustype = (int (*)(struct libevdev *, unsigned int))dlsym(lib, "libevdev_set_id_bustype");
    api.set_id_vendor = (int (*)(struct libevdev *, unsigned int))dlsym(lib, "libevdev_set_id_vendor");
    api.set_id_product = (int (*)(struct libevdev *, unsigned int))dlsym(lib, "libevdev_set_id_product");
    api.set_id_version = (int (*)(struct libevdev *, unsigned int))dlsym(lib, "libevdev_set_id_version");
    if (!api.new_from_fd || !api.disable_event_code)
        ic_log("%s: libevdev symbols missing new_from_fd=%p disable_event_code=%p",
               KPAD_INPUT_BUILD, (void *)api.new_from_fd, (void *)api.disable_event_code);
}

static int bit_set(const uint8_t *bits, unsigned int code)
{
    return (bits[code / 8] >> (code % 8)) & 1;
}

static int axis_keep(unsigned int code)
{
    switch (code) {
    case ABS_X: case ABS_Y:
    case ABS_MT_POSITION_X: case ABS_MT_POSITION_Y:
    case ABS_MT_SLOT: case ABS_MT_TRACKING_ID:
    case ABS_MT_TOOL_TYPE:
        return 1;
    default:
        return 0;
    }
}

static int touch_panel_name(const char *name)
{
    if (!name || !name[0]) return 0;
    if (strcmp(name, "NVTCapacitiveTouchScreen") == 0) return 1;
    if (strncmp(name, "NVTCapacitive", 13) == 0) return 1;
    if (strstr(name, "NVTCapacitive") != NULL) return 1;
    return 0;
}

/* b416: ioctl that never goes through libiohook's interposer, so the real
 * errno survives. */
static long raw_ioctl(int fd, unsigned long req, void *arg)
{
    return syscall(SYS_ioctl, fd, req, arg);
}

static int read_text(const char *path, char *out, size_t n)
{
    out[0] = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = read(fd, out, n - 1);
    close(fd);
    if (r <= 0) { out[0] = 0; return -1; }
    while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == '\r' || out[r - 1] == ' ')) r--;
    out[r] = 0;
    return 0;
}

/* b416: read one attribute of the input device behind fd from sysfs.  Tries
 * /sys/class/input/<eventN>/device/<rel> first, then the char-device path.
 * (SELinux is permissive in this port, so MMI can read these.) */
static int sysfs_attr(int fd, const char *rel, char *out, size_t n)
{
    char p[512], link[256], base[64] = {0};
    struct stat st;

    snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
    ssize_t l = readlink(p, link, sizeof link - 1);
    if (l > 0) {
        link[l] = 0;
        char *b = strrchr(link, '/');
        if (b && b[1]) snprintf(base, sizeof base, "%s", b + 1);
    }
    if (base[0]) {
        snprintf(p, sizeof p, "/sys/class/input/%s/device/%s", base, rel);
        if (read_text(p, out, n) == 0) return 0;
    }
    if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode)) {
        snprintf(p, sizeof p, "/sys/dev/char/%u:%u/device/%s",
                 (unsigned)major(st.st_rdev), (unsigned)minor(st.st_rdev), rel);
        if (read_text(p, out, n) == 0) return 0;
    }
    return -1;
}

static int fd_name(int fd, char *out, size_t n)
{
    out[0] = 0;
    char name[128] = {0};
    if (raw_ioctl(fd, EVIOCGNAME(sizeof name - 1), name) >= 0 && name[0]) {
        snprintf(out, n, "%s", name);
        return 0;
    }
    if (sysfs_attr(fd, "name", out, n) == 0 && out[0]) return 0;
    return -1;
}

/* b416: sysfs bitmaps are space separated hex longs, most significant first. */
static void parse_bitmap(const char *hex, uint8_t *bits, size_t nbytes)
{
    memset(bits, 0, nbytes);
    unsigned long long words[32];
    int nw = 0;
    const char *p = hex;
    while (*p && nw < 32) {
        while (*p == ' ' || *p == '\n' || *p == '\t') p++;
        if (!*p) break;
        char *end = NULL;
        unsigned long long v = strtoull(p, &end, 16);
        if (end == p) break;
        words[nw++] = v;
        p = end;
    }
    for (int j = 0; j < nw; j++) {
        unsigned long long v = words[j];
        int word_index = nw - 1 - j;
        for (int b = 0; b < 64; b++) {
            if (!((v >> b) & 1ULL)) continue;
            unsigned int code = (unsigned int)(word_index * 64 + b);
            if (code / 8 < nbytes) bits[code / 8] |= (uint8_t)(1u << (code % 8));
        }
    }
}

/* NVTCapacitiveTouchScreen abs table (b415 paramd input-cap log). */
struct nvt_axis { unsigned int code; int min; int max; };
static const struct nvt_axis nvt_axes[] = {
    { ABS_MT_SLOT, 0, 9 },
    { ABS_MT_TOUCH_MAJOR, 0, 255 },
    { ABS_MT_POSITION_X, 0, 187999 },
    { ABS_MT_POSITION_Y, 0, 300799 },
    { ABS_MT_TRACKING_ID, 0, 65535 },
    { ABS_MT_PRESSURE, 0, 1 },
};

/* b416: fields of the guest libevdev.z.so (offsets verified by disassembly,
 * see B416 report): fd@0, initialized@4, event queue ptr@0x778, event count
 * capacity@0x780, queued event count@0x788.  Without these libevdev_next_event
 * returns -EBADF / dereferences a NULL queue. */
#define KPAD_EV_FD_OFF 0x0
#define KPAD_EV_INIT_OFF 0x4
#define KPAD_EV_QUEUE_OFF 0x778
#define KPAD_EV_CAP_OFF 0x780
#define KPAD_EV_LEN_OFF 0x788

static int attach_fd(struct libevdev *dev, int fd)
{
    if (!dev) return -1;
    if (fd < 0) return -1;
    void *queue = calloc(KPAD_INPUT_SYNTH_EVENTS, 24);
    if (!queue) return -1;
    unsigned char one = 1;
    unsigned long cap = KPAD_INPUT_SYNTH_EVENTS;
    unsigned long len = 0;
    memcpy((char *)dev + KPAD_EV_FD_OFF, &fd, sizeof fd);
    memcpy((char *)dev + KPAD_EV_INIT_OFF, &one, sizeof one);
    memcpy((char *)dev + KPAD_EV_QUEUE_OFF, &queue, sizeof queue);
    memcpy((char *)dev + KPAD_EV_CAP_OFF, &cap, sizeof cap);
    memcpy((char *)dev + KPAD_EV_LEN_OFF, &len, sizeof len);
    return 0;
}

static int enable_abs(struct libevdev *dev, unsigned int code, int min, int max)
{
    struct input_absinfo ai;
    memset(&ai, 0, sizeof ai);
    ai.minimum = min;
    ai.maximum = max;
    return api.enable_event_code(dev, EV_ABS, code, &ai);
}

static struct libevdev *build_synthetic(int fd, const char *name)
{
    if (!api.new_dev || !api.set_name || !api.enable_event_code ||
        !api.enable_event_type || !api.enable_property) {
       ic_log("%s: b416 synth unavailable (api=%p/%p/%p/%p/%p)", KPAD_INPUT_BUILD,
               (void *)api.new_dev, (void *)api.set_name, (void *)api.enable_event_code,
               (void *)api.enable_event_type, (void *)api.enable_property);
        return NULL;
    }
    struct libevdev *dev = api.new_dev();
    if (!dev) return NULL;
    api.set_name(dev, name);
    char buf[256];
    if (sysfs_attr(fd, "phys", buf, sizeof buf) == 0 && buf[0] && api.set_phys)
        api.set_phys(dev, buf);
    if (api.set_id_bustype || api.set_id_vendor || api.set_id_product || api.set_id_version) {
        if (sysfs_attr(fd, "id/bustype", buf, sizeof buf) == 0 && api.set_id_bustype)
            api.set_id_bustype(dev, (unsigned int)strtoul(buf, NULL, 16));
        if (sysfs_attr(fd, "id/vendor", buf, sizeof buf) == 0 && api.set_id_vendor)
            api.set_id_vendor(dev, (unsigned int)strtoul(buf, NULL, 16));
        if (sysfs_attr(fd, "id/product", buf, sizeof buf) == 0 && api.set_id_product)
            api.set_id_product(dev, (unsigned int)strtoul(buf, NULL, 16));
        if (sysfs_attr(fd, "id/version", buf, sizeof buf) == 0 && api.set_id_version)
            api.set_id_version(dev, (unsigned int)strtoul(buf, NULL, 16));
    }
    (void)api.enable_event_type(dev, EV_SYN);

    int nvt = touch_panel_name(name);
    int nkeys = 0;
    if (sysfs_attr(fd, "capabilities/key", buf, sizeof buf) == 0 && buf[0]) {
        uint8_t kbits[KEY_MAX / 8 + 8];
        parse_bitmap(buf, kbits, sizeof kbits);
        for (unsigned int code = 0; code <= KEY_MAX; code++) {
            if (!bit_set(kbits, code)) continue;
            if (api.enable_event_code(dev, EV_KEY, code, NULL) == 0) nkeys++;
        }
    } else if (nvt) {
        if (api.enable_event_code(dev, EV_KEY, BTN_TOUCH, NULL) == 0) nkeys++;
        if (api.enable_event_code(dev, EV_KEY, BTN_TOOL_FINGER, NULL) == 0) nkeys++;
    }

    int nprops = 0;
    if (sysfs_attr(fd, "properties", buf, sizeof buf) == 0 && buf[0]) {
        uint8_t pbits[INPUT_PROP_MAX / 8 + 8];
        parse_bitmap(buf, pbits, sizeof pbits);
        for (unsigned int code = 0; code <= INPUT_PROP_MAX; code++) {
            if (!bit_set(pbits, code)) continue;
            if (api.enable_property(dev, code) == 0) nprops++;
        }
    } else if (nvt) {
        if (api.enable_property(dev, INPUT_PROP_DIRECT) == 0) nprops++;
    }

    int naxes = 0;
    if (nvt) {
        for (size_t i = 0; i < sizeof nvt_axes / sizeof nvt_axes[0]; i++) {
            if (enable_abs(dev, nvt_axes[i].code, nvt_axes[i].min, nvt_axes[i].max) == 0) naxes++;
        }
        /* b407/b416: some libinput revisions expect the classic ABS_X/ABS_Y in
         * addition to the MT axes; add them in memory with the same range. */
        if (enable_abs(dev, ABS_X, 0, 187999) == 0) naxes++;
        if (enable_abs(dev, ABS_Y, 0, 300799) == 0) naxes++;
    }

    if (attach_fd(dev, fd) != 0) {
        ic_log("%s: b416 synth attach_fd failed errno=%d", KPAD_INPUT_BUILD, errno);
        if (api.free_dev) api.free_dev(dev);
        return NULL;
    }
    ic_log("%s: b416 SYNTH name=%s nvt=%d keys=%d props=%d axes=%d fd=%d (libevdev ioctl path unavailable)",
           KPAD_INPUT_BUILD, name, nvt, nkeys, nprops, naxes, fd);
    return dev;
}

static int sanitize_device(int fd, struct libevdev *dev)
{
    char name[128] = {0}, phys[128] = {0}, uniq[128] = {0};
    struct input_id id = { 0, 0, 0, 0 };
    uint8_t props[INPUT_PROP_MAX / 8 + 1] = {0};
    uint8_t absbits[ABS_MAX / 8 + 1] = {0};
    (void)ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
    (void)ioctl(fd, EVIOCGPHYS(sizeof phys - 1), phys);
    (void)ioctl(fd, EVIOCGUNIQ(sizeof uniq - 1), uniq);
    (void)ioctl(fd, EVIOCGID, &id);
    (void)ioctl(fd, EVIOCGPROP(sizeof props), props);
    (void)ioctl(fd, EVIOCGBIT(EV_ABS, sizeof absbits), absbits);
    int direct = bit_set(props, INPUT_PROP_DIRECT);

    int match = touch_panel_name(name);
    if (!dev_logged || match) {
        dev_logged = 1;
        ic_log("%s: pid=%d fd=%d name=%s phys=%s uniq=%s id=%04x:%04x:%04x:%04x direct=%d match=%d",
               KPAD_INPUT_BUILD, (int)getpid(), fd, name[0] ? name : "?", phys[0] ? phys : "-",
               uniq[0] ? uniq : "-", id.bustype, id.vendor, id.product, id.version, direct, match);
    }
    if (!match) return 0;

    if (!direct && api.enable_property) {
        int er = api.enable_property(dev, INPUT_PROP_DIRECT);
        ic_log("%s: %s direct=0 -> libevdev_enable_property(INPUT_PROP_DIRECT) rc=%d",
               KPAD_INPUT_BUILD, name, er);
    } else if (!direct) {
        ic_log("%s: %s direct=0 and libevdev_enable_property is unavailable",
               KPAD_INPUT_BUILD, name);
    }

    int has_absx = bit_set(absbits, ABS_X), has_absy = bit_set(absbits, ABS_Y);
    int has_mtx = bit_set(absbits, ABS_MT_POSITION_X), has_mty = bit_set(absbits, ABS_MT_POSITION_Y);
    uint8_t keybits2[((KEY_MAX / 8) + 1)] = {0};
    (void)ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybits2), keybits2);
    int btn_touch = bit_set(keybits2, BTN_TOUCH);
    ic_log("%s: %s direct_prop=%d(bit1) abs_x=%d abs_y=%d mt_x=%d mt_y=%d btn_touch=%d",
           KPAD_INPUT_BUILD, name, bit_set(props, INPUT_PROP_DIRECT), has_absx, has_absy,
           has_mtx, has_mty, btn_touch);
    if (api.enable_event_code) {
        struct input_absinfo mtx, mty;
        memset(&mtx, 0, sizeof mtx);
        memset(&mty, 0, sizeof mty);
        (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &mtx);
        (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &mty);
        int ex = 0, ey = 0, eb = 0;
        if (!has_absx) ex = api.enable_event_code(dev, EV_ABS, ABS_X, &mtx);
        if (!has_absy) ey = api.enable_event_code(dev, EV_ABS, ABS_Y, &mty);
        if (!btn_touch) eb = api.enable_event_code(dev, EV_KEY, BTN_TOUCH, NULL);
        ic_log("%s: %s enable ABS_X=%d ABS_Y=%d BTN_TOUCH=%d (in-memory only)",
               KPAD_INPUT_BUILD, name, ex, ey, eb);
        /* b422: libinput rejects an axis whose absinfo is min==max==0 with
         * "kernel bug: device has min == max", so log the ranges it will see
         * (ABS_X/ABS_Y get the BS_MT_POSITION range, never 0..0). */
        if (api.get_abs_info) {
            const struct input_absinfo *ai = NULL;
            ai = api.get_abs_info(dev, ABS_X);
            int x0 = ai ? ai->minimum : -999, x1 = ai ? ai->maximum : -999;
            ai = api.get_abs_info(dev, ABS_Y);
            int y0 = ai ? ai->minimum : -999, y1 = ai ? ai->maximum : -999;
            ai = api.get_abs_info(dev, ABS_MT_POSITION_X);
            int mx0 = ai ? ai->minimum : -999, mx1 = ai ? ai->maximum : -999;
            ai = api.get_abs_info(dev, ABS_MT_POSITION_Y);
            int my0 = ai ? ai->minimum : -999, my1 = ai ? ai->maximum : -999;
            ic_log("%s: b422 dev=%s libevdev abs ABS_X=[%d..%d] ABS_Y=[%d..%d] "
                   "MT_X=[%d..%d] MT_Y=[%d..%d] BTN_TOUCH=%d has_absx=%d has_absy=%d",
                   KPAD_INPUT_BUILD, name, x0, x1, y0, y1, mx0, mx1, my0, my1,
                   api.has_event_code ? api.has_event_code(dev, EV_KEY, BTN_TOUCH) : -1,
                   has_absx, has_absy);
        }
    }
    int disabled = 0, kept = 0, warned = 0;
    char line[320];
    int off = 0;
    for (unsigned int code = 0; code <= ABS_MAX; code++) {
        if (!bit_set(absbits, code)) continue;
        struct input_absinfo ai;
        memset(&ai, 0, sizeof ai);
        if (ioctl(fd, EVIOCGABS(code), &ai) != 0) continue;
        int dead = (ai.minimum == 0 && ai.maximum == 0);
        const char *what = "keep";
        if (dead && !axis_keep(code)) {
            if (api.disable_event_code(dev, EV_ABS, code) == 0) {
                disabled++;
                what = "DISABLED";
            } else {
                what = "disable-failed";
            }
        } else if (dead) {
            kept++;
            what = "keep-dead";
        } else if (ai.minimum == ai.maximum) {
            warned++;
            what = "keep-minmax";
        }
        if (off < (int)sizeof line - 80)
            off += snprintf(line + off, sizeof line - (size_t)off, "%s0x%x[%d..%d f%d r%d %s]",
                            off ? " " : "  abs: ", code, ai.minimum, ai.maximum,
                            ai.fuzz, ai.resolution, what);
    }
    ic_log("  %s", line);
    ic_log("%s: %s -> disabled %d axes, kept %d dead essential, %d other min==max",
           KPAD_INPUT_BUILD, name, disabled, kept, warned);
    return disabled;
}

/* b416: the libevdev ioctl path failed.  Log exactly why (raw ioctl, real
 * errno), then try the two recovery paths.  Returns 1 when MMI's fd was
 * reopened and the real libevdev succeeded, 2 when the device was synthesised
 * from sysfs, -1 when nothing worked.  *dev is set on success. */
static int recover_device(int fd, struct libevdev **dev, int rc, int call_errno, char *out_name,
                          size_t out_name_n)
{
    char link[256] = {0};
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    char path[256] = {0};
    ssize_t l = readlink(link, path, sizeof path - 1);
    if (l > 0) path[l] = 0;

    int ver = -1, ver_errno = 0;
    errno = 0;
    ver = (int)raw_ioctl(fd, EVIOCGVERSION, &ver);
    ver_errno = errno;
    uint8_t bits[8] = {0};
    errno = 0;
    long r2 = raw_ioctl(fd, EVIOCGBIT(0, 8), bits);
    int bits_errno = errno;
    char name[128] = {0};
    int got_name = (fd_name(fd, name, sizeof name) == 0);

    if (fail_logged < 24) {
        fail_logged++;
        ic_log("%s: b416 FAIL pid=%d comm=%s fd=%d link=%s rc=%d errno=%d "
               "raw_ver=%d/%d raw_bits=%ld/%d name=%s",
               KPAD_INPUT_BUILD, (int)getpid(), self_comm[0] ? self_comm : "?", fd,
               path[0] ? path : "?", rc, call_errno, ver, ver_errno, r2, bits_errno,
               got_name ? name : "?");
    }
    if (got_name) snprintf(out_name, out_name_n, "%s", name);

    /* A: reopen the node ourselves and retry the real libevdev. */
    if (path[0] == '/' && api.new_from_fd) {
        int nfd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (nfd < 0) nfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (nfd >= 0) {
            struct libevdev *d2 = NULL;
            int rc2 = api.new_from_fd(nfd, &d2);
            if (rc2 == 0 && d2) {
                if (dup2(nfd, fd) >= 0) {
                    int nfd2 = fd;
                    memcpy((char *)d2 + KPAD_EV_FD_OFF, &nfd2, sizeof nfd2);
                    close(nfd);
                    if (dev) *dev = d2;
                    if (fail_logged <= 24)
                        ic_log("%s: b416 REOPEN %s fd=%d -> libevdev ok (mmi fd replaced)",
                               KPAD_INPUT_BUILD, path, fd);
                    return 1;
                }
                if (api.free_dev) api.free_dev(d2);
            }
            close(nfd);
        }
    }

    /* B: synthesise from sysfs when we at least know the device name. */
    if (got_name && name[0]) {
        struct libevdev *d3 = build_synthetic(fd, name);
        if (d3) {
            if (dev) *dev = d3;
            return 2;
        }
    }
    return -1;
}

__attribute__((visibility("default")))
int libevdev_new_from_fd(int fd, struct libevdev **dev)
{
    pthread_once(&api_once, resolve_api);
    if (!api.new_from_fd) return -ENOSYS;
    int saved_errno = errno;
    int rc = api.new_from_fd(fd, dev);
    int call_errno = errno;
    errno = saved_errno;
    static int calls;
    int mmi = is_mmi();
    if (calls++ < 12 || (rc == 0 && dev && *dev && mmi))
        ic_log("%s: call pid=%d comm=%s fd=%d rc=%d mmi=%d optout=%d dev=%s",
               KPAD_INPUT_BUILD, (int)getpid(), self_comm[0] ? self_comm : "?", fd, rc,
               mmi, optout_present(), (rc == 0 && dev && *dev) ? "yes" : "null");
    if (rc == 0 && dev && *dev) {
        if (mmi && !optout_present())
            (void)sanitize_device(fd, *dev);
        return 0;
    }
    if (!mmi || optout_present()) {
        errno = call_errno;
        return rc;
    }
    char name[128] = {0};
    int how = recover_device(fd, dev, rc, call_errno, name, sizeof name);
    if (how > 0 && dev && *dev) {
        /* REOPEN has a fully ioctl-initialised device: run the normal
         * sanitising.  SYNTH already carries the in-memory axes/props and
         * must NOT be sanitised through ioctl: a failing EVIOCGABS would
         * zero the range that was set from the sysfs/paramd table. */
        if (how == 1 && touch_panel_name(name) && !optout_present())
            (void)sanitize_device(fd, *dev);
        errno = saved_errno;
        return 0;
    }
    errno = call_errno;
    return rc;
}

/* ---------------------------------------------------------------------------
 * b422: libinput device acceptance and the MMI "udev tags".
 *
 * b421 evidence: MMI's LibinputAdapter logs OnDeviceAdded + open_restricted
 * (fd>=0, so the open worked) and input_compat logs libevdev_new_from_fd
 * rc=0 for all 8 nodes, yet no touch reaches SceneBoard and only 4 of the 8
 * device-added notifications produce an input device.  The reason is in the
 * MMI udev shim that ships inside libinput-third-mmi.z.so:
 *   udev_device.cpp :: ReadUeventFile() reads only the *event node's* uevent
 *   (MAJOR/MINOR/DEVNAME) and then runs CheckInputProperties() on the EV /
 *   ABS / KEY / REL / PROP properties.  Those properties only exist in the
 *   parent input device's uevent (/sys/.../input/inputN/uevent); the event
 *   node's file never carries them, so CheckInputProperties() classifies
 *   nothing and SetInputProperty()/ID_INPUT never runs.
 * libinput's evdev_configure_device() then asks udev for ID_INPUT /
 * ID_INPUT_TOUCHSCREEN, gets NULL, logs "not tagged as supported input
 * device" and drops the device.  MMI opens every node, gets a valid libevdev
 * and still ends up with an empty device list.
 *
 * This block answers ID_INPUT* queries from the real evdev capabilities of
 * the node behind the udev_device, i.e. the exact tag set MMI's own
 * CheckInputProperties() would have produced if the uevent had carried EV /
 * ABS / KEY / REL / PROP.  The real answer always wins: if the udev shim (or
 * a future kernel) already returns a value we pass it through and only log
 * it.  Queries are logged once per (device, key) with the computed tag word
 * so the next boot shows exactly which libinput tags exist.
 * ------------------------------------------------------------------------- */
#define KPAD_TAG_INPUT          0x1u
#define KPAD_TAG_ID_KEYBOARD    0x2u
#define KPAD_TAG_ID_KEY         0x2u
#define KPAD_TAG_MOUSE          0x4u
#define KPAD_TAG_TOUCHPAD       0x8u
#define KPAD_TAG_TOUCHSCREEN    0x10u
#define KPAD_TAG_TABLET         0x20u
#define KPAD_TAG_JOYSTICK       0x40u
#define KPAD_TAG_ACCELEROMETER  0x80u
#define KPAD_TAG_TABLET_PAD     0x100u
#define KPAD_TAG_POINTINGSTICK  0x200u
#define KPAD_TAG_TRACKBALL      0x400u
#define KPAD_TAG_SWITCH         0x800u

struct kpad_udev_device;
typedef const char *(*kpad_udev_prop_fn)(struct kpad_udev_device *, const char *);
typedef const char *(*kpad_udev_devnode_fn)(struct kpad_udev_device *);
static kpad_udev_prop_fn real_udev_prop;
static kpad_udev_devnode_fn real_udev_devnode;
static int udev_api_done;

struct kpad_tag_entry {
    char dev[128];
    unsigned int tags;
    unsigned long long ev, abs, key, rel, prop;
};
static struct kpad_tag_entry tag_cache[4];

static int kbits(const uint8_t *b, unsigned int code)
{
    return (b[code / 8] >> (code % 8)) & 1;
}

/* MMI udev_device.cpp CheckInputProperties()/CheckPointers()/CheckKeys()
 * logic, applied to the node's real bitmaps. */
static unsigned int kpad_tags_from_bitmaps(const uint8_t *evb, size_t evn,
                                           const uint8_t *absb, const uint8_t *keyb,
                                           const uint8_t *relb, const uint8_t *propb)
{
    unsigned int tags = 0;
    int hasKeys = kbits(evb, EV_KEY);
    int has3d = kbits(absb, ABS_X) && kbits(absb, ABS_Y) && kbits(absb, ABS_Z);
    int isAccel = kbits(propb, INPUT_PROP_ACCELEROMETER);
    if (!hasKeys && has3d) isAccel = 1;
    if (isAccel) {
        tags |= KPAD_TAG_INPUT | KPAD_TAG_ACCELEROMETER;
        return tags;   /* MMI's CheckAccel short-circuits the pointer pass */
    }
    int isDirect = kbits(propb, INPUT_PROP_DIRECT);
    int hasAbs = kbits(absb, ABS_X) && kbits(absb, ABS_Y);
    int hasRel = kbits(evb, EV_REL) && kbits(relb, REL_X) && kbits(relb, REL_Y);
    int hasMt = kbits(absb, ABS_MT_POSITION_X) && kbits(absb, ABS_MT_POSITION_Y);
    if (hasMt && kbits(absb, ABS_MT_SLOT) && kbits(absb, ABS_MT_SLOT - 1)) hasMt = 0;
    int hasMouseButton = 0, hasJoy = 0;
    for (int b = BTN_MOUSE; b < BTN_JOYSTICK && !hasMouseButton; b++)
        if (kbits(keyb, (unsigned)b)) hasMouseButton = 1;
    if (!kbits(keyb, BTN_JOYSTICK - 1)) {
        for (int b = BTN_JOYSTICK; b < BTN_DIGI && !hasJoy; b++) if (kbits(keyb, (unsigned)b)) hasJoy = 1;
        for (int b = BTN_TRIGGER_HAPPY1; b <= BTN_TRIGGER_HAPPY40 && !hasJoy; b++)
            if (kbits(keyb, (unsigned)b)) hasJoy = 1;
        for (int b = BTN_DPAD_UP; b <= BTN_DPAD_RIGHT && !hasJoy; b++)
            if (kbits(keyb, (unsigned)b)) hasJoy = 1;
    }
    for (int b = ABS_RX; b < ABS_PRESSURE && !hasJoy; b++) if (kbits(absb, (unsigned)b)) hasJoy = 1;
    int probablyTablet = kbits(keyb, BTN_STYLUS) || kbits(keyb, BTN_TOOL_PEN);
    int probablyTouchpad = kbits(keyb, BTN_TOOL_FINGER) && !kbits(keyb, BTN_TOOL_PEN) && !isDirect;
    int probablyTouchscreen = kbits(keyb, BTN_TOUCH) && isDirect;
    int isTablet = 0, isMouse = 0, isTouchpad = 0, isTouchscreen = 0, isJoystick = 0;
    if (hasAbs) {
        if (probablyTablet) isTablet = 1;
        else if (probablyTouchpad) isTouchpad = 1;
        else if (hasMouseButton) isMouse = 1;
        else if (probablyTouchscreen) isTouchscreen = 1;
        else isJoystick = hasJoy;
    } else {
        isJoystick = hasJoy;
    }
    if (hasMt) {
        if (probablyTablet) isTablet = 1;
        else if (probablyTouchpad) isTouchpad = 1;
        else if (probablyTouchscreen) isTouchscreen = 1;
    }
    if (!isTablet && !isTouchpad && !isJoystick && hasMouseButton && (hasRel || !hasAbs))
        isMouse = 1;
    if (isMouse) tags |= KPAD_TAG_MOUSE;
    if (isTouchpad) tags |= KPAD_TAG_TOUCHPAD;
    if (isTouchscreen) tags |= KPAD_TAG_TOUCHSCREEN;
    if (isJoystick) tags |= KPAD_TAG_JOYSTICK;
    if (isTablet) tags |= KPAD_TAG_TABLET;
    if (kbits(propb, INPUT_PROP_POINTING_STICK)) tags |= KPAD_TAG_POINTINGSTICK;
    if (tags) tags |= KPAD_TAG_INPUT;
    /* keys: a real KEY_* (below BTN_MISC) makes ID_INPUT_KEY; the ESC..D run
     * makes ID_INPUT_KEYBOARD (the bitmask value is shared with KEY). */
    if (kbits(evb, EV_KEY)) {
        int found = 0;
        for (int i = 0; i < BTN_MISC && !found; i++) found = kbits(keyb, (unsigned)i);
        for (int i = KEY_OK; i < BTN_DPAD_UP && !found; i++) found = kbits(keyb, (unsigned)i);
        for (int i = KEY_ALS_TOGGLE; i < BTN_TRIGGER_HAPPY && !found; i++)
            found = kbits(keyb, (unsigned)i);
        int keyboard = 1;
        for (int i = KEY_ESC; i < KEY_D; i++) keyboard = keyboard && kbits(keyb, (unsigned)i);
        if (found || keyboard) tags |= KPAD_TAG_INPUT | KPAD_TAG_ID_KEY;
    }
    if (kbits(evb, EV_SW)) tags |= KPAD_TAG_INPUT | KPAD_TAG_SWITCH;
    (void)evn;
    return tags;
}

static unsigned long long kbits_word(const uint8_t *b, int nbytes)
{
    unsigned long long v = 0;
    for (int i = 0; i < nbytes && i < 8; i++) v |= (unsigned long long)b[i] << (8 * i);
    return v;
}

/* Compute (and cache) the tag word for a device node. */
static struct kpad_tag_entry *kpad_tag_entry(const char *dev, int compute)
{
    static int next_slot;
    if (!dev || !dev[0]) return NULL;
    for (int i = 0; i < 4; i++)
        if (tag_cache[i].dev[0] && !strcmp(tag_cache[i].dev, dev)) return &tag_cache[i];
    if (!compute) return NULL;
    struct kpad_tag_entry *e = &tag_cache[next_slot++ % 4];
    memset(e, 0, sizeof *e);
    snprintf(e->dev, sizeof e->dev, "%s", dev);
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return e;
    uint8_t evb[4] = {0}, absb[8] = {0}, keyb[8] = {0}, relb[2] = {0}, propb[2] = {0};
    (void)raw_ioctl(fd, EVIOCGBIT(0, sizeof evb), evb);
    (void)raw_ioctl(fd, EVIOCGBIT(EV_ABS, sizeof absb), absb);
    (void)raw_ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keyb), keyb);
    (void)raw_ioctl(fd, EVIOCGBIT(EV_REL, sizeof relb), relb);
    (void)raw_ioctl(fd, EVIOCGPROP(sizeof propb), propb);
    e->ev = kbits_word(evb, sizeof evb);
    e->abs = kbits_word(absb, sizeof absb);
    e->key = kbits_word(keyb, sizeof keyb);
    e->rel = kbits_word(relb, sizeof relb);
    e->prop = kbits_word(propb, sizeof propb);
    e->tags = kpad_tags_from_bitmaps(evb, sizeof evb, absb, keyb, relb, propb);
    close(fd);
    char name[128] = {0};
    int nfd = open(dev, O_RDONLY | O_CLOEXEC);
    if (nfd >= 0) {
        (void)raw_ioctl(nfd, EVIOCGNAME(sizeof name - 1), name);
        close(nfd);
    }
    ic_log("%s: b422 udev-tags dev=%s name=%s tags=0x%x (ID_INPUT=%d TOUCHSCREEN=%d KEY=%d KEYBOARD=%d "
           "MOUSE=%d TOUCHPAD=%d TABLET=%d JOYSTICK=%d SWITCH=%d) EV=0x%llx ABS=0x%llx KEY=0x%llx PROP=0x%llx",
           KPAD_INPUT_BUILD, dev, name[0] ? name : "?", e->tags,
           !!(e->tags & KPAD_TAG_INPUT), !!(e->tags & KPAD_TAG_TOUCHSCREEN),
           !!(e->tags & KPAD_TAG_ID_KEY), !!(e->tags & KPAD_TAG_ID_KEYBOARD),
           !!(e->tags & KPAD_TAG_MOUSE), !!(e->tags & KPAD_TAG_TOUCHPAD),
           !!(e->tags & KPAD_TAG_TABLET), !!(e->tags & KPAD_TAG_JOYSTICK),
           !!(e->tags & KPAD_TAG_SWITCH), e->ev, e->abs, e->key, e->prop);
    return e;
}

static void *kpad_libinput_handle(void)
{
    static void *h;
    static int tried;
    if (!tried) {
        tried = 1;
        h = dlopen("libinput-third-mmi.z.so", RTLD_NOW | RTLD_NOLOAD);
        if (!h) h = dlopen("/system/lib64/libinput-third-mmi.z.so", RTLD_NOW | RTLD_NOLOAD);
    }
    return h;
}

static void resolve_udev_api(void)
{
    if (udev_api_done) return;
    udev_api_done = 1;
    real_udev_prop = (kpad_udev_prop_fn)dlsym(RTLD_NEXT, "udev_device_get_property_value");
    real_udev_devnode = (kpad_udev_devnode_fn)dlsym(RTLD_NEXT, "udev_device_get_devnode");
    if (!real_udev_prop) {
        void *h = kpad_libinput_handle();
        if (h) real_udev_prop = (kpad_udev_prop_fn)dlsym(h, "udev_device_get_property_value");
        if (h && !real_udev_devnode)
            real_udev_devnode = (kpad_udev_devnode_fn)dlsym(h, "udev_device_get_devnode");
    }
    if (!real_udev_prop)
        ic_log("%s: b422 udev_device_get_property_value is not resolvable (RTLD_NEXT/dlopen)", KPAD_INPUT_BUILD);
}

/* libinput's evdev_get_tags() asks udev for the ID_INPUT* properties (and
 * walks the parent chain).  Answer them from the node's capabilities when the
 * shim has no answer. */
const char *udev_device_get_property_value(struct kpad_udev_device *dev, const char *key)
{
    resolve_udev_api();
    if (!real_udev_prop) return NULL;
    const char *v = real_udev_prop(dev, key);
    if (!key) return v;
    if (v) {
        static int logged;
        if (!strncmp(key, "ID_INPUT", 8) && logged < 24) {
            logged++;
            ic_log("%s: b422 udev-prop %s=%s (from udev shim)", KPAD_INPUT_BUILD, key, v);
        }
        return v;
    }
    unsigned int want = 0;
    if (!strcmp(key, "ID_INPUT")) want = KPAD_TAG_INPUT;
    else if (!strcmp(key, "ID_INPUT_KEY")) want = KPAD_TAG_ID_KEY;
    else if (!strcmp(key, "ID_INPUT_KEYBOARD")) want = KPAD_TAG_ID_KEYBOARD;
    else if (!strcmp(key, "ID_INPUT_MOUSE")) want = KPAD_TAG_MOUSE;
    else if (!strcmp(key, "ID_INPUT_TOUCHPAD")) want = KPAD_TAG_TOUCHPAD;
    else if (!strcmp(key, "ID_INPUT_TOUCHSCREEN")) want = KPAD_TAG_TOUCHSCREEN;
    else if (!strcmp(key, "ID_INPUT_TABLET")) want = KPAD_TAG_TABLET;
    else if (!strcmp(key, "ID_INPUT_JOYSTICK")) want = KPAD_TAG_JOYSTICK;
    else if (!strcmp(key, "ID_INPUT_SWITCH")) want = KPAD_TAG_SWITCH;
    else if (!strcmp(key, "ID_INPUT_ACCELEROMETER")) want = KPAD_TAG_ACCELEROMETER;
    else if (!strcmp(key, "ID_INPUT_POINTINGSTICK")) want = KPAD_TAG_POINTINGSTICK;
    if (!want) return NULL;
    if (!real_udev_devnode) return NULL;
    const char *devnode = real_udev_devnode(dev);
    if (!devnode || devnode[0] != '/') return NULL;
    struct kpad_tag_entry *e = kpad_tag_entry(devnode, 1);
    if (!e || !(e->tags & want)) return NULL;
    static int logged_synth;
    if (logged_synth < 48) {
        logged_synth++;
        ic_log("%s: b422 udev-prop %s=1 (synthesized from evdev caps; udev shim returned NULL)",
               KPAD_INPUT_BUILD, key);
    }
    return "1";
}

/* libinput_path_add_device() returning NULL means "tagged as unsupported" or a
 * configure failure; returning a device means libinput accepted it.  This is
 * the single line that decides whether MMI has a touch device at all. */
typedef struct kpad_libinput kpad_libinput;
typedef struct kpad_libinput_device kpad_libinput_device;
typedef kpad_libinput_device *(*kpad_path_add_fn)(kpad_libinput *, const char *);
static kpad_path_add_fn real_path_add;

kpad_libinput_device *libinput_path_add_device(kpad_libinput *li, const char *path)
{
    if (!real_path_add) {
        real_path_add = (kpad_path_add_fn)dlsym(RTLD_NEXT, "libinput_path_add_device");
        if (!real_path_add) {
            void *h = kpad_libinput_handle();
            if (h) real_path_add = (kpad_path_add_fn)dlsym(h, "libinput_path_add_device");
        }
        if (!real_path_add) {
            ic_log("%s: b422 libinput_path_add_device real symbol missing; cannot add %s",
                   KPAD_INPUT_BUILD, path ? path : "?");
            return NULL;
        }
    }
    errno = 0;
    kpad_libinput_device *d = real_path_add(li, path);
    int e = errno;
    ic_log("%s: b422 libinput_path_add_device path=%s -> %s errno=%d",
           KPAD_INPUT_BUILD, path ? path : "?", d ? "device" : "NULL", e);
    return d;
}
