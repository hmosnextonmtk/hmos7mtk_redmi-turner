/* Fake the Huawei access-token device for init: opening /dev/access_token_id,
 * changing its owner/mode and the ioctls used to push tokens all succeed,
 * so init stops treating the missing TEE-backed driver as fatal. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define TOKENDEV "/dev/access_token_id"
#define TOKENJSON "/data/service/el0/access_token/nativetoken.json"

/* A tiny but well-formed native-token table: init reads it back through
 * GetTokenIdFromJson, so it must parse even though no driver is present. */
static const char kTokenJson[] =
    "{\"process\":[{\"process-name\":\"foundation\",\"APL\":\"system_core\","
    "\"tokenid\":537919488,\"dcaps\":[\"ohos.permission.SYSTEM\"]}]}\n";

static int serve_token_json(void)
{
    int fd = (int)syscall(SYS_memfd_create, "nativetoken.json", 0);
    if (fd < 0)
        return -1;
    if (write(fd, kTokenJson, sizeof kTokenJson - 1) < 0) { }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static int is_tokendev(const char *p) { return p && strstr(p, "access_token_id") != NULL; }

int open(const char *path, int flags, ...)
{
    if (is_tokendev(path))
        return (int)syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR);
    if (path && strstr(path, "nativetoken.json") && strstr(path, ".lock") == NULL) {
        int fd = serve_token_json();
        if (fd >= 0) return fd;
    }
    va_list ap; va_start(ap, flags); mode_t m = va_arg(ap, mode_t); va_end(ap);
    return (int)syscall(SYS_openat, AT_FDCWD, path, flags, m);
}

int open64(const char *path, int flags, ...)
{
    if (is_tokendev(path))
        return (int)syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR);
    va_list ap; va_start(ap, flags); mode_t m = va_arg(ap, mode_t); va_end(ap);
    return (int)syscall(SYS_openat, AT_FDCWD, path, flags, m);
}

int openat(int dirfd, const char *path, int flags, ...)
{
    if (is_tokendev(path))
        return (int)syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR);
    va_list ap; va_start(ap, flags); mode_t m = va_arg(ap, mode_t); va_end(ap);
    return (int)syscall(SYS_openat, dirfd, path, flags, m);
}

int chown(const char *p, uid_t u, gid_t g) { return is_tokendev(p) ? 0 : (int)syscall(SYS_fchownat, AT_FDCWD, p, u, g, 0); }
int chmod(const char *p, mode_t m) { return is_tokendev(p) ? 0 : (int)syscall(SYS_fchmodat, AT_FDCWD, p, m); }
int fchownat(int d, const char *p, uid_t u, gid_t g, int f) { return is_tokendev(p) ? 0 : (int)syscall(SYS_fchownat, d, p, u, g, f); }
int fchmodat(int d, const char *p, mode_t m, int f) { return is_tokendev(p) ? 0 : (int)syscall(SYS_fchmodat, d, p, m); }

int ioctl(int fd, int req, ...)
{
    va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
    long r = syscall(SYS_ioctl, fd, req, arg);
    if (r < 0 && (unsigned)req >= 0xc0000000u)
        return 0; /* everything the token stack asks of the driver: pretend ok */
    return (int)r;
}
