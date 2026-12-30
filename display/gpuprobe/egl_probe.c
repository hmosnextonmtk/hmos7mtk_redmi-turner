/*
 * egl_probe.c - portable EGL/GLES offscreen probe (musl and bionic).
 *
 * SPDX-License-Identifier: MIT
 *
 * What it does: opens an EGL display, creates a GLES2/3 context (surfaceless
 * first, pbuffer as fallback), renders one green triangle into an FBO and
 * reads the pixels back.  It never creates a window and never allocates a
 * gralloc buffer, so it can be used both:
 *
 *   - in the OHOS guest (musl) against the system libEGL.so, to prove that
 *     Mesa's softpipe or the kbase Panfrost backend can render offscreen;
 *   - in an Android/bionic environment against the vendor libGLES_mali.so,
 *     to test whether the OTA Mali DDK can do offscreen rendering at all.
 *
 * Build (guest, musl):
 *   aarch64-linux-musl-gcc -O2 -Wall -Wextra -o egl_probe egl_probe.c -ldl
 *
 * Build (Android NDK, bionic; used only in a bionic sandbox):
 *   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android35-clang \
 *       -O2 -Wall -Wextra -o egl_probe_android egl_probe.c
 *
 * Run (guest, musl):
 *   LD_LIBRARY_PATH=/system/lib64 /system/etc/kpad-gpu/egl_probe --lib libEGL.so
 *   MESA_LOADER_DRIVER_OVERRIDE=panfrost PAN_KMOD_RESTRICT_TO_BACKENDS=kbase \
 *   PANFROST_KBASE_DEVICE=/dev/mali0 /system/etc/kpad-gpu/egl_probe
 *
 * Run (bionic sandbox, DDK):
 *   LD_LIBRARY_PATH=/system/etc/kpad-gpu/android:/system/etc/kpad-gpu/vendor \
 *   ./egl_probe_android --lib /system/etc/kpad-gpu/vendor/libGLES_mali.so
 *
 * Log format (grep-able):
 *   gpu-probe: ...
 *   renderer: egl vendor=... version=... client_apis=...
 *   renderer: gl vendor=... renderer=... version=... sl=...
 *   gpu-probe: pixels ... center=... corner=... green=... checksum=...
 *   gpu-probe: RESULT egl=PASS|FAIL ...
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* minimal EGL / GLES types and constants (no headers needed)         */
/* ------------------------------------------------------------------ */
typedef void *EGLDisplay;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLConfig;
typedef int EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;
typedef char GLchar;
typedef unsigned int GLbitfield;
typedef unsigned char GLubyte;
typedef long GLsizeiptr;

#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_DEFAULT_DISPLAY ((void *)0)

#define EGL_NONE            0x3038
#define EGL_VENDOR          0x3053
#define EGL_VERSION         0x3054
#define EGL_EXTENSIONS      0x3055
#define EGL_CLIENT_APIS     0x308D
#define EGL_OPENGL_ES_API   0x30A0
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES2_BIT  0x0004
#define EGL_OPENGL_ES3_BIT  0x0040
#define EGL_SURFACE_TYPE    0x3033
#define EGL_PBUFFER_BIT     0x0001
#define EGL_RED_SIZE        0x3024
#define EGL_GREEN_SIZE      0x3023
#define EGL_BLUE_SIZE       0x3022
#define EGL_ALPHA_SIZE      0x3021
#define EGL_WIDTH           0x3057
#define EGL_HEIGHT          0x3056
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

#define GL_VENDOR                     0x1F00
#define GL_RENDERER                   0x1F01
#define GL_VERSION                    0x1F02
#define GL_SHADING_LANGUAGE_VERSION   0x8B8C
#define GL_COLOR_BUFFER_BIT           0x00004000
#define GL_RGBA                       0x1908
#define GL_UNSIGNED_BYTE              0x1401
#define GL_TRIANGLES                  0x0004
#define GL_FLOAT                      0x1406
#define GL_ARRAY_BUFFER               0x8892
#define GL_STATIC_DRAW                0x88E4
#define GL_VERTEX_SHADER              0x8B31
#define GL_FRAGMENT_SHADER            0x8B30
#define GL_COMPILE_STATUS             0x8B81
#define GL_LINK_STATUS                0x8B82
#define GL_INFO_LOG_LENGTH            0x8B84
#define GL_TEXTURE_2D                 0x0DE1
#define GL_RGBA8                      0x8058
#define GL_FRAMEBUFFER                0x8D40
#define GL_COLOR_ATTACHMENT0          0x8CE0
#define GL_FRAMEBUFFER_COMPLETE       0x8CD5
#define GL_TEXTURE_MIN_FILTER         0x2801
#define GL_TEXTURE_MAG_FILTER         0x2800
#define GL_NEAREST                    0x2600
#define GL_TEXTURE_WRAP_S             0x2802
#define GL_TEXTURE_WRAP_T             0x2803
#define GL_CLAMP_TO_EDGE              0x812F
#define GL_DEPTH_TEST                 0x0B71
#define GL_SCISSOR_TEST               0x0C11
#define GL_DITHER                     0x0BD0
#define GL_PACK_ALIGNMENT             0x0D05

