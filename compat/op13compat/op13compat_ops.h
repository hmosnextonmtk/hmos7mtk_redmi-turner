#ifndef OP13COMPAT_OPS_H
#define OP13COMPAT_OPS_H
/* Shared runtime operations for the ported PJZ110 compatibility layer.
 *
 *   op13compat_scan_register(): walk /proc, register every live known DSU
 *       service in /metadata/gsi/dsu/op13compat/native-services-v2.tsv.
 *   op13compat_write_tokens(): regenerate the access_token native-token array
 *       from that registry, using the OnePlus 13 rule
 *           tokenId = 0x28000000 | pid, uid = 0, APL = 3, version = 1
 *       (tools/prepare_desktop_tokens.py in the reference tree) and the array
 *       root format that init.ohos consumes.
 *
 * Both the registry tool (op13compat_registry) and the parameter daemon
 * (paramd, 60 s tick) include this header, so the rules cannot drift apart.
 *
 * Deviation from the reference generator: the reference read the per-service
 * permission sets from native-service-configs.json shipped with the tested
 * package.  That file is not part of this tree, so the arrays default to []
 * and can be supplied through a tiny TSV instead:
 *     /metadata/gsi/dsu/op13compat/native-service-configs.tsv
 *     name <TAB> d-caps(csv) <TAB> permission(csv) <TAB> permission_acls(csv)
 */
#include "dsu_service_scope.h"
#include <dirent.h>

#define OP13COMPAT_TOKEN_DIR  "/data/service/el0/access_token"
#define OP13COMPAT_TOKEN_JSON OP13COMPAT_TOKEN_DIR "/nativetoken.json"
#define OP13COMPAT_TOKEN_TMP  OP13COMPAT_TOKEN_DIR "/.nativetoken.json.op13compat"
#define OP13COMPAT_CONFIG_TSV DSU_COMPAT_DIR "/native-service-configs.tsv"
#define OP13COMPAT_TOKEN_BASE 0x28000000ULL
#define OP13COMPAT_MAX_SERVICES 96
#define OP13COMPAT_MAX_CONFIGS 96

/* Every identity the ported dsu_service_scope.h can certify in this image. */
static const char *op13compat_service_names[] = {
    "hdf_devmgr", "allocator_host", "composer_host", "render_service",
    "bootanimation", "bm", "aa", "appspawn", "samgr", "paramd",
    "memmgrservice", "param_watcher", "accesstoken_service", "foundation",
    "accountmgr", "installs", "huks_service", "multimodalinput",
    "wallpaper_service", "theme_manager_service", "audio_server",
    "distributeddata",
};

static unsigned op13compat_service_count(void)
{
    return (unsigned)(sizeof(op13compat_service_names) /
                      sizeof(op13compat_service_names[0]));
}

/* HDF devhosts share /vendor/bin/hdf_devhost; argv "-i 0|1" is the service id.
 * Mirrors dsu_native_registry.c (reference) which refuses ambiguous rows. */
static int op13compat_devhost_index(int pid, const char *name)
{
    if (strcmp(name, "allocator_host") && strcmp(name, "composer_host")) return 1;
    char path[80], args[512] = {0};
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(args, 1, sizeof(args) - 1, f);
    fclose(f);
    const char *wanted = !strcmp(name, "allocator_host") ? "0" : "1";
    char *a = args;
    while (a < args + n) {
        size_t len = strnlen(a, (size_t)(args + n - a));
        if (!strcmp(a, "-i") && a + len + 1 < args + n)
            return !strcmp(a + len + 1, wanted);
        if (!len) break;
        a += len + 1;
    }
    return 0;
}

/* Register every live known service that has no current-boot row yet.
 * Returns the number of new rows, or -1 with the reason in note. */
static int op13compat_scan_register(char *note, size_t notelen)
{
    if (note && notelen) note[0] = 0;
    if (!dsu_runtime()) {
        if (note) snprintf(note, notelen, "not a DSU boot");
        return -1;
    }
    if (getuid() || geteuid()) {
        if (note) snprintf(note, notelen, "not root");
        return -1;
    }
    DIR *proc = opendir("/proc");
    if (!proc) {
        if (note) snprintf(note, notelen, "opendir /proc errno=%d", errno);
        return -1;
    }
    int added = 0;
    struct dirent *e;
    char detail[160] = {0};
    while ((e = readdir(proc))) {
        char *end = NULL;
        long value = strtol(e->d_name, &end, 10);
        if (!end || *end || value <= 1 || value > 0xfffff) continue;
        int pid = (int)value;
        for (unsigned i = 0; i < op13compat_service_count(); ++i) {
            const char *name = op13compat_service_names[i];
            if (!dsu_known_service(pid, name)) continue;
            if (!op13compat_devhost_index(pid, name)) continue;
            char have[64] = {0};
            if (dsu_registered_service(pid, have)) break; /* already a live row */
            if (!dsu_register_child(pid, name)) {
                if (note && (int)strlen(note) < (int)notelen - 40)
                    snprintf(note + strlen(note), notelen - strlen(note),
                             (note[0] ? ",reg-fail:%d/%s" : "reg-fail:%d/%s"), pid, name);
                break;
            }
            added++;
            if (detail[0]) strncat(detail, ",", sizeof(detail) - strlen(detail) - 1);
            strncat(detail, name, sizeof(detail) - strlen(detail) - 1);
            break;
        }
    }
    closedir(proc);
    if (note) {
        if (added) snprintf(note, notelen, "%s", detail);
        else if (!note[0]) snprintf(note, notelen, "no new service");
    }
    return added;
}

