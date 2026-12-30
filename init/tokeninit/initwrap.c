/* Runs before the real init: seed the token device node as early as possible,
 * then start init with the token-device shim preloaded. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static void seed(void)
{
    static const char *p = "/dev/access_token_id";
    unlink(p);
    if (mknod(p, S_IFCHR | 0666, makedev(1, 3)) != 0) {
        mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
        if (mknod(p, S_IFCHR | 0666, makedev(1, 3)) != 0) {
            int fd = open(p, O_CREAT | O_RDWR, 0666);
            if (fd >= 0) close(fd);
        }
    }
    chmod(p, 0666);
    chown(p, 0, 0);
}

int main(int argc, char **argv)
{
    seed();
    setenv("LD_PRELOAD", "/system/lib64/libtokendev.so", 1);
    argv[0] = "/system/bin/init.ohos.real";
    execv(argv[0], argv);
    return 127;
}
