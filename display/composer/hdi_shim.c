/* libdisplay_composer_hdi_impl_1.5.z.so replacement for the Redmi K Pad.
 *
 * HarmonyOS 7 validates every virtual dispatch with Clang CFI, so a fabricated
 * object (own vtable) trips the virtual-base cast check inside libcomposer.
 * Instead this library asks the donor implementation for a real object and then
 * patches that object's vtable in place: the vtable keeps its address and type
 * hash (CFI is satisfied) while the slots point at our handlers, which log the
 * call sequence and will eventually drive the MTK panel through legacy KMS.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <pthread.h>
#include <time.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <errno.h>

#define N_SLOTS 183

static int panel_w = 1880, panel_h = 3008;

static void klog(const char *fmt, ...)
{
    char buf[256];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char line[320];
        int n = snprintf(line, sizeof line, "composer-i: %s\n", buf);
        if (write(fd, line, (size_t)n) < 0) { }
        close(fd);
    }
}

static void crash_handler(int sig, siginfo_t *info, void *ctx)
{
    ucontext_t *u = (ucontext_t *)ctx;
    unsigned long pc = 0, lr = 0;
#if defined(__aarch64__)
    if (u) { pc = (unsigned long)u->uc_mcontext.pc; lr = (unsigned long)u->uc_mcontext.regs[30]; }
#endif
    Dl_info di, li;
    const char *pf = "?", *ps = "?", *lf = "?", *ls = "?";
    unsigned long poff = 0, loff = 0;
    if (dladdr((void *)pc, &di) && di.dli_fname) {
        pf = di.dli_fname; ps = di.dli_sname ? di.dli_sname : "?"; poff = pc - (unsigned long)di.dli_fbase;
    }
    if (dladdr((void *)lr, &li) && li.dli_fname) {
        lf = li.dli_fname; ls = li.dli_sname ? li.dli_sname : "?"; loff = lr - (unsigned long)li.dli_fbase;
    }
    klog("CRASH sig=%d addr=%p pc=%p %s+0x%lx (%s) lr=%p %s+0x%lx (%s)",
         sig, info ? info->si_addr : (void *)0, (void *)pc, pf, poff, ps, (void *)lr, lf, loff, ls);
    signal(sig, SIG_DFL);
    raise(sig);
}

__attribute__((constructor)) static void shim_init(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    sigaction(SIGABRT, &sa, 0); sigaction(SIGILL, &sa, 0);
    klog("shim v3 loaded (donor object + vtable patch)");
}

struct abi_vec { void *b, *e, *c; };
struct mode_info { int32_t width, height; uint32_t freshRate; int32_t id; };

static void fill_capability(void *p)
{
    if (!p) return;
    unsigned char *b = (unsigned char *)p;
    *(int32_t *)(b + 24) = 10;
    *(uint32_t *)(b + 28) = (uint32_t)panel_w;
    *(uint32_t *)(b + 32) = (uint32_t)panel_h;
    *(uint32_t *)(b + 36) = 1;
    *(uint32_t *)(b + 40) = 0;
    *(unsigned char *)(b + 44) = 0;
    *(uint32_t *)(b + 48) = 0;
    klog("filled capability %dx%d", panel_w, panel_h);
}

static int fill_modes(struct abi_vec *v)
{
    if (!v) return -1;
    struct mode_info *m = (struct mode_info *)calloc(1, sizeof *m);
    if (!m) return -1;
    m->width = panel_w; m->height = panel_h; m->freshRate = 60; m->id = 0;
    v->b = m; v->e = (char *)m + sizeof *m; v->c = (char *)m + sizeof *m;
    klog("filled one mode %dx%d@60", panel_w, panel_h);
    return 0;
}

static void *g_hotplug_cb;
static void *g_vblank_cb;
static pthread_once_t g_vblank_once = PTHREAD_ONCE_INIT;

static void *vblank_loop(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 16666666 };
        nanosleep(&ts, NULL);
        void *cb = __atomic_load_n(&g_vblank_cb, __ATOMIC_ACQUIRE);
        if (!cb) continue;
        void **vt = *(void ***)cb;
        if (vt && vt[2]) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t ns = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
            int (*onvblank)(void *, int32_t, int64_t) = (int (*)(void *, int32_t, int64_t))vt[2];
            onvblank(cb, 0, ns);
        }
    }
    return NULL;
}

static void start_vblank_thread(void)
{
    pthread_t tid;
    pthread_create(&tid, NULL, vblank_loop, NULL);
    pthread_detach(tid);
}

static void *g_handlers[N_SLOTS];

static void patch_vtable(void *obj)
{
    void **vt = *(void ***)obj;
    if (!vt) { klog("object %p has no vtable", obj); return; }
    long pagesize = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t)vt & ~(uintptr_t)(pagesize - 1);
    size_t span = ((uintptr_t)vt - page) + 79 * sizeof(void *) + (size_t)pagesize;
    if (mprotect((void *)page, span, PROT_READ | PROT_WRITE) != 0)
        klog("mprotect failed: %d", errno);
    for (int i = 0; i < 79 && i < N_SLOTS; i++) vt[i] = g_handlers[i];
    __builtin___clear_cache((char *)vt, (char *)vt + 79 * sizeof(void *));
    klog("patched vtable %p of object %p", vt, obj);
}

static void *g_donor_result;
static volatile int g_donor_done;

static void *donor_worker(void *arg)
{
    void *(*donor_get)(int) = (void *(*)(int))arg;
    void *obj = donor_get(1);
    g_donor_result = obj;
    __atomic_store_n(&g_donor_done, 1, __ATOMIC_RELEASE);
    klog("donor Get finished in worker: %p", obj);
    return NULL;
}

extern void *Get_impl(int cache);
void *Get_impl(int cache)
{
    static void *cached;
    if (cached) { klog("Get(cache=%d) -> cached %p", cache, cached); return cached; }
    void *h = dlopen("/vendor/lib64/libdc_impl_kirin.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) { klog("donor lib: %s", dlerror()); return NULL; }
    void *(*donor_get)(int) = dlsym(h,
        "_ZN4OHOS3HDI7Display8Composer4V1_525IDisplayComposerInterface3GetEb");
    if (!donor_get) { klog("donor Get missing"); return NULL; }
    klog("calling donor Get(%d) in a worker (2s budget)", cache);
    pthread_t tid;
    if (pthread_create(&tid, NULL, donor_worker, (void *)donor_get) != 0) {
        klog("worker spawn failed");
        return NULL;
    }
    for (int i = 0; i < 20 && !__atomic_load_n(&g_donor_done, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    if (!__atomic_load_n(&g_donor_done, __ATOMIC_ACQUIRE)) {
        klog("donor Get BLOCKED (HDI service unavailable) - giving up");
        return NULL;
    }
    void *obj = g_donor_result;
    klog("donor Get returned %p", obj);
    if (!obj) return NULL;
    cached = obj;
    patch_vtable(obj);
    return obj;
}

__asm__(".global _ZN4OHOS3HDI7Display8Composer4V1_525IDisplayComposerInterface3GetEb\n"
        ".type _ZN4OHOS3HDI7Display8Composer4V1_525IDisplayComposerInterface3GetEb, %function\n"
        "_ZN4OHOS3HDI7Display8Composer4V1_525IDisplayComposerInterface3GetEb: b Get_impl\n");

static long h_0(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[0] dtor0 a=%ld b=%ld", a, b);
    return 0;
}

static long h_1(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[1] dtor1 a=%ld b=%ld", a, b);
    return 0;
}

static long h_2(void *s, long a, long b, long c)
{
    (void)s;
    klog("h[2] RegHotPlugCallback a=%ld b=%ld c=%ld", a, b, c);
    void *cb = (void *)a;
    if ((unsigned long)cb < 0x10000UL) cb = (void *)b;
    __atomic_store_n(&g_hotplug_cb, cb, __ATOMIC_RELEASE);
    return 0;
}

static long h_3(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[3] SetClientBufferCacheCount a=%ld b=%ld", a, b);
    return 0;
}

static long h_4(void *s, long a, long b, long c)
{
    (void)s;
    klog("h[4] RegDisplayVBlankCallback a=%ld b=%ld c=%ld", a, b, c);
    void *cb = (void *)b;
    if ((unsigned long)cb < 0x10000UL) cb = (void *)a;
    __atomic_store_n(&g_vblank_cb, cb, __ATOMIC_RELEASE);
    if (cb) pthread_once(&g_vblank_once, start_vblank_thread);
    return 0;
}

static long h_5(void *s, long a, long b, long c)
{
    (void)s;
    (void)a; (void)c;
    klog("h[5] GetDisplayCapability");
    fill_capability((void *)b);
    return 0;
}

static long h_6(void *s, long a, long b, long c)
{
    (void)s;
    (void)a; (void)c;
    klog("h[6] GetDisplaySupportedModes");
    return fill_modes((struct abi_vec *)b);
}

static long h_7(void *s, long a, long b, long c)
{
    (void)s;
    (void)a; (void)c;
    klog("h[7] GetDisplayMode");
    if (b) *(uint32_t *)b = 0;
    return 0;
}

static long h_8(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[8] SetDisplayMode a=%ld b=%ld", a, b);
    return 0;
}

static long h_9(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[9] GetDisplayPowerStatus a=%ld b=%ld", a, b);
    return 0;
}

static long h_10(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[10] SetDisplayPowerStatus a=%ld b=%ld", a, b);
    return 0;
}

static long h_11(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[11] GetDisplayBacklight a=%ld b=%ld", a, b);
    return 0;
}

static long h_12(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[12] SetDisplayBacklight a=%ld b=%ld", a, b);
    return 0;
}

static long h_13(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[13] SetDisplayVsyncEnabled a=%ld b=%ld", a, b);
    return 0;
}

static long h_14(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[14] CreateLayer a=%ld b=%ld", a, b);
    return 0;
}

static long h_15(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[15] DestroyLayer a=%ld b=%ld", a, b);
    return 0;
}

static long h_16(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[16] SetDisplayClientCrop a=%ld b=%ld", a, b);
    return 0;
}

static long h_17(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[17] GetDisplayReleaseFence a=%ld b=%ld", a, b);
    return 0;
}

static long h_18(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[18] CreateVirtualDisplay a=%ld b=%ld", a, b);
    return 0;
}

static long h_19(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[19] DestroyVirtualDisplay a=%ld b=%ld", a, b);
    return 0;
}

static long h_20(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[20] SetVirtualDisplayBuffer a=%ld b=%ld", a, b);
    return 0;
}

static long h_21(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[21] SetDisplayProperty a=%ld b=%ld", a, b);
    return 0;
}

static long h_22(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[22] GetDisplayProperty a=%ld b=%ld", a, b);
    return 0;
}

static long h_23(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[23] InitCmdRequest a=%ld b=%ld", a, b);
    return 0;
}

static long h_24(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[24] CmdRequest a=%ld b=%ld", a, b);
    return 0;
}

static long h_25(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[25] GetCmdReply a=%ld b=%ld", a, b);
    return 0;
}

static long h_26(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[26] RegSeamlessChangeCallback a=%ld b=%ld", a, b);
    return 0;
}

static long h_27(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[27] GetDisplaySupportedModesExt a=%ld b=%ld", a, b);
    return 0;
}

static long h_28(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[28] SetDisplayModeAsync a=%ld b=%ld", a, b);
    return 0;
}

static long h_29(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[29] GetDisplayVBlankPeriod a=%ld b=%ld", a, b);
    return 0;
}

static long h_30(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[30] SetLayerPerFrameParameter a=%ld b=%ld", a, b);
    return 0;
}

static long h_31(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[31] GetSupportedLayerPerFrameParameterKey a=%ld b=%ld", a, b);
    return 0;
}

static long h_32(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[32] SetDisplayOverlayResolution a=%ld b=%ld", a, b);
    return 0;
}

static long h_33(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[33] RegRefreshCallback a=%ld b=%ld", a, b);
    return 0;
}

static long h_34(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[34] GetDisplaySupportedColorGamuts a=%ld b=%ld", a, b);
    return 0;
}

static long h_35(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[35] GetHDRCapabilityInfos a=%ld b=%ld", a, b);
    return 0;
}

static long h_36(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[36] RegDisplayVBlankIdleCallback a=%ld b=%ld", a, b);
    return 0;
}

static long h_37(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[37] ClearClientBuffer a=%ld b=%ld", a, b);
    return 0;
}

static long h_38(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[38] ClearLayerBuffer a=%ld b=%ld", a, b);
    return 0;
}

static long h_39(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[39] UpdateHardwareCursor a=%ld b=%ld", a, b);
    return 0;
}

static long h_40(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[40] EnableHardwareCursorStats a=%ld b=%ld", a, b);
    return 0;
}

static long h_41(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[41] GetHardwareCursorStats a=%ld b=%ld", a, b);
    return 0;
}

static long h_42(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[42] SetDisplayActiveRegion a=%ld b=%ld", a, b);
    return 0;
}

static long h_43(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[43] FastPresent a=%ld b=%ld", a, b);
    return 0;
}

static long h_44(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[44] GetDisplayIdentificationData a=%ld b=%ld", a, b);
    return 0;
}

static long h_45(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[45] RegHwcEventCallback a=%ld b=%ld", a, b);
    return 0;
}

static long h_46(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[46] GetSupportLayerType a=%ld b=%ld", a, b);
    return 0;
}

static long h_47(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[47] SetTunnelLayerId a=%ld b=%ld", a, b);
    return 0;
}

static long h_48(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[48] SetTunnelLayerProperty a=%ld b=%ld", a, b);
    return 0;
}

static long h_49(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[49] SetTunnelLayerPosition a=%ld b=%ld", a, b);
    return 0;
}

static long h_50(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[50] SetTunnelLayerBuffer a=%ld b=%ld", a, b);
    return 0;
}

static long h_51(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[51] CommitTunnelLayer a=%ld b=%ld", a, b);
    return 0;
}

static long h_52(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[52] GetPanelPowerStatus a=%ld b=%ld", a, b);
    return 0;
}

static long h_53(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[53] InitSMQInfo a=%ld b=%ld", a, b);
    return 0;
}

static long h_54(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[54] DoCmdRequest a=%ld b=%ld", a, b);
    return 0;
}

static long h_55(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[55] GetDisplayConnectionType a=%ld b=%ld", a, b);
    return 0;
}

static long h_56(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[56] GetDisplayClientTargetProperty a=%ld b=%ld", a, b);
    return 0;
}

static long h_57(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[57] SetDisplayColorGamut a=%ld b=%ld", a, b);
    return 0;
}

static long h_58(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[58] GetDisplayVCPFeature a=%ld b=%ld", a, b);
    return 0;
}

static long h_59(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[59] SetDisplayVCPFeature a=%ld b=%ld", a, b);
    return 0;
}

static long h_60(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[60] GetLayerColor a=%ld b=%ld", a, b);
    return 0;
}

static long h_61(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[61] extra0 a=%ld b=%ld", a, b);
    return 0;
}

static long h_62(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[62] extra1 a=%ld b=%ld", a, b);
    return 0;
}

static long h_63(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[63] extra2 a=%ld b=%ld", a, b);
    return 0;
}

static long h_64(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[64] extra3 a=%ld b=%ld", a, b);
    return 0;
}

static long h_65(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[65] extra4 a=%ld b=%ld", a, b);
    return 0;
}

static long h_66(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[66] extra5 a=%ld b=%ld", a, b);
    return 0;
}

static long h_67(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[67] extra6 a=%ld b=%ld", a, b);
    return 0;
}

static long h_68(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[68] extra7 a=%ld b=%ld", a, b);
    return 0;
}

static long h_69(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[69] extra8 a=%ld b=%ld", a, b);
    return 0;
}

static long h_70(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[70] extra9 a=%ld b=%ld", a, b);
    return 0;
}

static long h_71(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[71] extra10 a=%ld b=%ld", a, b);
    return 0;
}

static long h_72(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[72] extra11 a=%ld b=%ld", a, b);
    return 0;
}

static long h_73(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[73] extra12 a=%ld b=%ld", a, b);
    return 0;
}

static long h_74(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[74] extra13 a=%ld b=%ld", a, b);
    return 0;
}

static long h_75(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[75] extra14 a=%ld b=%ld", a, b);
    return 0;
}

static long h_76(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[76] extra15 a=%ld b=%ld", a, b);
    return 0;
}

static long h_77(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[77] extra16 a=%ld b=%ld", a, b);
    return 0;
}

static long h_78(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[78] extra17 a=%ld b=%ld", a, b);
    return 0;
}

static long h_79(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[79] extra18 a=%ld b=%ld", a, b);
    return 0;
}

static long h_80(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[80] extra19 a=%ld b=%ld", a, b);
    return 0;
}

static long h_81(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[81] extra20 a=%ld b=%ld", a, b);
    return 0;
}

static long h_82(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[82] extra21 a=%ld b=%ld", a, b);
    return 0;
}

static long h_83(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[83] extra22 a=%ld b=%ld", a, b);
    return 0;
}

static long h_84(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[84] extra23 a=%ld b=%ld", a, b);
    return 0;
}

static long h_85(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[85] extra24 a=%ld b=%ld", a, b);
    return 0;
}

static long h_86(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[86] extra25 a=%ld b=%ld", a, b);
    return 0;
}

static long h_87(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[87] extra26 a=%ld b=%ld", a, b);
    return 0;
}

static long h_88(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[88] extra27 a=%ld b=%ld", a, b);
    return 0;
}

static long h_89(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[89] extra28 a=%ld b=%ld", a, b);
    return 0;
}

static long h_90(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[90] extra29 a=%ld b=%ld", a, b);
    return 0;
}

static long h_91(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[91] extra30 a=%ld b=%ld", a, b);
    return 0;
}

static long h_92(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[92] extra31 a=%ld b=%ld", a, b);
    return 0;
}

static long h_93(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[93] extra32 a=%ld b=%ld", a, b);
    return 0;
}

static long h_94(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[94] extra33 a=%ld b=%ld", a, b);
    return 0;
}

static long h_95(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[95] extra34 a=%ld b=%ld", a, b);
    return 0;
}

static long h_96(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[96] extra35 a=%ld b=%ld", a, b);
    return 0;
}

static long h_97(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[97] extra36 a=%ld b=%ld", a, b);
    return 0;
}

static long h_98(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[98] extra37 a=%ld b=%ld", a, b);
    return 0;
}

static long h_99(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[99] extra38 a=%ld b=%ld", a, b);
    return 0;
}

static long h_100(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[100] extra39 a=%ld b=%ld", a, b);
    return 0;
}

static long h_101(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[101] extra40 a=%ld b=%ld", a, b);
    return 0;
}

static long h_102(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[102] extra41 a=%ld b=%ld", a, b);
    return 0;
}

static long h_103(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[103] extra42 a=%ld b=%ld", a, b);
    return 0;
}

static long h_104(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[104] extra43 a=%ld b=%ld", a, b);
    return 0;
}

static long h_105(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[105] extra44 a=%ld b=%ld", a, b);
    return 0;
}

static long h_106(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[106] extra45 a=%ld b=%ld", a, b);
    return 0;
}

static long h_107(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[107] extra46 a=%ld b=%ld", a, b);
    return 0;
}

static long h_108(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[108] extra47 a=%ld b=%ld", a, b);
    return 0;
}

static long h_109(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[109] extra48 a=%ld b=%ld", a, b);
    return 0;
}

static long h_110(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[110] extra49 a=%ld b=%ld", a, b);
    return 0;
}

static long h_111(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[111] extra50 a=%ld b=%ld", a, b);
    return 0;
}

static long h_112(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[112] extra51 a=%ld b=%ld", a, b);
    return 0;
}

static long h_113(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[113] extra52 a=%ld b=%ld", a, b);
    return 0;
}

static long h_114(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[114] extra53 a=%ld b=%ld", a, b);
    return 0;
}

static long h_115(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[115] extra54 a=%ld b=%ld", a, b);
    return 0;
}

static long h_116(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[116] extra55 a=%ld b=%ld", a, b);
    return 0;
}

static long h_117(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[117] extra56 a=%ld b=%ld", a, b);
    return 0;
}

static long h_118(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[118] extra57 a=%ld b=%ld", a, b);
    return 0;
}

static long h_119(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[119] extra58 a=%ld b=%ld", a, b);
    return 0;
}

static long h_120(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[120] extra59 a=%ld b=%ld", a, b);
    return 0;
}

static long h_121(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[121] extra60 a=%ld b=%ld", a, b);
    return 0;
}

static long h_122(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[122] extra61 a=%ld b=%ld", a, b);
    return 0;
}

static long h_123(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[123] extra62 a=%ld b=%ld", a, b);
    return 0;
}

static long h_124(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[124] extra63 a=%ld b=%ld", a, b);
    return 0;
}

static long h_125(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[125] extra64 a=%ld b=%ld", a, b);
    return 0;
}

static long h_126(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[126] extra65 a=%ld b=%ld", a, b);
    return 0;
}

static long h_127(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[127] extra66 a=%ld b=%ld", a, b);
    return 0;
}

static long h_128(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[128] extra67 a=%ld b=%ld", a, b);
    return 0;
}

static long h_129(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[129] extra68 a=%ld b=%ld", a, b);
    return 0;
}

static long h_130(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[130] extra69 a=%ld b=%ld", a, b);
    return 0;
}

static long h_131(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[131] extra70 a=%ld b=%ld", a, b);
    return 0;
}

static long h_132(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[132] extra71 a=%ld b=%ld", a, b);
    return 0;
}

static long h_133(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[133] extra72 a=%ld b=%ld", a, b);
    return 0;
}

static long h_134(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[134] extra73 a=%ld b=%ld", a, b);
    return 0;
}

static long h_135(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[135] extra74 a=%ld b=%ld", a, b);
    return 0;
}

static long h_136(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[136] extra75 a=%ld b=%ld", a, b);
    return 0;
}

static long h_137(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[137] extra76 a=%ld b=%ld", a, b);
    return 0;
}

static long h_138(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[138] extra77 a=%ld b=%ld", a, b);
    return 0;
}

static long h_139(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[139] extra78 a=%ld b=%ld", a, b);
    return 0;
}

static long h_140(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[140] extra79 a=%ld b=%ld", a, b);
    return 0;
}

static long h_141(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[141] extra80 a=%ld b=%ld", a, b);
    return 0;
}

static long h_142(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[142] extra81 a=%ld b=%ld", a, b);
    return 0;
}

static long h_143(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[143] extra82 a=%ld b=%ld", a, b);
    return 0;
}

static long h_144(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[144] extra83 a=%ld b=%ld", a, b);
    return 0;
}

static long h_145(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[145] extra84 a=%ld b=%ld", a, b);
    return 0;
}

static long h_146(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[146] extra85 a=%ld b=%ld", a, b);
    return 0;
}

static long h_147(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[147] extra86 a=%ld b=%ld", a, b);
    return 0;
}

static long h_148(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[148] extra87 a=%ld b=%ld", a, b);
    return 0;
}

static long h_149(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[149] extra88 a=%ld b=%ld", a, b);
    return 0;
}

static long h_150(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[150] extra89 a=%ld b=%ld", a, b);
    return 0;
}

static long h_151(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[151] extra90 a=%ld b=%ld", a, b);
    return 0;
}

static long h_152(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[152] extra91 a=%ld b=%ld", a, b);
    return 0;
}

static long h_153(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[153] extra92 a=%ld b=%ld", a, b);
    return 0;
}

static long h_154(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[154] extra93 a=%ld b=%ld", a, b);
    return 0;
}

static long h_155(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[155] extra94 a=%ld b=%ld", a, b);
    return 0;
}

static long h_156(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[156] extra95 a=%ld b=%ld", a, b);
    return 0;
}

static long h_157(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[157] extra96 a=%ld b=%ld", a, b);
    return 0;
}

static long h_158(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[158] extra97 a=%ld b=%ld", a, b);
    return 0;
}

static long h_159(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[159] extra98 a=%ld b=%ld", a, b);
    return 0;
}

static long h_160(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[160] extra99 a=%ld b=%ld", a, b);
    return 0;
}

static long h_161(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[161] extra100 a=%ld b=%ld", a, b);
    return 0;
}

static long h_162(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[162] extra101 a=%ld b=%ld", a, b);
    return 0;
}

static long h_163(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[163] extra102 a=%ld b=%ld", a, b);
    return 0;
}

static long h_164(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[164] extra103 a=%ld b=%ld", a, b);
    return 0;
}

static long h_165(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[165] extra104 a=%ld b=%ld", a, b);
    return 0;
}

static long h_166(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[166] extra105 a=%ld b=%ld", a, b);
    return 0;
}

static long h_167(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[167] extra106 a=%ld b=%ld", a, b);
    return 0;
}

static long h_168(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[168] extra107 a=%ld b=%ld", a, b);
    return 0;
}

static long h_169(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[169] extra108 a=%ld b=%ld", a, b);
    return 0;
}

static long h_170(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[170] extra109 a=%ld b=%ld", a, b);
    return 0;
}

static long h_171(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[171] extra110 a=%ld b=%ld", a, b);
    return 0;
}

static long h_172(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[172] extra111 a=%ld b=%ld", a, b);
    return 0;
}

static long h_173(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[173] extra112 a=%ld b=%ld", a, b);
    return 0;
}

static long h_174(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[174] extra113 a=%ld b=%ld", a, b);
    return 0;
}

static long h_175(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[175] extra114 a=%ld b=%ld", a, b);
    return 0;
}

static long h_176(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[176] extra115 a=%ld b=%ld", a, b);
    return 0;
}

static long h_177(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[177] extra116 a=%ld b=%ld", a, b);
    return 0;
}

static long h_178(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[178] extra117 a=%ld b=%ld", a, b);
    return 0;
}

static long h_179(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[179] extra118 a=%ld b=%ld", a, b);
    return 0;
}

static long h_180(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[180] extra119 a=%ld b=%ld", a, b);
    return 0;
}

static long h_181(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[181] extra120 a=%ld b=%ld", a, b);
    return 0;
}

static long h_182(void *s, long a, long b, long c)
{
    (void)s;
    (void)c;
    klog("h[182] extra121 a=%ld b=%ld", a, b);
    return 0;
}

__attribute__((constructor)) static void build_handlers(void)
{
    g_handlers[0] = (void *)h_0;
    g_handlers[1] = (void *)h_1;
    g_handlers[2] = (void *)h_2;
    g_handlers[3] = (void *)h_3;
    g_handlers[4] = (void *)h_4;
    g_handlers[5] = (void *)h_5;
    g_handlers[6] = (void *)h_6;
    g_handlers[7] = (void *)h_7;
    g_handlers[8] = (void *)h_8;
    g_handlers[9] = (void *)h_9;
    g_handlers[10] = (void *)h_10;
    g_handlers[11] = (void *)h_11;
    g_handlers[12] = (void *)h_12;
    g_handlers[13] = (void *)h_13;
    g_handlers[14] = (void *)h_14;
    g_handlers[15] = (void *)h_15;
    g_handlers[16] = (void *)h_16;
    g_handlers[17] = (void *)h_17;
    g_handlers[18] = (void *)h_18;
    g_handlers[19] = (void *)h_19;
    g_handlers[20] = (void *)h_20;
    g_handlers[21] = (void *)h_21;
    g_handlers[22] = (void *)h_22;
    g_handlers[23] = (void *)h_23;
    g_handlers[24] = (void *)h_24;
    g_handlers[25] = (void *)h_25;
    g_handlers[26] = (void *)h_26;
    g_handlers[27] = (void *)h_27;
    g_handlers[28] = (void *)h_28;
    g_handlers[29] = (void *)h_29;
    g_handlers[30] = (void *)h_30;
    g_handlers[31] = (void *)h_31;
    g_handlers[32] = (void *)h_32;
    g_handlers[33] = (void *)h_33;
    g_handlers[34] = (void *)h_34;
    g_handlers[35] = (void *)h_35;
    g_handlers[36] = (void *)h_36;
    g_handlers[37] = (void *)h_37;
    g_handlers[38] = (void *)h_38;
    g_handlers[39] = (void *)h_39;
    g_handlers[40] = (void *)h_40;
    g_handlers[41] = (void *)h_41;
    g_handlers[42] = (void *)h_42;
    g_handlers[43] = (void *)h_43;
    g_handlers[44] = (void *)h_44;
    g_handlers[45] = (void *)h_45;
    g_handlers[46] = (void *)h_46;
    g_handlers[47] = (void *)h_47;
    g_handlers[48] = (void *)h_48;
    g_handlers[49] = (void *)h_49;
    g_handlers[50] = (void *)h_50;
    g_handlers[51] = (void *)h_51;
    g_handlers[52] = (void *)h_52;
    g_handlers[53] = (void *)h_53;
    g_handlers[54] = (void *)h_54;
    g_handlers[55] = (void *)h_55;
    g_handlers[56] = (void *)h_56;
    g_handlers[57] = (void *)h_57;
    g_handlers[58] = (void *)h_58;
    g_handlers[59] = (void *)h_59;
    g_handlers[60] = (void *)h_60;
    g_handlers[61] = (void *)h_61;
    g_handlers[62] = (void *)h_62;
    g_handlers[63] = (void *)h_63;
    g_handlers[64] = (void *)h_64;
    g_handlers[65] = (void *)h_65;
    g_handlers[66] = (void *)h_66;
    g_handlers[67] = (void *)h_67;
    g_handlers[68] = (void *)h_68;
    g_handlers[69] = (void *)h_69;
    g_handlers[70] = (void *)h_70;
    g_handlers[71] = (void *)h_71;
    g_handlers[72] = (void *)h_72;
    g_handlers[73] = (void *)h_73;
    g_handlers[74] = (void *)h_74;
    g_handlers[75] = (void *)h_75;
    g_handlers[76] = (void *)h_76;
    g_handlers[77] = (void *)h_77;
    g_handlers[78] = (void *)h_78;
    g_handlers[79] = (void *)h_79;
    g_handlers[80] = (void *)h_80;
    g_handlers[81] = (void *)h_81;
    g_handlers[82] = (void *)h_82;
    g_handlers[83] = (void *)h_83;
    g_handlers[84] = (void *)h_84;
    g_handlers[85] = (void *)h_85;
    g_handlers[86] = (void *)h_86;
    g_handlers[87] = (void *)h_87;
    g_handlers[88] = (void *)h_88;
    g_handlers[89] = (void *)h_89;
    g_handlers[90] = (void *)h_90;
    g_handlers[91] = (void *)h_91;
    g_handlers[92] = (void *)h_92;
    g_handlers[93] = (void *)h_93;
    g_handlers[94] = (void *)h_94;
    g_handlers[95] = (void *)h_95;
    g_handlers[96] = (void *)h_96;
    g_handlers[97] = (void *)h_97;
    g_handlers[98] = (void *)h_98;
    g_handlers[99] = (void *)h_99;
    g_handlers[100] = (void *)h_100;
    g_handlers[101] = (void *)h_101;
    g_handlers[102] = (void *)h_102;
    g_handlers[103] = (void *)h_103;
    g_handlers[104] = (void *)h_104;
    g_handlers[105] = (void *)h_105;
    g_handlers[106] = (void *)h_106;
    g_handlers[107] = (void *)h_107;
    g_handlers[108] = (void *)h_108;
    g_handlers[109] = (void *)h_109;
    g_handlers[110] = (void *)h_110;
    g_handlers[111] = (void *)h_111;
    g_handlers[112] = (void *)h_112;
    g_handlers[113] = (void *)h_113;
    g_handlers[114] = (void *)h_114;
    g_handlers[115] = (void *)h_115;
    g_handlers[116] = (void *)h_116;
    g_handlers[117] = (void *)h_117;
    g_handlers[118] = (void *)h_118;
    g_handlers[119] = (void *)h_119;
    g_handlers[120] = (void *)h_120;
    g_handlers[121] = (void *)h_121;
    g_handlers[122] = (void *)h_122;
    g_handlers[123] = (void *)h_123;
    g_handlers[124] = (void *)h_124;
    g_handlers[125] = (void *)h_125;
    g_handlers[126] = (void *)h_126;
    g_handlers[127] = (void *)h_127;
    g_handlers[128] = (void *)h_128;
    g_handlers[129] = (void *)h_129;
    g_handlers[130] = (void *)h_130;
    g_handlers[131] = (void *)h_131;
    g_handlers[132] = (void *)h_132;
    g_handlers[133] = (void *)h_133;
    g_handlers[134] = (void *)h_134;
    g_handlers[135] = (void *)h_135;
    g_handlers[136] = (void *)h_136;
    g_handlers[137] = (void *)h_137;
    g_handlers[138] = (void *)h_138;
    g_handlers[139] = (void *)h_139;
    g_handlers[140] = (void *)h_140;
    g_handlers[141] = (void *)h_141;
    g_handlers[142] = (void *)h_142;
    g_handlers[143] = (void *)h_143;
    g_handlers[144] = (void *)h_144;
    g_handlers[145] = (void *)h_145;
    g_handlers[146] = (void *)h_146;
    g_handlers[147] = (void *)h_147;
    g_handlers[148] = (void *)h_148;
    g_handlers[149] = (void *)h_149;
    g_handlers[150] = (void *)h_150;
    g_handlers[151] = (void *)h_151;
    g_handlers[152] = (void *)h_152;
    g_handlers[153] = (void *)h_153;
    g_handlers[154] = (void *)h_154;
    g_handlers[155] = (void *)h_155;
    g_handlers[156] = (void *)h_156;
    g_handlers[157] = (void *)h_157;
    g_handlers[158] = (void *)h_158;
    g_handlers[159] = (void *)h_159;
    g_handlers[160] = (void *)h_160;
    g_handlers[161] = (void *)h_161;
    g_handlers[162] = (void *)h_162;
    g_handlers[163] = (void *)h_163;
    g_handlers[164] = (void *)h_164;
    g_handlers[165] = (void *)h_165;
    g_handlers[166] = (void *)h_166;
    g_handlers[167] = (void *)h_167;
    g_handlers[168] = (void *)h_168;
    g_handlers[169] = (void *)h_169;
    g_handlers[170] = (void *)h_170;
    g_handlers[171] = (void *)h_171;
    g_handlers[172] = (void *)h_172;
    g_handlers[173] = (void *)h_173;
    g_handlers[174] = (void *)h_174;
    g_handlers[175] = (void *)h_175;
    g_handlers[176] = (void *)h_176;
    g_handlers[177] = (void *)h_177;
    g_handlers[178] = (void *)h_178;
    g_handlers[179] = (void *)h_179;
    g_handlers[180] = (void *)h_180;
    g_handlers[181] = (void *)h_181;
    g_handlers[182] = (void *)h_182;
}
