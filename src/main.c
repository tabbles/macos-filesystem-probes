#include "probe.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <time.h>
#include <unistd.h>

const char *g_volume = "none";
int g_failures;

static void emit(const char *id, const char *status, const char *fmt, va_list ap) {
    printf("{\"volume\":\"%s\",\"case\":\"%s\",\"status\":\"%s\",\"detail\":{", g_volume, id, status);
    vprintf(fmt, ap);
    puts("}}");
    fflush(stdout);
}
void report(const char *id, const char *status, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); emit(id, status, fmt, ap); va_end(ap);
}
bool check(bool ok, const char *id, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); emit(id, ok ? "pass" : "fail", fmt, ap); va_end(ap);
    g_failures += !ok;
    return ok;
}
void must(bool ok, const char *what) {
    if (ok) return;
    fprintf(stderr, "harness error on %s: %s: %s\n", g_volume, what, strerror(errno));
    exit(3);
}
double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
void make_file(int dir, const char *name, const char *text) {
    int fd = openat(dir, name, O_CREAT | O_EXCL | O_WRONLY, 0644);
    must(fd >= 0, name);
    must(write(fd, text, strlen(text)) == (ssize_t)strlen(text), "write fixture");
    close(fd);
}
int open_dir(int parent, const char *name) {
    must(mkdirat(parent, name, 0755) == 0 || errno == EEXIST, name);
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    must(fd >= 0, name);
    return fd;
}
struct stat look(int dir, const char *name) {
    struct stat st;
    must(fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0, name);
    return st;
}
bool exists(int dir, const char *name) {
    struct stat st;
    return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
}
bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}
void volume_uuid(const char *path, uuid_t out) {
    struct statfs fs;
    must(statfs(path, &fs) == 0, "statfs");
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_UUID };
    struct __attribute__((packed, aligned(4))) { uint32_t len; uuid_t uuid; } buf;
    must(getattrlist(fs.f_mntonname, &al, &buf, sizeof buf, 0) == 0, "volume UUID");
    memcpy(out, buf.uuid, sizeof(uuid_t));
}
id_support volume_support(const char *path, uint32_t *valid, uint32_t *capabilities) {
    struct statfs fs;
    must(statfs(path, &fs) == 0, "statfs");
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES };
    struct __attribute__((packed, aligned(4))) { uint32_t len; vol_capabilities_attr_t caps; } buf;
    must(getattrlist(fs.f_mntonname, &al, &buf, sizeof buf, 0) == 0, "volume capabilities");
    *valid = buf.caps.valid[VOL_CAPABILITIES_FORMAT]; *capabilities = buf.caps.capabilities[VOL_CAPABILITIES_FORMAT];
    // getattrlist(2): PATH_FROM_ID "implies that object IDs on this file system are persistent and not recycled".
    return id_qualify(*valid, *capabilities, VOL_CAP_FMT_PATH_FROM_ID | VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_64BIT_OBJECT_IDS);
}
object_id object_of(const struct stat *st, const uuid_t volume) {
    object_id o = { .file_id = st->st_ino };
    memcpy(o.volume, volume, sizeof o.volume);
    return o;
}
bool extended(int dir, const char *name, uint64_t *link_id, uint64_t *ext_flags) {
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_RETURNED_ATTRS,
                           .forkattr = ATTR_CMNEXT_LINKID | ATTR_CMNEXT_EXT_FLAGS };
    struct __attribute__((packed, aligned(4))) {
        uint32_t len; attribute_set_t got; uint64_t link, ext;
    } buf;
    if (getattrlistat(dir, name, &al, &buf, sizeof buf,
                      FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED | FSOPT_PACK_INVAL_ATTRS) != 0) return false;
    if ((buf.got.forkattr & al.forkattr) != al.forkattr) return false;
    *link_id = buf.link; *ext_flags = buf.ext;
    return true;
}
uint64_t hash_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

static int usage(void) {
    fputs("usage: probe <volume-label> <command> <mounted-root> [args]\n"
          "  identity insensitive|sensitive   remount-save FILE   remount-check FILE\n"
          "  xattr   events   former before|after   matrix\n"
          "  reference   fixture   checkpoint FILE [race]   mutate GROUP\n"
          "  replay FILE GROUP [late|during|injected-no-history|injected-timeout]\n"
          "  fallback-control   resident FILE   unseen TREE REPEATS   catchup\n"
          "  corpus FILES   churn   bench MODE CACHE   ids LABEL\n", stderr);
    return 2;
}
int main(int argc, char **argv) {
    if (argc < 4) return usage();
    g_volume = argv[1];
    const char *cmd = argv[2], *root = argv[3], *a = argc > 4 ? argv[4] : NULL, *b = argc > 5 ? argv[5] : NULL;
    if (geteuid() == 0) { fputs("refusing to run as root\n", stderr); return 2; }
#define IS(s) (strcmp(cmd, s) == 0)
    if (IS("identity") && a) run_identity(root, strcmp(a, "insensitive") == 0);
    else if (IS("remount-save") && a) run_remount(root, a, true);
    else if (IS("remount-check") && a) run_remount(root, a, false);
    else if (IS("xattr")) run_xattr(root);
    else if (IS("events")) run_events(root);
    else if (IS("former") && a) run_former(root, a);
    else if (IS("fixture")) run_fixture(root);
    else if (IS("checkpoint") && a) run_checkpoint(root, a, b != NULL);
    else if (IS("mutate") && a) run_mutate(root, a);
    else if (IS("replay") && a && b) run_replay(root, a, b, argc > 6 ? argv[6] : "");
    else if (IS("reference")) run_reference(root);
    else if (IS("fallback-control")) run_fallback_control(root);
    else if (IS("resident") && a) run_resident(root, a);
    else if (IS("unseen") && a && b) run_unseen(root, a, atoi(b));
    else if (IS("catchup")) run_catchup(root);
    else if (IS("matrix")) run_matrix(root);
    else if (IS("corpus") && a) run_corpus(root, atol(a));
    else if (IS("churn")) run_churn(root);
    else if (IS("bench") && a && b) run_bench(root, a, b);
    else if (IS("ids") && a) run_ids(root, a);
    else return usage();
    return g_failures != 0;
}
