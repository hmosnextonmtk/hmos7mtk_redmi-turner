/* Huawei's IPC layer issues a private binder ioctl (0xc008621e) that the stock
 * Android kernel answers with EINVAL; their DBinderConnector then treats the
 * setup as failed and sa_main exits. Pretend the call succeeded. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <errno.h>

int ioctl(int fd, int req, ...)
{
    va_list ap;
    void *arg;
    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);

    if ((unsigned long)(unsigned int)req == 0xc008621eUL)
        return 0; /* private Huawei extension: report success */

    /* b416: musl/glibc syscall() returns -1 and sets errno on failure; the
     * old code wrote errno = -r, i.e. errno = 1 (EPERM) for EVERY failed
     * ioctl.  That hid the real error from libevdev (it returns -errno), so
     * MMI's libevdev_new_from_fd always reported -1.  Preserve errno. */
    return (int)syscall(SYS_ioctl, fd, req, arg);
}
