/* Probe HarmonyOS graphics on the MTK K Pad, talking to Mesa's EGL directly.
 * Goal: find out whether CPU (llvmpipe/swrast) rendering is usable, which is
 * the only viable path here because the vendor GPU blob ships an entire Android
 * graphics stack and the kernel exposes ARM kbase rather than panfrost. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <errno.h>

typedef void *EGLDisplay, *EGLContext, *EGLSurface, *EGLConfig;
typedef unsigned int EGLenum, EGLBoolean;
typedef int32_t EGLint;
typedef unsigned int GLenum, GLbitfield;
typedef float GLfloat;
typedef unsigned char GLubyte;

#define EGL_NO_DISPLAY ((void *)0)
#define EGL_NO_CONTEXT ((void *)0)
#define EGL_NO_SURFACE ((void *)0)
#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_EXTENSIONS 0x3055
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_NONE 0x3038
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_OPENGL_ES3_BIT 0x00000040
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_PLATFORM_DEVICE_EXT 0x313F
#define EGL_CONTEXT_CLIENT_VERSION 0x3098

#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401

static void klog(const char *fmt, ...)
{
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char line[560];
        int n = snprintf(line, sizeof line, "gpu-probe: %s\n", buf);
        if (write(fd, line, (size_t)n) < 0) { }
        close(fd);
    }
}

static void ensure_render_node(void)
{
    /* Mesa's platforms look for a DRM render node; MTK exposes card0 and
     * renderD128, but the DSU initramfs starts with an empty /dev. */
    mkdir("/dev/dri", 0755);
    const char *paths[] = { "/sys/class/drm/renderD128/dev", NULL };
    for (int i = 0; paths[i]; i++) {
        int f = open(paths[i], O_RDONLY | O_CLOEXEC);
        if (f < 0) { klog("no %s", paths[i]); continue; }
        char b[64] = {0};
        ssize_t n = read(f, b, sizeof b - 1);
        close(f);
        unsigned maj, min;
        if (n > 0 && sscanf(b, "%u:%u", &maj, &min) == 2) {
            if (mknod("/dev/dri/renderD128", S_IFCHR | 0666, makedev(maj, min)) == 0)
                klog("created /dev/dri/renderD128 %u:%u", maj, min);
            else
                klog("mknod renderD128 failed: %d", errno);
        }
    }
}

/* Path 1: the OHOS EGL wrapper loads whatever libEGL_impl.so points at, which
 * we have redirected to Huawei's Mesa build. That implementation talks to the
 * OHOS surface/NativeWindow stack instead of a DRM render node. */