/* ------------------------------------------------------------------ */
/* EGL entry points                                                    */
/* ------------------------------------------------------------------ */
typedef EGLDisplay (*PFN_eglGetDisplay)(void *);
typedef EGLBoolean (*PFN_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
typedef const char *(*PFN_eglQueryString)(EGLDisplay, EGLint);
typedef EGLBoolean (*PFN_eglBindAPI)(EGLenum);
typedef EGLBoolean (*PFN_eglChooseConfig)(EGLDisplay, const EGLint *,
                                          EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*PFN_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext,
                                           const EGLint *);
typedef EGLSurface (*PFN_eglCreatePbufferSurface)(EGLDisplay, EGLConfig,
                                                  const EGLint *);
typedef EGLBoolean (*PFN_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface,
                                         EGLContext);
typedef EGLBoolean (*PFN_eglDestroyContext)(EGLDisplay, EGLContext);
typedef EGLBoolean (*PFN_eglDestroySurface)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*PFN_eglTerminate)(EGLDisplay);
typedef EGLint (*PFN_eglGetError)(void);
typedef void (*EGLProc)(void);
typedef EGLProc (*PFN_eglGetProcAddress)(const char *);
typedef EGLDisplay (*PFN_eglGetPlatformDisplay)(EGLenum, void *,
                                                const EGLint *);

/* ------------------------------------------------------------------ */
/* GLES entry points                                                   */
/* ------------------------------------------------------------------ */
typedef const GLubyte *(*PFN_glGetString)(GLenum);
typedef GLenum (*PFN_glGetError)(void);
typedef void (*PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glDisable)(GLenum);
typedef void (*PFN_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glClear)(GLbitfield);
typedef void (*PFN_glFinish)(void);
typedef void (*PFN_glFlush)(void);
typedef void (*PFN_glPixelStorei)(GLenum, GLint);
typedef void (*PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum,
                                 GLenum, void *);
typedef GLuint (*PFN_glCreateShader)(GLenum);
typedef void (*PFN_glShaderSource)(GLuint, GLsizei, const GLchar *const *,
                                   const GLint *);
typedef void (*PFN_glCompileShader)(GLuint);
typedef void (*PFN_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_glDeleteShader)(GLuint);
typedef GLuint (*PFN_glCreateProgram)(void);
typedef void (*PFN_glAttachShader)(GLuint, GLuint);
typedef void (*PFN_glLinkProgram)(GLuint);
typedef void (*PFN_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_glUseProgram)(GLuint);
typedef void (*PFN_glDeleteProgram)(GLuint);
typedef GLint (*PFN_glGetAttribLocation)(GLuint, const GLchar *);
typedef void (*PFN_glEnableVertexAttribArray)(GLuint);
typedef void (*PFN_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean,
                                          GLsizei, const void *);