struct op13compat_config {
    char name[64];
    char dcaps[256];
    char perms[512];
    char acls[256];
};

static void op13compat_trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = 0;
    while (*s == ' ' || *s == '\t') memmove(s, s + 1, strlen(s));
}

static int op13compat_load_configs(struct op13compat_config *cfg, int max)
{
    FILE *f = fopen(OP13COMPAT_CONFIG_TSV, "r");
    if (!f) return 0;
    int n = 0;
    char line[1024];
    while (n < max && fgets(line, sizeof(line), f)) {
        char *fields[4] = {0};
        int count = 0;
        char *p = line;
        while (count < 4) {
            fields[count++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0;
            p = tab + 1;
        }
        if (count < 2) continue;
        op13compat_trim(fields[0]);
        if (!fields[0][0] || fields[0][0] == '#') continue;
        snprintf(cfg[n].name, sizeof(cfg[n].name), "%s", fields[0]);
        cfg[n].dcaps[0] = cfg[n].perms[0] = cfg[n].acls[0] = 0;
        if (count > 1) { op13compat_trim(fields[1]); snprintf(cfg[n].dcaps, sizeof(cfg[n].dcaps), "%s", fields[1]); }
        if (count > 2) { op13compat_trim(fields[2]); snprintf(cfg[n].perms, sizeof(cfg[n].perms), "%s", fields[2]); }
        if (count > 3) { op13compat_trim(fields[3]); snprintf(cfg[n].acls, sizeof(cfg[n].acls), "%s", fields[3]); }
        n++;
    }
    fclose(f);
    return n;
}

static const struct op13compat_config *op13compat_config_for(
        const struct op13compat_config *cfg, int count, const char *name)
{
    for (int i = 0; i < count; ++i)
        if (!strcmp(cfg[i].name, name)) return &cfg[i];
    return NULL;
}

/* Emit a JSON string array from a comma/space separated list. */
static void op13compat_emit_list(FILE *out, const char *csv)
{
    if (!csv || !csv[0]) { fputs("[]", out); return; }
    char work[512];
    snprintf(work, sizeof(work), "%s", csv);
    fputc('[', out);
    int first = 1;
    char *save = NULL;
    for (char *tok = strtok_r(work, ", ", &save); tok; tok = strtok_r(NULL, ", ", &save)) {
        fprintf(out, "%s\"%s\"", first ? "" : ", ", tok);
        first = 0;
    }
    fputc(']', out);
}

/* Write the array-root token document (same shape as the reference
 * python json.dumps(tokens, indent=2)) for names/pids/count. Split out of
 * op13compat_write_tokens so the exact rule can be unit tested off-device. */
static void op13compat_emit_tokens(FILE *out, const char names[][64], const int *pids,
                                   int count, const struct op13compat_config *cfg, int cfgs)
{
    fputs("[", out);
    for (int i = 0; i < count; ++i) {
        const struct op13compat_config *c = op13compat_config_for(cfg, cfgs, names[i]);
        fprintf(out, "%s\n  {\n", i ? "," : "");
        fprintf(out, "    \"processName\": \"%s\",\n", names[i]);
        fprintf(out, "    \"APL\": 3,\n");
        fprintf(out, "    \"version\": 1,\n");
        fprintf(out, "    \"tokenId\": %llu,\n",
                (unsigned long long)(OP13COMPAT_TOKEN_BASE | (unsigned long long)pids[i]));
        fprintf(out, "    \"tokenAttr\": 0,\n");
        fprintf(out, "    \"uid\": 0,\n");
        fputs("    \"dcaps\": ", out); op13compat_emit_list(out, c ? c->dcaps : NULL); fputs(",\n", out);
        fputs("    \"permissions\": ", out); op13compat_emit_list(out, c ? c->perms : NULL); fputs(",\n", out);
        fputs("    \"nativeAcls\": ", out); op13compat_emit_list(out, c ? c->acls : NULL); fputs("\n", out);
        fputs("  }", out);
    }
    fprintf(out, "%s]\n", count ? "\n" : "");
}

/* Rebuild nativetoken.json from the verified current-boot registry.
 * Returns the number of tokens written, or -1 with the reason in note. */
static int op13compat_write_tokens(char *note, size_t notelen)
{
    if (note && notelen) note[0] = 0;
    if (!dsu_runtime()) {
        if (note) snprintf(note, notelen, "not a DSU boot");
        return -1;
    }
    struct stat st;
    if (stat(OP13COMPAT_TOKEN_DIR, &st) || !S_ISDIR(st.st_mode)) {
        if (note) snprintf(note, notelen, "no %s yet", OP13COMPAT_TOKEN_DIR);
        return -1;
    }
    char boot[64];
    if (!dsu_boot_id(boot)) {
        if (note) snprintf(note, notelen, "no boot_id");
        return -1;
    }
    FILE *reg = fopen(DSU_NATIVE_REGISTRY, "r");
    if (!reg) {
        if (note) snprintf(note, notelen, "no registry");
        return -1;
    }
    char names[OP13COMPAT_MAX_SERVICES][64];
    int pids[OP13COMPAT_MAX_SERVICES];
    int count = 0;
    char line[256];
    while (fgets(line, sizeof(line), reg)) {
        char b[64], service[64];
        int pid, uid;
        unsigned long long ticks, mnt;
        if (sscanf(line, "%63s %d %llu %llu %d %63s", b, &pid, &ticks, &mnt, &uid, service) != 6)
            continue;
        if (strcmp(b, boot) || uid || pid <= 1 || pid >= 0x100000) continue;
        unsigned long long actual_ticks = 0, actual_mnt = 0;
        if (!dsu_process_epoch(pid, &actual_ticks, &actual_mnt)) continue;
        if (actual_ticks != ticks || actual_mnt != mnt) continue;
        if (!dsu_known_service(pid, service)) continue;
        if (!op13compat_devhost_index(pid, service)) continue;
        int duplicate = 0;
        for (int i = 0; i < count; ++i)
            if (!strcmp(names[i], service)) { duplicate = 1; break; }
        if (duplicate || count >= OP13COMPAT_MAX_SERVICES) continue;
        snprintf(names[count], sizeof(names[count]), "%s", service);
        pids[count] = pid;
        count++;
    }
    fclose(reg);

    struct op13compat_config cfg[OP13COMPAT_MAX_CONFIGS];
    int cfgs = op13compat_load_configs(cfg, OP13COMPAT_MAX_CONFIGS);

    (void)unlink(OP13COMPAT_TOKEN_TMP);
    int fd = open(OP13COMPAT_TOKEN_TMP, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0640);
    if (fd < 0) {
        if (note) snprintf(note, notelen, "open tmp errno=%d", errno);
        return -1;
    }
    FILE *out = fdopen(fd, "w");
    if (!out) { close(fd); unlink(OP13COMPAT_TOKEN_TMP); return -1; }
    op13compat_emit_tokens(out, (const char (*)[64])names, pids, count, cfg, cfgs);
    /* b367: AccessTokenInfoManager::Init runs as uid 3020 (access_token) and
     * reads this exact path.  A root:root 0640 file is unreadable there, so
     * Init returned before hasInited_/tokenMonitor_ were set and the next
     * VerifyAccessToken dereferenced the null VerifyAccessTokenMonitor
     * (ReportExceptionalAccessTokenUsage) -> SIGSEGV.  Publish the final
     * file as 0:3020 0640, the ownership the donor/reference uses. */
    if (fchown(fd, 0, 3020) || fchmod(fd, 0640) || fflush(out)) {
        int saved = errno;
        fclose(out); unlink(OP13COMPAT_TOKEN_TMP);
        if (note) snprintf(note, notelen, "write errno=%d", saved);
        return -1;
    }
    if (fclose(out)) {
        int saved = errno;
        unlink(OP13COMPAT_TOKEN_TMP);
        if (note) snprintf(note, notelen, "close errno=%d", saved);
        return -1;
    }
    if (rename(OP13COMPAT_TOKEN_TMP, OP13COMPAT_TOKEN_JSON)) {
        int saved = errno;
        unlink(OP13COMPAT_TOKEN_TMP);
        if (note) snprintf(note, notelen, "rename errno=%d", saved);
        return -1;
    }
    if (note) snprintf(note, notelen, "%d tokens", count);
    return count;
}

#endif
