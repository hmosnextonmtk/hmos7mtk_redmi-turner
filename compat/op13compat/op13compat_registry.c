/* op13compat_registry - service registration tool for the ported PJZ110
 * compatibility layer (reference: op13_ref/src/dsu_native_registry.c, 65 lines).
 *
 * Reference behaviour kept verbatim:
 *   --snapshot   print the current-boot, still-live, root-owned registry rows
 *                (that is exactly what tools/prepare_desktop_tokens.py in the
 *                OnePlus 13 tree consumed to build native tokens).
 * Reference behaviour replaced:
 *   --refresh-display walked the children of the desktop display launcher and
 *   registered them. This image has no /data/local/tmp/hmos7-display launcher,
 *   so --scan registers every live known service instead; --register does one
 *   explicit pid/name pair for a caller that already knows the child.
 * Added:
 *   --status     show the registry path, its permissions and the row count.
 *
 * The rules (boot_id + pid + process reuse ticks + mount namespace + root UID +
 * a whitelisted executable) live in dsu_service_scope.h and are shared with
 * libop13compat.so and paramd, never duplicated.
 */
#define _GNU_SOURCE
#include "op13compat_ops.h"

static int usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s --snapshot | --scan | --status | --register PID NAME\n"
            "  registry: %s\n", argv0, DSU_NATIVE_REGISTRY);
    return 2;
}

static int snapshot(void)
{
    FILE *f = fopen(DSU_NATIVE_REGISTRY, "r");
    if (!f) return 2;
    char line[256], boot[64], current[64], name[64];
    if (!dsu_boot_id(current)) { fclose(f); return 2; }
    while (fgets(line, sizeof(line), f)) {
        int pid, uid;
        unsigned long long ticks, mnt, actual_ticks, actual_mnt;
        if (sscanf(line, "%63s %d %llu %llu %d %63s", boot, &pid, &ticks, &mnt, &uid, name) != 6 ||
                strcmp(boot, current) || uid || !dsu_process_epoch(pid, &actual_ticks, &actual_mnt) ||
                ticks != actual_ticks || mnt != actual_mnt ||
                !dsu_known_service(pid, name) || !op13compat_devhost_index(pid, name))
            continue;
        fputs(line, stdout);
    }
    fclose(f);
    return 0;
}

static int status(void)
{
    struct stat st;
    printf("dir      %s: %s\n", DSU_COMPAT_DIR,
           stat(DSU_COMPAT_DIR, &st) == 0 ? "present" : "missing");
    printf("registry %s: %s", DSU_NATIVE_REGISTRY,
           stat(DSU_NATIVE_REGISTRY, &st) == 0 ? "present" : "missing");
    if (stat(DSU_NATIVE_REGISTRY, &st) == 0)
        printf(" mode=%o uid=%u size=%ld", st.st_mode & 07777, (unsigned)st.st_uid, (long)st.st_size);
    printf("\n");
    FILE *f = fopen(DSU_NATIVE_REGISTRY, "r");
    int rows = 0, live = 0;
    char boot[64], current[64] = {0}, line[256];
    (void)dsu_boot_id(current);
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char b[64], name[64];
            int pid, uid;
            unsigned long long ticks, mnt, at = 0, am = 0;
            if (sscanf(line, "%63s %d %llu %llu %d %63s", b, &pid, &ticks, &mnt, &uid, name) != 6)
                continue;
            rows++;
            if (!strcmp(b, current) && !uid && dsu_process_epoch(pid, &at, &am) &&
                    at == ticks && am == mnt)
                live++;
        }
        fclose(f);
    }
    printf("rows=%d live_current_boot=%d runtime=%s pid1_scope=%s\n",
           rows, live, dsu_runtime() ? "yes" : "no", dsu_pid1_scope() ? "yes" : "no");
    printf("tokens   %s: %s\n", OP13COMPAT_TOKEN_JSON,
           stat(OP13COMPAT_TOKEN_JSON, &st) == 0 ? "present" : "missing");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return usage(argv[0]);
    if (!strcmp(argv[1], "--snapshot")) return snapshot();
    if (!strcmp(argv[1], "--status")) return status();
    if (!strcmp(argv[1], "--scan")) {
        char note[200];
        int added = op13compat_scan_register(note, sizeof note);
        printf("scan added=%d %s\n", added, note);
        char tokens[200];
        int written = op13compat_write_tokens(tokens, sizeof tokens);
        printf("tokens written=%d %s\n", written, tokens);
        return added < 0 ? 2 : 0;
    }
    if (!strcmp(argv[1], "--register")) {
        if (argc != 4) return usage(argv[0]);
        int pid = atoi(argv[2]);
        const char *name = argv[3];
        if (pid <= 1 || !dsu_known_service(pid, name)) {
            fprintf(stderr, "not a known service: pid=%d name=%s\n", pid, name);
            return 2;
        }
        if (!op13compat_devhost_index(pid, name)) {
            fprintf(stderr, "devhost -i does not match %s\n", name);
            return 2;
        }
        if (!dsu_register_child(pid, name)) {
            fprintf(stderr, "registration failed (root? runtime? epoch?) errno=%d\n", errno);
            return 2;
        }
        return 0;
    }
    return usage(argv[0]);
}