static int try_ohos_wrapper(void)
{
    void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_GLOBAL);
    if (!egl) { klog("wrapper: dlopen libEGL.so failed: %s", dlerror()); return -1; }
    EGLDisplay (*getDisplay)(void *) = dlsym(egl, "eglGetDisplay");
    EGLBoolean (*initialize)(EGLDisplay, EGLint *, EGLint *) = dlsym(egl, "eglInitialize");
    const char *(*queryString)(EGLDisplay, EGLint) = dlsym(egl, "eglQueryString");
    EGLBoolean (*bindAPI)(EGLenum) = dlsym(egl, "eglBindAPI");
    EGLBoolean (*chooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = dlsym(egl, "eglChooseConfig");
    EGLContext (*createContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = dlsym(egl, "eglCreateContext");
    EGLSurface (*createPbufferSurface)(EGLDisplay, EGLConfig, const EGLint *) = dlsym(egl, "eglCreatePbufferSurface");
    EGLBoolean (*makeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = dlsym(egl, "eglMakeCurrent");
    EGLint (*getError)(void) = dlsym(egl, "eglGetError");
    if (!getDisplay || !initialize) { klog("wrapper: entry points missing"); return -1; }
    EGLDisplay dpy = getDisplay(EGL_DEFAULT_DISPLAY);
    klog("wrapper: display=%p", dpy);
    if (dpy == EGL_NO_DISPLAY) { klog("wrapper: no display"); return -1; }
    EGLint mj = 0, mn = 0;
    if (!initialize(dpy, &mj, &mn)) {
        klog("wrapper: eglInitialize FAILED 0x%x", getError ? getError() : -1);
        return -1;
    }
    klog("wrapper: EGL %d.%d vendor=%s version=%s", mj, mn,
         queryString ? queryString(dpy, EGL_VENDOR) : "?",
         queryString ? queryString(dpy, EGL_VERSION) : "?");
    bindAPI(EGL_OPENGL_ES_API);
    EGLint cfgattr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig cfg = NULL;
    EGLint n = 0;
    if (!chooseConfig || !chooseConfig(dpy, cfgattr, &cfg, 1, &n) || n < 1) {
        klog("wrapper: chooseConfig FAILED 0x%x", getError ? getError() : -1);
        return -1;
    }
    EGLint ctxattr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = createContext(dpy, cfg, EGL_NO_CONTEXT, ctxattr);
    if (ctx == EGL_NO_CONTEXT) { klog("wrapper: createContext FAILED 0x%x", getError ? getError() : -1); return -1; }
    EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
    EGLSurface surf = createPbufferSurface(dpy, cfg, pb);
    if (surf == EGL_NO_SURFACE) { klog("wrapper: pbuffer FAILED 0x%x", getError ? getError() : -1); return -1; }
    if (!makeCurrent(dpy, surf, surf, ctx)) { klog("wrapper: makeCurrent FAILED 0x%x", getError ? getError() : -1); return -1; }
    void *gl = dlopen("libGLESv3.so", RTLD_NOW | RTLD_GLOBAL);
    if (!gl) { klog("wrapper: no GLES"); return -1; }
    const GLubyte *(*getString)(GLenum) = dlsym(gl, "glGetString");
    void (*clearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = dlsym(gl, "glClearColor");
    void (*clear)(GLbitfield) = dlsym(gl, "glClear");
    void (*readPixels)(int, int, int, int, GLenum, GLenum, void *) = dlsym(gl, "glReadPixels");
    if (getString) {
        klog("wrapper: GL_RENDERER=%s", (const char *)getString(GL_RENDERER));
        klog("wrapper: GL_VERSION=%s", (const char *)getString(GL_VERSION));
    }
    if (clearColor && clear && readPixels) {
        clearColor(0.25f, 0.5f, 0.75f, 1.0f);
        clear(GL_COLOR_BUFFER_BIT);
        unsigned char px[4] = { 0, 0, 0, 0 };
        readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        klog("wrapper: readPixels = %02x %02x %02x %02x", px[0], px[1], px[2], px[3]);
    }
    klog("wrapper: SUCCESS");
    return 0;
}

static void probe_crash(int sig, siginfo_t *info, void *ctx)
{
    ucontext_t *u = (ucontext_t *)ctx;
    unsigned long pc = 0;
#if defined(__aarch64__)
    if (u) pc = (unsigned long)u->uc_mcontext.pc;
#endif
    klog("CRASH sig=%d addr=%p pc=%p", sig, info ? info->si_addr : (void *)0, (void *)pc);
    _exit(1);
}

static void probe_alarm(int sig)
{
    (void)sig;
    klog("TIMEOUT: probe stuck for 20s, exiting");
    _exit(2);
}

int main(void)
{
    { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = probe_crash;
      sa.sa_flags = SA_SIGINFO | SA_NODEFER;
      sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGILL, &sa, 0);
      signal(SIGALRM, probe_alarm); alarm(20); }
    klog("=== probe v4 (OHOS wrapper -> Mesa impl, then direct Mesa) ===");
    mkdir("/data/harmony-logs", 0755);
    int logfd = open("/data/harmony-logs/mesa.log", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (logfd >= 0) { dup2(logfd, 2); }
    ensure_render_node();
    if (try_ohos_wrapper() == 0) { klog("=== probe v4 done (wrapper path) ==="); return 0; }
    setenv("GALLIUM_DRIVER", "swrast", 0);
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 0);
    setenv("MESA_LOADER_DRIVER_OVERRIDE", "swrast", 0);
    setenv("MESA_DEBUG", "1", 0);
    setenv("LIBGL_DEBUG", "verbose", 0);

    void *egl = dlopen("libEGL_mesa.so", RTLD_NOW | RTLD_GLOBAL);
    if (!egl) { klog("dlopen libEGL_mesa.so failed: %s", dlerror()); return 1; }
    klog("libEGL_mesa.so loaded");

    EGLDisplay (*getPlatformDisplay)(EGLenum, void *, const EGLint *) = dlsym(egl, "eglGetPlatformDisplay");
    EGLDisplay (*getDisplay)(void *) = dlsym(egl, "eglGetDisplay");
    EGLBoolean (*initialize)(EGLDisplay, EGLint *, EGLint *) = dlsym(egl, "eglInitialize");
    const char *(*queryString)(EGLDisplay, EGLint) = dlsym(egl, "eglQueryString");
    EGLBoolean (*bindAPI)(EGLenum) = dlsym(egl, "eglBindAPI");
    EGLBoolean (*chooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = dlsym(egl, "eglChooseConfig");
    EGLContext (*createContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = dlsym(egl, "eglCreateContext");
    EGLSurface (*createPbufferSurface)(EGLDisplay, EGLConfig, const EGLint *) = dlsym(egl, "eglCreatePbufferSurface");
    EGLBoolean (*makeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = dlsym(egl, "eglMakeCurrent");
    EGLint (*getError)(void) = dlsym(egl, "eglGetError");
    if (!initialize || !getPlatformDisplay) { klog("EGL entry points missing"); return 1; }

    EGLDisplay (*getProcAddress)(const char *) = dlsym(egl, "eglGetProcAddress");
    typedef void *EGLDeviceEXT;
    EGLBoolean (*queryDevicesEXT)(EGLint, EGLDeviceEXT *, EGLint *) =
        getProcAddress ? (EGLBoolean (*)(EGLint, EGLDeviceEXT *, EGLint *))getProcAddress("eglQueryDevicesEXT") : NULL;
    const char *(*queryDeviceStringEXT)(EGLDeviceEXT, EGLint) =
        getProcAddress ? (const char *(*)(EGLDeviceEXT, EGLint))getProcAddress("eglQueryDeviceStringEXT") : NULL;
    klog("ext: queryDevicesEXT=%p queryDeviceStringEXT=%p", queryDevicesEXT, queryDeviceStringEXT);

    EGLDisplay candidates[4] = { 0 };
    const char *candnames[4] = { 0 };
    int ncand = 0;
    candidates[ncand] = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    candnames[ncand++] = "surfaceless";
    if (queryDevicesEXT && queryDeviceStringEXT) {
        EGLDeviceEXT devs[8];
        EGLint ndev = 0;
        if (queryDevicesEXT(8, devs, &ndev)) {
            klog("devices: %d", ndev);
            for (EGLint i = 0; i < ndev && ncand < 4; i++) {
                const char *e = queryDeviceStringEXT(devs[i], EGL_EXTENSIONS);
                klog("  dev[%d] %.80s", i, e ? e : "(null)");
                candidates[ncand] = getPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devs[i], NULL);
                candnames[ncand++] = "device";
            }
        } else {
            klog("queryDevicesEXT failed 0x%x", getError ? getError() : -1);
        }
    }
    if (getDisplay && ncand < 4) {
        candidates[ncand] = getDisplay(EGL_DEFAULT_DISPLAY);
        candnames[ncand++] = "default";
    }

    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLint major = 0, minor = 0;
    for (int i = 0; i < ncand && dpy == EGL_NO_DISPLAY; i++) {
        klog("try %s display=%p", candnames[i], candidates[i]);
        if (candidates[i] == EGL_NO_DISPLAY) continue;
        EGLint mj = 0, mn = 0;
        if (initialize(candidates[i], &mj, &mn)) {
            dpy = candidates[i];
            major = mj; minor = mn;
            klog("%s platform OK: EGL %d.%d", candnames[i], major, minor);
        } else {
            klog("%s eglInitialize FAILED 0x%x", candnames[i], getError ? getError() : -1);
        }
    }
    if (dpy == EGL_NO_DISPLAY) { klog("no usable EGL display"); return 1; }
    klog("EGL %d.%d vendor=%s version=%s", major, minor,
         queryString ? queryString(dpy, EGL_VENDOR) : "?",
         queryString ? queryString(dpy, EGL_VERSION) : "?");
    const char *exts = queryString ? queryString(dpy, EGL_EXTENSIONS) : NULL;
    klog("extensions: %.200s", exts ? exts : "(none)");

    bindAPI(EGL_OPENGL_ES_API);
    EGLint cfgattr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                         EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                         EGL_NONE };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!chooseConfig || !chooseConfig(dpy, cfgattr, &cfg, 1, &ncfg) || ncfg < 1) {
        klog("eglChooseConfig FAILED 0x%x", getError ? getError() : -1);
        return 1;
    }
    klog("chooseConfig ok n=%d", ncfg);
    EGLint ctxattr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = createContext(dpy, cfg, EGL_NO_CONTEXT, ctxattr);
    if (ctx == EGL_NO_CONTEXT) { klog("eglCreateContext FAILED 0x%x", getError ? getError() : -1); return 1; }
    EGLint pbattr[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
    EGLSurface surf = createPbufferSurface(dpy, cfg, pbattr);
    if (surf == EGL_NO_SURFACE) { klog("pbuffer FAILED 0x%x", getError ? getError() : -1); return 1; }
    if (!makeCurrent(dpy, surf, surf, ctx)) { klog("makeCurrent FAILED 0x%x", getError ? getError() : -1); return 1; }
    klog("GL context current");

    void *gl = dlopen("libGLESv3.so", RTLD_NOW | RTLD_GLOBAL);
    if (!gl) gl = dlopen("libGLESv2.so", RTLD_NOW | RTLD_GLOBAL);
    if (!gl) { klog("no GLES: %s", dlerror()); return 1; }
    const GLubyte *(*getString)(GLenum) = dlsym(gl, "glGetString");
    void (*clearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = dlsym(gl, "glClearColor");
    void (*clear)(GLbitfield) = dlsym(gl, "glClear");
    void (*finish)(void) = dlsym(gl, "glFinish");
    void (*readPixels)(int, int, int, int, GLenum, GLenum, void *) = dlsym(gl, "glReadPixels");
    if (!getString || !clearColor || !clear || !readPixels) { klog("GL entry points missing"); return 1; }
    klog("GL_VENDOR=%s", (const char *)getString(GL_VENDOR));
    klog("GL_RENDERER=%s", (const char *)getString(GL_RENDERER));
    klog("GL_VERSION=%s", (const char *)getString(GL_VERSION));

    clearColor(0.25f, 0.5f, 0.75f, 1.0f);
    clear(GL_COLOR_BUFFER_BIT);
    if (finish) finish();
    unsigned char px[4] = { 0, 0, 0, 0 };
    readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    klog("readPixels = %02x %02x %02x %02x (expect 40 80 bf ff)", px[0], px[1], px[2], px[3]);
    klog("=== probe v2 done ===");
    return 0;
}
