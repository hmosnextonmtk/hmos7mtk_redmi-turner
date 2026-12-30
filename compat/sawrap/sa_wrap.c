/* Start sa_main with its streams captured.
 *
 * foundation exits with code 0 about 120 ms after start, which means main()
 * returned early instead of serving. sa_main explains why on stderr, and hilog
 * records cannot be decoded, so route both streams into a file that logcatcher
 * copies out to /metadata for reading from Android.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <string.h>
#include <stdio.h>

#define REAL_BIN "/system/bin/sa_main.real"
/* /data/harmony-logs/hook.log is created 0666 by the PID1 bridge before
 * init.ohos starts.  /dev/hook.log is the legacy fallback (and /data/hook.log
 * the older data path); collect_dev_logs copies the /data file to metadata. */
#define HOOK_LOG "/data/harmony-logs/hook.log"
#define HOOK_LOG_DEV "/dev/hook.log"
#define HOOK_LOG_OLD "/data/hook.log"

static void join_init_ns(void)
{
    int fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (setns(fd, CLONE_NEWNS) != 0) { }
    close(fd);
}

static int proc_exists(const char *name)
{
    DIR *d = opendir("/proc");
    if (!d)
        return 0;
    struct dirent *e;
    int found = 0;
    char path[64], buf[64];
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0)
            continue;
        buf[n] = 0;
        char *nl = strchr(buf, '\n');
        if (nl)
            *nl = 0;
        if (strcmp(buf, name) == 0)
            found = 1;
    }
    closedir(d);
    return found;
}

int main(int argc, char **argv)
{
    join_init_ns();

    {
        int instrument = 1;
        int fd = open(HOOK_LOG, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
        if (fd < 0)
            fd = open(HOOK_LOG_DEV, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
        if (fd < 0)
            fd = open(HOOK_LOG_OLD, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        char msg[200];
        int n = snprintf(msg, sizeof msg, "sa-wrap: starting sa_main profile=%s\n",
                         (argc > 1) ? argv[1] : "(none)");
        if (n > 0 && write(1, msg, (size_t)n) < 0) { }
    }
    /* wait for the token service: foundation loads its SA list once at startup
     * and bms (401) depends on 3503, so hold the exec until that process exists. */
    {
        int hold = 0;
        for (int i = 1; i < argc; i++)
            if (0)
                hold = 1;
        if (hold) {
            for (int s = 0; s < 180; s++) {
                if (proc_exists("accesstoken_service"))
                    break;
                sleep(1);
            }
            /* the process exists before SA 3503 is registered: give it time */
            sleep(40);
        }
    }
    argv[0] = (char *)REAL_BIN;
    /* Order matters: the first library in the list wins symbol resolution.
     * libdsu_codesign_permissive must precede libiohook because both define
     * ioctl: only the first interposer runs.  It handles the OHOS fs-verity /
     * code-sign enable ioctls ('f',133/200) itself and forwards every other
     * request with RTLD_NEXT so libiohook still fakes the private Huawei
     * binder ioctl (0xc008621e) the same way as before.
     * libatokenhook already answers GetSelfTokenID as 0x28000000|pid, which is
     * the same rule libop13compat keeps for AppSpawn children, so appending is
     * safe here; bm's IsOsAccountForeground interpose has no competitor. */
    setenv("LD_PRELOAD", "/system/lib64/libdsu_codesign_permissive.so:/system/lib64/libsamgr_desktop_bridge.so:/system/lib64/libdsu_account_bootstrap.so:/system/lib64/libop13compat.so:/system/lib64/libatokenhook.so:/system/lib64/libiohook.so:/system/lib64/libdsu_install_permissive.so:/system/lib64/libkpad_input_compat.so", 1);
    execv(REAL_BIN, argv);
    return 127;
}
