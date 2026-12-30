/* Start the real render_service. This wrapper must only ever exec the real
 * binary: the previous render_service.real was wrap_stdout whose REAL_BIN was
 * /system/bin/render_service.real, so it exec'd itself in a loop. */
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#define REAL_BIN "/system/bin/render_service.real"

int main(int argc, char **argv)
{
    (void)argc;
    setenv("LD_PRELOAD",
           "/system/lib64/libsamgr_desktop_bridge.so:/system/lib64/libop13compat.so:"
           "/system/lib64/libatokenhook.so", 1);
    int fd = open("/data/harmony-logs/render-service.log",
                  O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0)
        fd = open("/dev/render-service.log",
                  O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
    {
        char root[256] = {0};
        ssize_t n = readlink("/proc/self/root", root, sizeof root - 1);
        dprintf(2, "render variant probe root=%s len=%zd\n", n > 0 ? root : "?", n);
        const char *v[] = { "phone", "tablet", "default" };
        for (unsigned i = 0; i < 3; i++) {
            char pth[160];
            snprintf(pth, sizeof pth,
                     "/system/variant/%s/base/etc/graphic/graphic_config.xml", v[i]);
            int rc = access(pth, R_OK);
            dprintf(2, "render variant probe %s rc=%d errno=%d\n", pth, rc, rc ? errno : 0);
        }
    }
    {
        const char *dirs[] = { "/", "/system", "/system/variant", "/vendor" };
        for (unsigned i = 0; i < 4; i++) {
            DIR *d = opendir(dirs[i]);
            if (!d) { dprintf(2, "render ls %s failed errno=%d\n", dirs[i], errno); continue; }
            struct dirent *e;
            int n = 0;
            dprintf(2, "render ls %s:", dirs[i]);
            while ((e = readdir(d)) != NULL && n < 12) { dprintf(2, " %s", e->d_name); n++; }
            dprintf(2, "\n");
            closedir(d);
        }
    }
    {
        FILE *f = fopen("/proc/self/mountinfo", "r");
        if (f) {
            char line[512];
            while (fgets(line, sizeof line, f)) {
                if (strstr(line, "system") || strstr(line, "variant"))
                    dprintf(2, "render mount: %s", line);
            }
            fclose(f);
        }
        DIR *d = opendir("/system");
        if (d) {
            struct dirent *e;
            dprintf(2, "render ls /system full:");
            while ((e = readdir(d)) != NULL) dprintf(2, " %s", e->d_name);
            dprintf(2, "\n");
            closedir(d);
        }
    }
    argv[0] = (char *)REAL_BIN;
    execv(REAL_BIN, argv);
    return 127;
}
