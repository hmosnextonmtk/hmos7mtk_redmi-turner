/* Create the token node before the real init runs: init chowns/chmods it in
 * its very first commands, and our image /dev is not writable from erofs. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int fd = open("/dev/access_token_id", O_CREAT | O_RDWR, 0666);
    if (fd >= 0) {
        close(fd);
        chmod("/dev/access_token_id", 0666);
        chown("/dev/access_token_id", 0, 0);
    }
    argv[0] = "/system/bin/init.ohos.real";
    setenv("LD_PRELOAD",
           "/system/lib64/libiohook.so:/system/lib64/libatokenhook.so", 1);
    execv(argv[0], argv);
    return 127;
}