typedef void (*PFN_glGenBuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindBuffer)(GLenum, GLuint);
typedef void (*PFN_glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
typedef void (*PFN_glDeleteBuffers)(GLsizei, const GLuint *);
typedef void (*PFN_glDrawArrays)(GLenum, GLint, GLsizei);
typedef void (*PFN_glGenTextures)(GLsizei, GLuint *);
typedef void (*PFN_glBindTexture)(GLenum, GLuint);
typedef void (*PFN_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint,
                                 GLenum, GLenum, const void *);
typedef void (*PFN_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*PFN_glDeleteTextures)(GLsizei, const GLuint *);
typedef void (*PFN_glGenFramebuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (*PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint,
                                           GLint);
typedef GLenum (*PFN_glCheckFramebufferStatus)(GLenum);
typedef void (*PFN_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void (*PFN_glGenVertexArrays)(GLsizei, GLuint *);
typedef void (*PFN_glBindVertexArray)(GLuint);

struct egl_api {
    void *lib;
    void *gllib;
    PFN_eglGetDisplay get_display;
    PFN_eglInitialize initialize;
    PFN_eglQueryString query_string;
    PFN_eglBindAPI bind_api;
    PFN_eglChooseConfig choose_config;
    PFN_eglCreateContext create_context;
    PFN_eglCreatePbufferSurface create_pbuffer;
    PFN_eglMakeCurrent make_current;
    PFN_eglDestroyContext destroy_context;
    PFN_eglDestroySurface destroy_surface;
    PFN_eglTerminate terminate;
    PFN_eglGetError get_error;
    PFN_eglGetProcAddress get_proc;
    PFN_eglGetPlatformDisplay get_platform_display;
};

struct gl_api {
    PFN_glGetString get_string;
    PFN_glGetError get_error;
    PFN_glViewport viewport;
    PFN_glDisable disable;
    PFN_glClearColor clear_color;
    PFN_glClear clear;
    PFN_glFinish finish;
    PFN_glFlush flush;
    PFN_glPixelStorei pixel_store_i;
    PFN_glReadPixels read_pixels;
    PFN_glCreateShader create_shader;
    PFN_glShaderSource shader_source;
    PFN_glCompileShader compile_shader;
    PFN_glGetShaderiv get_shader_iv;
    PFN_glGetShaderInfoLog get_shader_info_log;
    PFN_glDeleteShader delete_shader;
    PFN_glCreateProgram create_program;
    PFN_glAttachShader attach_shader;
    PFN_glLinkProgram link_program;
    PFN_glGetProgramiv get_program_iv;
    PFN_glGetProgramInfoLog get_program_info_log;
    PFN_glUseProgram use_program;
    PFN_glDeleteProgram delete_program;
    PFN_glGetAttribLocation get_attrib_location;
    PFN_glEnableVertexAttribArray enable_vertex_attrib_array;
    PFN_glVertexAttribPointer vertex_attrib_pointer;
    PFN_glGenBuffers gen_buffers;
    PFN_glBindBuffer bind_buffer;
    PFN_glBufferData buffer_data;
    PFN_glDeleteBuffers delete_buffers;
    PFN_glDrawArrays draw_arrays;
    PFN_glGenTextures gen_textures;
    PFN_glBindTexture bind_texture;
    PFN_glTexImage2D tex_image_2d;
    PFN_glTexParameteri tex_parameter_i;
    PFN_glDeleteTextures delete_textures;
    PFN_glGenFramebuffers gen_framebuffers;
    PFN_glBindFramebuffer bind_framebuffer;
    PFN_glFramebufferTexture2D framebuffer_texture_2d;
    PFN_glCheckFramebufferStatus check_framebuffer_status;
    PFN_glDeleteFramebuffers delete_framebuffers;
    PFN_glGenVertexArrays gen_vertex_arrays;
    PFN_glBindVertexArray bind_vertex_array;
};

/* ------------------------------------------------------------------ */
/* logging                                                             */
/* ------------------------------------------------------------------ */
static FILE *log_file;
static int kmsg_fd = -2;
static int use_kmsg = 1;

static void kmsg_write(const char *line)
{
    if (!use_kmsg)
        return;
    if (kmsg_fd == -2)
        kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kmsg_fd >= 0) {
        char buf[1400];
        int n = snprintf(buf, sizeof buf, "%s\n", line);
        if (n > 0) {
            ssize_t w = write(kmsg_fd, buf, (size_t)n);
            (void)w;
        }
    }
}

static void emit_line(const char *line)
{
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
    if (log_file) {
        fprintf(log_file, "%s\n", line);
        fflush(log_file);
    }
    kmsg_write(line);
}

static void plog(const char *fmt, ...)
{
    char body[1200], line[1300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "gpu-probe: %s", body);
    emit_line(line);
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */
static int load_sym(void *h, const char *name, void *out, size_t outsz)
{
    void *p = dlsym(h, name);
    if (!p)
        return -1;
    if (outsz > sizeof p)
        return -1;
    memcpy(out, &p, outsz);
    return 0;
}

#define LOAD_LIB(h, fn, name) load_sym((h), (name), &(fn), sizeof(fn))
#define LOAD_PROC(gpa, fn, name) load_proc((gpa), (name), &(fn), sizeof(fn))

static int load_proc(PFN_eglGetProcAddress gpa, const char *name, void *out,
                     size_t outsz)
{
    if (!gpa)
        return -1;
    EGLProc p = gpa(name);
    if (!p)
        return -1;
    if (outsz > sizeof p)
        return -1;
    memcpy(out, &p, outsz);
    return 0;
}

static ssize_t read_file(const char *path, char *out, size_t outsz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, out, outsz - 1);
    close(fd);
    if (n < 0)
        return -1;
    out[n] = 0;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
        out[--n] = 0;
    return n;
}

static void log_mali_info(void)
{
    struct stat st;
    char buf[512];
    if (stat("/dev/mali0", &st) == 0) {
        plog("mali node=/dev/mali0 char=%d mode=%04o dev=%u:%u",
             S_ISCHR(st.st_mode) ? 1 : 0, (unsigned)(st.st_mode & 07777),
             major(st.st_rdev), minor(st.st_rdev));
    } else {
        plog("mali node=/dev/mali0 stat errno=%d", errno);
    }
    if (read_file("/sys/class/misc/mali0/device/gpuinfo", buf, sizeof buf) > 0 ||
        read_file("/sys/devices/platform/soc/48000000.mali/gpuinfo", buf,
                  sizeof buf) > 0) {
        plog("gpuinfo=%s", buf);
    }
    if (read_file("/sys/module/mali_kbase_mt6991_r49/version", buf,
                  sizeof buf) > 0)
        plog("kbase module version=%s", buf);
    if (read_file("/sys/module/mali_kbase_mt6991_r49/parameters/fw_name", buf,
                  sizeof buf) > 0)
        plog("kbase fw_name=%s", buf);
}

static void *open_lib(const char *name)
{
    void *h = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
    if (h)
        return h;
    plog("dlopen %s failed: %s", name, dlerror());
    return NULL;
}

/* ------------------------------------------------------------------ */
/* load EGL                                                            */
/* ------------------------------------------------------------------ */
static int load_egl_lib(const char *requested, struct egl_api *e)
{
    static const char *fallbacks[] = {
        "libEGL.so", "libEGL_impl.so", "libEGL_mesa.so", "libGLES_mali.so",
    };
    const char *names[8];
    int n = 0;
    if (requested && *requested)
        names[n++] = requested;
    for (unsigned i = 0; i < sizeof fallbacks / sizeof fallbacks[0]; i++)
        names[n++] = fallbacks[i];

    for (int i = 0; i < n; i++) {
        if (i > 0 && requested && !strcmp(names[i], requested))
            continue;
        void *h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            plog("dlopen %s failed: %s", names[i], dlerror());
            continue;
        }
        e->lib = h;
        plog("EGL library=%s", names[i]);
        break;
    }
    if (!e->lib)
        return -1;

    if (LOAD_LIB(e->lib, e->get_display, "eglGetDisplay") ||
        LOAD_LIB(e->lib, e->initialize, "eglInitialize") ||
        LOAD_LIB(e->lib, e->query_string, "eglQueryString") ||
        LOAD_LIB(e->lib, e->bind_api, "eglBindAPI") ||
        LOAD_LIB(e->lib, e->choose_config, "eglChooseConfig") ||
        LOAD_LIB(e->lib, e->create_context, "eglCreateContext") ||
        LOAD_LIB(e->lib, e->create_pbuffer, "eglCreatePbufferSurface") ||
        LOAD_LIB(e->lib, e->make_current, "eglMakeCurrent") ||
        LOAD_LIB(e->lib, e->get_error, "eglGetError")) {
        plog("required EGL entry point missing");
        return -1;
    }
    /* optional */
    (void)LOAD_LIB(e->lib, e->get_proc, "eglGetProcAddress");
    (void)LOAD_LIB(e->lib, e->destroy_context, "eglDestroyContext");
    (void)LOAD_LIB(e->lib, e->destroy_surface, "eglDestroySurface");
    (void)LOAD_LIB(e->lib, e->terminate, "eglTerminate");
    (void)LOAD_LIB(e->lib, e->get_platform_display, "eglGetPlatformDisplay");
    if (!e->get_platform_display && e->get_proc)
        (void)LOAD_PROC(e->get_proc, e->get_platform_display,
                        "eglGetPlatformDisplayEXT");
    return 0;
}

/* ------------------------------------------------------------------ */
/* load GLES                                                           */
/* ------------------------------------------------------------------ */
static int load_gl_from(struct gl_api *g, void *h, PFN_eglGetProcAddress gpa,
                        int log_missing)
{
    int missing = 0;
#define NEED(fn, name)                                                     \
    do {                                                                   \
        if (!(g->fn)) {                                                    \
            if (LOAD_LIB(h, g->fn, name) &&                                \
                (!gpa || LOAD_PROC(gpa, g->fn, name))) {                   \
                if (log_missing)                                           \
                    plog("missing GL symbol %s", name);                    \
                missing++;                                                 \
            }                                                              \
        }                                                                  \
    } while (0)
    NEED(get_string, "glGetString");
    NEED(get_error, "glGetError");
    NEED(viewport, "glViewport");
    NEED(disable, "glDisable");
    NEED(clear_color, "glClearColor");
    NEED(clear, "glClear");
    NEED(finish, "glFinish");
    NEED(flush, "glFlush");
    NEED(pixel_store_i, "glPixelStorei");
    NEED(read_pixels, "glReadPixels");
    NEED(create_shader, "glCreateShader");
    NEED(shader_source, "glShaderSource");
    NEED(compile_shader, "glCompileShader");
    NEED(get_shader_iv, "glGetShaderiv");
    NEED(get_shader_info_log, "glGetShaderInfoLog");
    NEED(delete_shader, "glDeleteShader");
    NEED(create_program, "glCreateProgram");
    NEED(attach_shader, "glAttachShader");
    NEED(link_program, "glLinkProgram");
    NEED(get_program_iv, "glGetProgramiv");
    NEED(get_program_info_log, "glGetProgramInfoLog");
    NEED(use_program, "glUseProgram");
    NEED(delete_program, "glDeleteProgram");
    NEED(get_attrib_location, "glGetAttribLocation");
    NEED(enable_vertex_attrib_array, "glEnableVertexAttribArray");
    NEED(vertex_attrib_pointer, "glVertexAttribPointer");
    NEED(gen_buffers, "glGenBuffers");
    NEED(bind_buffer, "glBindBuffer");
    NEED(buffer_data, "glBufferData");
    NEED(delete_buffers, "glDeleteBuffers");
    NEED(draw_arrays, "glDrawArrays");
    NEED(gen_textures, "glGenTextures");
    NEED(bind_texture, "glBindTexture");
    NEED(tex_image_2d, "glTexImage2D");
    NEED(tex_parameter_i, "glTexParameteri");
    NEED(delete_textures, "glDeleteTextures");
    NEED(gen_framebuffers, "glGenFramebuffers");
    NEED(bind_framebuffer, "glBindFramebuffer");
    NEED(framebuffer_texture_2d, "glFramebufferTexture2D");
    NEED(check_framebuffer_status, "glCheckFramebufferStatus");
    NEED(delete_framebuffers, "glDeleteFramebuffers");
#undef NEED
    /* optional ES3 VAO functions; not required in an ES2 context */
    (void)LOAD_LIB(h, g->gen_vertex_arrays, "glGenVertexArrays");
    (void)LOAD_LIB(h, g->bind_vertex_array, "glBindVertexArray");
    if (!g->gen_vertex_arrays && gpa)
        (void)LOAD_PROC(gpa, g->gen_vertex_arrays, "glGenVertexArrays");
    if (!g->bind_vertex_array && gpa)
        (void)LOAD_PROC(gpa, g->bind_vertex_array, "glBindVertexArray");
    return missing ? -1 : 0;
}

static int load_gl(const char *requested, struct egl_api *e, struct gl_api *g)
{
    static const char *fallbacks[] = {
        "libGLESv3.so", "libGLESv2.so", "libGLES_mali.so",
    };
    memset(g, 0, sizeof *g);
    /* First try the EGL library itself (the Mali DDK exports GL there). */
    if (load_gl_from(g, e->lib, e->get_proc, 0) == 0) {
        plog("GL symbols from EGL library");
        return 0;
    }
    void *h = NULL;
    if (requested && *requested) {
        h = open_lib(requested);
        if (h) {
            memset(g, 0, sizeof *g);
            if (load_gl_from(g, h, e->get_proc, 1) == 0) {
                plog("GL library=%s", requested);
                return 0;
            }
        }
    }
    for (unsigned i = 0; i < sizeof fallbacks / sizeof fallbacks[0]; i++) {
        h = dlopen(fallbacks[i], RTLD_NOW | RTLD_GLOBAL);
        if (!h)
            continue;
        memset(g, 0, sizeof *g);
        if (load_gl_from(g, h, e->get_proc, 1) == 0) {
            plog("GL library=%s", fallbacks[i]);
            return 0;
        }
    }
    plog("no usable GLES library (tried libGLESv3.so, libGLESv2.so, libGLES_mali.so)");
    return -1;
}

/* ------------------------------------------------------------------ */
/* shaders / rendering                                                 */
/* ------------------------------------------------------------------ */
static const char *vs_src =
    "#version 100\n"
    "attribute vec2 aPos;\n"
    "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";

static const char *fs_src =
    "#version 100\n"
    "precision mediump float;\n"
    "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";

static GLuint compile_shader(struct gl_api *g, GLenum type, const char *src,
                             const char *label)
{
    GLuint s = g->create_shader(type);
    const GLchar *const srcs[1] = { src };
    g->shader_source(s, 1, srcs, NULL);
    g->compile_shader(s);
    GLint ok = 0;
    g->get_shader_iv(s, GL_COMPILE_STATUS, &ok);
    char log[1024];
    log[0] = 0;
    GLint len = 0;
    g->get_shader_iv(s, GL_INFO_LOG_LENGTH, &len);
    if (len > 0)
        g->get_shader_info_log(s, (GLsizei)sizeof log, NULL, log);
    if (!ok) {
        plog("shader %s compile FAILED: %s", label, log[0] ? log : "(no log)");
        g->delete_shader(s);
        return 0;
    }
    if (log[0])
        plog("shader %s log: %s", label, log);
    return s;
}

static int draw_triangle(struct gl_api *g, int gles, int size)
{
    GLuint vs = compile_shader(g, GL_VERTEX_SHADER, vs_src, "vertex");
    GLuint fs = compile_shader(g, GL_FRAGMENT_SHADER, fs_src, "fragment");
    if (!vs || !fs)
        return -1;
    GLuint prog = g->create_program();
    g->attach_shader(prog, vs);
    g->attach_shader(prog, fs);
    g->link_program(prog);
    GLint ok = 0;
    g->get_program_iv(prog, GL_LINK_STATUS, &ok);
    char log[1024];
    log[0] = 0;
    GLint len = 0;
    g->get_program_iv(prog, GL_INFO_LOG_LENGTH, &len);
    if (len > 0)
        g->get_program_info_log(prog, (GLsizei)sizeof log, NULL, log);
    if (!ok) {
        plog("program link FAILED: %s", log[0] ? log : "(no log)");
        return -1;
    }
    if (log[0])
        plog("program link log: %s", log);
    g->use_program(prog);

    GLuint vao = 0;
    if (gles >= 3 && g->gen_vertex_arrays && g->bind_vertex_array) {
        g->gen_vertex_arrays(1, &vao);
        g->bind_vertex_array(vao);
    }

    GLuint tex = 0;
    g->gen_textures(1, &tex);
    g->bind_texture(GL_TEXTURE_2D, tex);
    g->tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    g->tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g->tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g->tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA,
                    GL_UNSIGNED_BYTE, NULL);

    GLuint fbo = 0;
    g->gen_framebuffers(1, &fbo);
    g->bind_framebuffer(GL_FRAMEBUFFER, fbo);
    g->framebuffer_texture_2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_TEXTURE_2D, tex, 0);
    GLenum status = g->check_framebuffer_status(GL_FRAMEBUFFER);
    plog("fbo %dx%d status=0x%x %s", size, size, status,
         status == GL_FRAMEBUFFER_COMPLETE ? "COMPLETE" : "INCOMPLETE");
    if (status != GL_FRAMEBUFFER_COMPLETE)
        return -1;

    g->disable(GL_DEPTH_TEST);
    g->disable(GL_SCISSOR_TEST);
    g->disable(GL_DITHER);
    g->viewport(0, 0, size, size);
    g->clear_color(0.0f, 0.0f, 0.0f, 1.0f);
    g->clear(GL_COLOR_BUFFER_BIT);

    static const GLfloat verts[] = {
        -0.90f, -0.90f,
         0.90f, -0.90f,
         0.00f,  0.90f,
    };
    GLuint vbo = 0;
    g->gen_buffers(1, &vbo);
    g->bind_buffer(GL_ARRAY_BUFFER, vbo);
    g->buffer_data(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof verts, verts,
                   GL_STATIC_DRAW);
    GLint loc = g->get_attrib_location(prog, "aPos");
    if (loc < 0) {
        plog("attribute aPos not found");
        return -1;
    }
    g->enable_vertex_attrib_array((GLuint)loc);
    g->vertex_attrib_pointer((GLuint)loc, 2, GL_FLOAT, 0, 2 * sizeof(GLfloat),
                             (const void *)0);
    g->draw_arrays(GL_TRIANGLES, 0, 3);
    g->finish();
    /* Drop any stale error from setup so the readback check is meaningful. */
    while (g->get_error() != 0) { }

    unsigned char *pix = (unsigned char *)malloc((size_t)size * size * 4);
    if (!pix) {
        plog("oom");
        return -1;
    }
    memset(pix, 0xEE, (size_t)size * size * 4);
    g->pixel_store_i(GL_PACK_ALIGNMENT, 1);
    g->read_pixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, pix);
    GLenum err = g->get_error();
    plog("glGetError after readPixels=0x%x", err);

    const unsigned char *c = pix + ((size_t)(size / 2) * size + size / 2) * 4;
    const unsigned char *corner = pix;
    int green = 0;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < (size_t)size * size * 4; i++) {
        hash ^= pix[i];
        hash *= 16777619u;
    }
    for (size_t i = 0; i < (size_t)size * size; i++) {
        const unsigned char *p = pix + i * 4;
        if (p[1] >= 200 && p[0] <= 60 && p[2] <= 60)
            green++;
    }
    int center_ok = c[1] >= 245 && c[0] <= 10 && c[2] <= 10 && c[3] >= 245;
    int corner_ok = corner[0] <= 10 && corner[1] <= 10 && corner[2] <= 10 &&
                    corner[3] >= 245;
    plog("pixels center=%02x%02x%02x%02x corner=%02x%02x%02x%02x green=%d/%d checksum=0x%08x",
         c[0], c[1], c[2], c[3], corner[0], corner[1], corner[2], corner[3],
         green, size * size, hash);
    plog("triangle test center=%s corner=%s green=%s",
         center_ok ? "PASS" : "FAIL", corner_ok ? "PASS" : "FAIL",
         green > size * size / 10 ? "PASS" : "FAIL");

    free(pix);
    if (g->delete_buffers)
        g->delete_buffers(1, &vbo);
    if (g->delete_framebuffers)
        g->delete_framebuffers(1, &fbo);
    if (g->delete_textures)
        g->delete_textures(1, &tex);
    if (g->delete_program)
        g->delete_program(prog);
    if (g->delete_shader) {
        g->delete_shader(vs);
        g->delete_shader(fs);
    }
    if (vao && g->bind_vertex_array)
        g->bind_vertex_array(0);
    return (center_ok && corner_ok && green > size * size / 10 && err == 0) ? 0
                                                                          : -1;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    const char *lib = getenv("PROBE_EGL_LIB");
    const char *gllib = getenv("PROBE_GL_LIB");
    const char *display_mode = "auto";
    const char *logpath = NULL;
    int gles = 2;
    int size = 64;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lib") && i + 1 < argc)
            lib = argv[++i];
        else if (!strcmp(argv[i], "--gl-lib") && i + 1 < argc)
            gllib = argv[++i];
        else if (!strcmp(argv[i], "--display") && i + 1 < argc)
            display_mode = argv[++i];
        else if (!strcmp(argv[i], "--gles") && i + 1 < argc)
            gles = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc)
            size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc)
            logpath = argv[++i];
        else if (!strcmp(argv[i], "--no-kmsg"))
            use_kmsg = 0;
        else if (!strcmp(argv[i], "--help")) {
            fprintf(stderr,
                    "usage: %s [--lib EGL.so] [--gl-lib GLESv3.so] "
                    "[--display auto|default|surfaceless] [--gles 2|3] "
                    "[--size N] [--log FILE] [--no-kmsg]\n",
                    argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (size < 16 || size > 1024)
        size = 64;
    if (gles != 2 && gles != 3)
        gles = 2;
    if (logpath) {
        log_file = fopen(logpath, "a");
        if (!log_file)
            plog("cannot open log %s: %s", logpath, strerror(errno));
    }

    plog("=== egl probe start (pid=%d) ===", (int)getpid());
    plog("env MESA_LOADER_DRIVER_OVERRIDE=%s GALLIUM_DRIVER=%s "
         "OHOS_MESA_SOFTWARE=%s PAN_KMOD_RESTRICT_TO_BACKENDS=%s",
         getenv("MESA_LOADER_DRIVER_OVERRIDE") ?: "(unset)",
         getenv("GALLIUM_DRIVER") ?: "(unset)",
         getenv("OHOS_MESA_SOFTWARE") ?: "(unset)",
         getenv("PAN_KMOD_RESTRICT_TO_BACKENDS") ?: "(unset)");
    log_mali_info();

    struct egl_api e;
    struct gl_api g;
    memset(&e, 0, sizeof e);
    memset(&g, 0, sizeof g);
    if (load_egl_lib(lib, &e) != 0) {
        plog("RESULT egl=FAIL (no EGL library)");
        return 1;
    }

    EGLDisplay dpy = EGL_NO_DISPLAY;
    const char *used = NULL;
    EGLint major = 0, minor = 0;
    int initialized = 0;

    int try_default = !strcmp(display_mode, "auto") || !strcmp(display_mode, "default");
    int try_surfaceless = !strcmp(display_mode, "auto") || !strcmp(display_mode, "surfaceless");

    if (try_default) {
        dpy = e.get_display(EGL_DEFAULT_DISPLAY);
        plog("eglGetDisplay(default)=%p", dpy);
        if (dpy && e.initialize(dpy, &major, &minor)) {
            initialized = 1;
            used = "default";
        } else {
            plog("eglInitialize(default) failed eglError=0x%x",
                 e.get_error ? e.get_error() : 0);
            dpy = EGL_NO_DISPLAY;
        }
    }
    if (!initialized && try_surfaceless) {
        if (e.get_platform_display) {
            dpy = e.get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
            plog("eglGetPlatformDisplay(surfaceless)=%p", dpy);
            if (dpy && e.initialize(dpy, &major, &minor)) {
                initialized = 1;
                used = "surfaceless";
            } else {
                plog("eglInitialize(surfaceless) failed eglError=0x%x",
                     e.get_error ? e.get_error() : 0);
                dpy = EGL_NO_DISPLAY;
            }
        } else {
            plog("eglGetPlatformDisplayEXT missing; cannot try surfaceless");
        }
    }
    if (!initialized) {
        plog("RESULT egl=FAIL (no usable EGL display)");
        return 1;
    }
    plog("EGL %d.%d platform=%s", major, minor, used);

    const char *ce = e.query_string ? e.query_string(EGL_NO_DISPLAY, EGL_EXTENSIONS) : NULL;
    if (ce)
        plog("egl client_extensions=%.400s", ce);
    const char *ev = e.query_string(dpy, EGL_VENDOR);
    const char *evers = e.query_string(dpy, EGL_VERSION);
    const char *apis = e.query_string(dpy, EGL_CLIENT_APIS);
    const char *dext = e.query_string(dpy, EGL_EXTENSIONS);
    {
        char line[1600];
        snprintf(line, sizeof line, "renderer: egl vendor=%s version=%s client_apis=%s",
                 ev ? ev : "(null)", evers ? evers : "(null)",
                 apis ? apis : "(null)");
        emit_line(line);
    }
    if (dext)
        plog("egl display_extensions=%.600s", dext);

    if (e.bind_api) {
        e.bind_api(EGL_OPENGL_ES_API);
    }

    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    EGLint renderable = (gles == 3) ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT;
    const EGLint attrs_full[] = {
        EGL_RENDERABLE_TYPE, renderable,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    const EGLint attrs_any[] = {
        EGL_RENDERABLE_TYPE, renderable,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    int have_pbuffer_cfg = 1;
    if (!e.choose_config(dpy, attrs_full, &cfg, 1, &ncfg) || ncfg < 1) {
        cfg = NULL;
        ncfg = 0;
        if (!e.choose_config(dpy, attrs_any, &cfg, 1, &ncfg) || ncfg < 1) {
            plog("eglChooseConfig failed for ES%d eglError=0x%x", gles,
                 e.get_error ? e.get_error() : 0);
            plog("RESULT egl=FAIL (chooseConfig)");
            return 1;
        }
        have_pbuffer_cfg = 0;
    }
    plog("EGLConfig=%p (ES%d, pbuffer_cfg=%d)", cfg, gles, have_pbuffer_cfg);

    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, gles, EGL_NONE };
    EGLContext ctx = e.create_context(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT && gles == 3) {
        plog("ES3 context failed eglError=0x%x; retrying ES2", e.get_error ? e.get_error() : 0);
        gles = 2;
        renderable = EGL_OPENGL_ES2_BIT;
        const EGLint attrs2[] = {
            EGL_RENDERABLE_TYPE, renderable,
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        ncfg = 0;
        if (e.choose_config(dpy, attrs2, &cfg, 1, &ncfg) && ncfg > 0) {
            EGLint ctx2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
            ctx = e.create_context(dpy, cfg, EGL_NO_CONTEXT, ctx2);
        }
    }
    if (ctx == EGL_NO_CONTEXT) {
        plog("eglCreateContext failed eglError=0x%x", e.get_error ? e.get_error() : 0);
        plog("RESULT egl=FAIL (createContext)");
        return 1;
    }

    EGLSurface surf = EGL_NO_SURFACE;
    if (!e.make_current(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        plog("eglMakeCurrent(surfaceless) failed eglError=0x%x; trying pbuffer",
             e.get_error ? e.get_error() : 0);
        if (have_pbuffer_cfg && e.create_pbuffer) {
            EGLint pb[] = { EGL_WIDTH, size, EGL_HEIGHT, size, EGL_NONE };
            surf = e.create_pbuffer(dpy, cfg, pb);
            if (surf != EGL_NO_SURFACE &&
                e.make_current(dpy, surf, surf, ctx))
                plog("pbuffer %dx%d ok", size, size);
            else
                surf = EGL_NO_SURFACE;
        }
        if (surf == EGL_NO_SURFACE) {
            plog("makeCurrent failed eglError=0x%x",
                 e.get_error ? e.get_error() : 0);
            plog("RESULT egl=FAIL (makeCurrent)");
            return 1;
        }
    } else {
        plog("makeCurrent(surfaceless) ok");
    }

    if (load_gl(gllib, &e, &g) != 0) {
        plog("RESULT egl=FAIL (no GLES)");
        return 1;
    }
    const GLubyte *gv = g.get_string(GL_VENDOR);
    const GLubyte *gr = g.get_string(GL_RENDERER);
    const GLubyte *gver = g.get_string(GL_VERSION);
    const GLubyte *gsl = g.get_string(GL_SHADING_LANGUAGE_VERSION);
    {
        char line[800];
        snprintf(line, sizeof line,
                 "renderer: gl vendor=%s renderer=%s version=%s sl=%s",
                 gv ? (const char *)gv : "(null)",
                 gr ? (const char *)gr : "(null)",
                 gver ? (const char *)gver : "(null)",
                 gsl ? (const char *)gsl : "(null)");
        emit_line(line);
    }

    int rc = draw_triangle(&g, gles, size);
    plog("RESULT egl=%s platform=%s gles=%d size=%d renderer=%s",
         rc == 0 ? "PASS" : "FAIL", used, gles, size,
         gr ? (const char *)gr : "(null)");

    if (e.make_current)
        e.make_current(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surf != EGL_NO_SURFACE && e.destroy_surface)
        e.destroy_surface(dpy, surf);
    if (e.destroy_context)
        e.destroy_context(dpy, ctx);
    if (e.terminate)
        e.terminate(dpy);
    if (log_file)
        fclose(log_file);
    return rc == 0 ? 0 : 1;
}
