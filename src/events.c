// C. FSEvents: what a live stream reports, and checkpoint, replay and reconciliation.
#include "probe.h"
#include <CoreServices/CoreServices.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/xattr.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

_Static_assert(EV_MUST_SCAN == kFSEventStreamEventFlagMustScanSubDirs, "flag");
_Static_assert(EV_USER_DROPPED == kFSEventStreamEventFlagUserDropped, "flag");
_Static_assert(EV_KERNEL_DROPPED == kFSEventStreamEventFlagKernelDropped, "flag");
_Static_assert(EV_IDS_WRAPPED == kFSEventStreamEventFlagEventIdsWrapped, "flag");
_Static_assert(EV_HISTORY_DONE == kFSEventStreamEventFlagHistoryDone, "flag");
_Static_assert(EV_ROOT_CHANGED == kFSEventStreamEventFlagRootChanged, "flag");
_Static_assert(EV_MOUNT == kFSEventStreamEventFlagMount, "flag");
_Static_assert(EV_UNMOUNT == kFSEventStreamEventFlagUnmount, "flag");

#define DIRECTORY_LEVEL 0x80000000u                          // ours: leave out FileEvents

// --- Stream ---------------------------------------------------------------
typedef struct { char path[512]; uint32_t flags; uint64_t id, file_id; bool live; } event;
typedef struct {
    FSEventStreamRef stream; dispatch_queue_t queue;
    pthread_mutex_t lock; pthread_cond_t wake;
    event *v; size_t n, cap;
    bool history_done; double last_ms;
    char prefix[3][PATH_MAX];                               // real path, path without firmlinks, path on the device
} watcher;

static void on_events(ConstFSEventStreamRef s, void *info, size_t n, void *paths,
                      const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)s;
    watcher *w = info;
    pthread_mutex_lock(&w->lock);
    for (size_t i = 0; i < n; i++) {
        if (flags[i] & kFSEventStreamEventFlagHistoryDone) { w->history_done = true; continue; }
        if (w->n == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 1024;
            w->v = realloc(w->v, w->cap * sizeof *w->v);
            must(w->v != NULL, "event buffer");
        }
        event *e = &w->v[w->n++];
        *e = (event){ .flags = flags[i], .id = ids[i], .live = w->history_done };
        CFDictionaryRef d = CFArrayGetValueAtIndex(paths, (CFIndex)i);
        CFNumberRef file = CFDictionaryGetValue(d, kFSEventStreamEventExtendedFileIDKey);
        if (file) CFNumberGetValue(file, kCFNumberSInt64Type, &e->file_id);
        char full[PATH_MAX] = "";
        CFStringRef p = CFDictionaryGetValue(d, kFSEventStreamEventExtendedDataPathKey);
        must(p && CFStringGetFileSystemRepresentation(p, full, sizeof full), "event path");
        const char *rel = full;
        for (int k = 0; k < 3 && rel == full; k++) {
            size_t cut = strlen(w->prefix[k]);
            if (cut && !strncmp(full, w->prefix[k], cut) && (full[cut] == '/' || !full[cut])) rel = full + cut;
        }
        while (*rel == '/') rel++;
        snprintf(e->path, sizeof e->path, "%s", rel);
        size_t len = strlen(e->path);
        if (len && e->path[len - 1] == '/') e->path[len - 1] = 0;
    }
    w->last_ms = now_ms();
    pthread_cond_broadcast(&w->wake);
    pthread_mutex_unlock(&w->lock);
}
static void plain_path(const char *path, char *out) {
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    must(fd >= 0 && fcntl(fd, F_GETPATH_NOFIRMLINK, out) == 0, path);
    close(fd);
}
// `device` uses the volume-aware API, which takes a path relative to the volume root.
static watcher *watch(const char *path, bool device, uint64_t since, uint32_t extra) {
    watcher *w = calloc(1, sizeof *w);
    must(w && realpath(path, w->prefix[0]), "watch path");
    struct statfs fs; char mount[PATH_MAX];
    must(statfs(path, &fs) == 0, "statfs");
    plain_path(path, w->prefix[1]); plain_path(fs.f_mntonname, mount);
    size_t cut = strlen(mount);
    must(!strncmp(w->prefix[1], mount, cut), "path on volume");
    const char *below = w->prefix[1] + cut;
    while (*below == '/') below++;
    memmove(w->prefix[2], below, strlen(below) + 1);
    pthread_mutex_init(&w->lock, NULL); pthread_cond_init(&w->wake, NULL);
    w->history_done = since == kFSEventStreamEventIdSinceNow;
    w->queue = dispatch_queue_create("probe.events", DISPATCH_QUEUE_SERIAL);
    CFStringRef s = CFStringCreateWithFileSystemRepresentation(NULL, device ? w->prefix[2] : w->prefix[0]);
    must(s != NULL, "watch string");
    CFArrayRef list = CFArrayCreate(NULL, (const void **)&s, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext ctx = { .info = w };
    uint32_t flags = kFSEventStreamCreateFlagUseCFTypes | kFSEventStreamCreateFlagUseExtendedData |
                     kFSEventStreamCreateFlagNoDefer | extra;
    if (extra & DIRECTORY_LEVEL) flags &= ~(uint32_t)DIRECTORY_LEVEL; else flags |= kFSEventStreamCreateFlagFileEvents;
    struct stat st;
    must(stat(path, &st) == 0, path);
    w->stream = device ? FSEventStreamCreateRelativeToDevice(NULL, on_events, &ctx, st.st_dev, list, since, 0.05, flags)
                       : FSEventStreamCreate(NULL, on_events, &ctx, list, since, 0.05, flags);
    must(w->stream != NULL, "create stream");
    FSEventStreamSetDispatchQueue(w->stream, w->queue);
    must(FSEventStreamStart(w->stream), "start stream");
    CFRelease(list); CFRelease(s);
    return w;
}
static void unwatch(watcher *w) {
    FSEventStreamStop(w->stream); FSEventStreamInvalidate(w->stream); FSEventStreamRelease(w->stream);
    dispatch_sync(w->queue, ^{});
    dispatch_release(w->queue); free(w->v); free(w);
}
static void nap(watcher *w, double ms) {                     // lock held
    struct timespec rel = { 0, (long)(ms * 1e6) };
    pthread_cond_timedwait_relative_np(&w->wake, &w->lock, &rel);
}
static bool await_history(watcher *w, double ms) {
    double end = now_ms() + ms;
    pthread_mutex_lock(&w->lock);
    while (!w->history_done && now_ms() < end) nap(w, 50);
    bool ok = w->history_done;
    pthread_mutex_unlock(&w->lock);
    return ok;
}
static bool await_path(watcher *w, const char *path, double ms) {
    bool seen = false; size_t at = 0;
    double end = now_ms() + ms;
    pthread_mutex_lock(&w->lock);
    while (!seen && now_ms() < end) {
        for (; at < w->n && !seen; at++) seen = !strcmp(w->v[at].path, path);
        if (!seen) nap(w, 50);
    }
    pthread_mutex_unlock(&w->lock);
    return seen;
}
// Returns once nothing has arrived for `quiet` ms, or at the deadline (false).
static bool settle(watcher *w, double quiet, double ms) {
    double start = now_ms(), end = start + ms;
    FSEventStreamFlushSync(w->stream);
    pthread_mutex_lock(&w->lock);
    bool ok = false;
    while (!ok && now_ms() < end) {
        double since = now_ms() - (w->last_ms > start ? w->last_ms : start);
        if (since >= quiet) ok = true; else nap(w, 20);
    }
    pthread_mutex_unlock(&w->lock);
    return ok;
}
// A stream is ready once it has reported a file made after it was started.
// The same marker shows that a replay has caught up with everything done before it.
static void await_ready(watcher *w, int top) {
    static int made; char name[64];
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "ready-%d-%d", getpid(), made++);
        make_file(top, name, "");
        if (await_path(w, name, 1000)) return;
    }
    must(false, "stream never became ready");
}

// --- Live observations ----------------------------------------------------
static const struct { uint32_t bit; const char *name; } flag_names[] = {
    { EV_MUST_SCAN, "MustScanSubDirs" }, { EV_USER_DROPPED, "UserDropped" }, { EV_KERNEL_DROPPED, "KernelDropped" },
    { EV_ROOT_CHANGED, "RootChanged" },
    { kFSEventStreamEventFlagItemCreated, "Created" }, { kFSEventStreamEventFlagItemRemoved, "Removed" },
    { kFSEventStreamEventFlagItemInodeMetaMod, "InodeMetaMod" }, { kFSEventStreamEventFlagItemRenamed, "Renamed" },
    { kFSEventStreamEventFlagItemModified, "Modified" }, { kFSEventStreamEventFlagItemFinderInfoMod, "FinderInfoMod" },
    { kFSEventStreamEventFlagItemChangeOwner, "ChangeOwner" }, { kFSEventStreamEventFlagItemXattrMod, "XattrMod" },
    { kFSEventStreamEventFlagItemIsHardlink, "IsHardlink" }, { kFSEventStreamEventFlagItemIsLastHardlink, "IsLastHardlink" },
    { kFSEventStreamEventFlagItemCloned, "Cloned" },
};
static void describe(uint32_t f, char *out, size_t cap) {
    size_t at = 0; out[0] = 0;
    for (size_t i = 0; i < sizeof flag_names / sizeof *flag_names; i++)
        if (f & flag_names[i].bit && at < cap)
            at += (size_t)snprintf(out + at, cap - at, "%s%s", at ? "+" : "", flag_names[i].name);
}
static int op_fd(int d, const char *n) { int fd = openat(d, n, O_RDWR); must(fd >= 0, n); return fd; }
static void op_create(int d) { make_file(d, "f", "one"); }
static void op_write(int d) { int fd = op_fd(d, "f"); must(pwrite(fd, "two", 3, 0) == 3, "write"); close(fd); }
static void op_chmod(int d) { must(fchmodat(d, "f", 0600, 0) == 0, "chmod"); }
static void op_xattr(int d) { int fd = op_fd(d, "f"); must(fsetxattr(fd, TAG_XATTR, "t", 1, 0, 0) == 0, "xattr"); close(fd); }
static void op_unxattr(int d) { int fd = op_fd(d, "f"); must(fremovexattr(fd, TAG_XATTR, 0) == 0, "rm xattr"); close(fd); }
static void op_mmap(int d) {
    int fd = op_fd(d, "f"); char *p = mmap(NULL, 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    must(p != MAP_FAILED, "mmap"); p[0] = 'M'; munmap(p, 3); close(fd);
}
static void op_rename(int d) { must(renameat(d, "f", d, "g") == 0, "rename"); }
static void op_link(int d) { must(linkat(d, "g", d, "g2", 0) == 0, "link"); }
static void op_alias_xattr(int d) { int fd = op_fd(d, "g2"); must(fsetxattr(fd, TAG_XATTR, "u", 1, 0, 0) == 0, "xattr"); close(fd); }
static void op_unlink_alias(int d) { must(unlinkat(d, "g2", 0) == 0, "unlink"); }
static void op_delete(int d) { must(unlinkat(d, "g", 0) == 0, "unlink"); }
static void op_second(int d) { make_file(d, "plain", "p"); }
static void op_delete_second(int d) { must(unlinkat(d, "plain", 0) == 0, "unlink"); }
static void op_replace(int d) { make_file(d, "v.tmp", "new"); must(renameat(d, "v.tmp", d, "v") == 0, "replace"); }
static void op_save(int d) {
    make_file(d, "doc", "v1"); make_file(d, "doc.tmp", "v2");
    must(renameat(d, "doc.tmp", d, "doc") == 0, "save");
}
static void op_dir_rename(int d) {
    int s = open_dir(d, "sub"); make_file(s, "x", ""); make_file(s, "y", ""); close(s);
    must(renameat(d, "sub", d, "sub2") == 0, "rename dir");
}
static void op_dir_chmod(int d) { must(fchmodat(d, "sub2", 0700, 0) == 0, "chmod dir"); }
static void op_burst(int d) { char n[16]; for (int i = 0; i < 500; i++) { snprintf(n, sizeof n, "b%d", i); make_file(d, n, ""); } }

// Which streams notice the deletion of a file's last name, after it had two?
static size_t since(watcher *w, size_t from, const char *path) {
    size_t n = 0;
    pthread_mutex_lock(&w->lock);
    for (size_t i = from; i < w->n; i++) n += !strcmp(w->v[i].path, path);
    pthread_mutex_unlock(&w->lock);
    return n;
}
static void last_link(const char *root, int top) {
    static const char *const how[] = { "second-name-first", "original-name-first", "new-stream-before-delete", "never-linked" };
    for (int variant = 0; variant < 4; variant++) for (int round = 0; round < 3; round++) {
        char dname[32], last[64]; snprintf(dname, sizeof dname, "last%d-%d", variant, round);
        int d = open_dir(top, dname);
        watcher *files = watch(root, false, kFSEventStreamEventIdSinceNow, 0);
        watcher *dirs = watch(root, false, kFSEventStreamEventIdSinceNow, DIRECTORY_LEVEL);
        await_ready(files, top);
        const char *keep = variant == 1 ? "k2" : "k", *drop_first = variant == 1 ? "k" : "k2";
        make_file(d, "k", "x");
        if (variant < 3) must(linkat(d, "k", d, "k2", 0) == 0, "link");
        settle(files, 300, 5000);
        if (variant < 3) { must(unlinkat(d, drop_first, 0) == 0, "unlink"); settle(files, 300, 5000); }
        if (variant == 2) { unwatch(files); files = watch(root, false, kFSEventStreamEventIdSinceNow, 0); await_ready(files, top); }
        settle(dirs, 300, 5000);
        size_t f0 = files->n, d0 = dirs->n;
        snprintf(last, sizeof last, "%s/%s", dname, keep);
        must(unlinkat(d, keep, 0) == 0, "unlink last");
        await_path(files, "never", 2000); settle(files, 300, 5000); settle(dirs, 300, 5000);
        report("C.events.last-link", "observed", "\"sequence\":\"%s\",\"round\":%d,\"file_stream_names_file\":%zu,\"file_stream_names_parent\":%zu,\"directory_stream_names_parent\":%zu",
               how[variant], round, since(files, f0, last), since(files, f0, dname), since(dirs, d0, dname));
        unwatch(files); unwatch(dirs); close(d);
    }
}

// What is still reported for a file that has one name now but had two before? `stage` "before" also
// prepares the files for stage "after", which runs when the volume has been detached and attached.
static void former_files(int top, const char *stage, const char *kind) {
    char n[32]; snprintf(n, sizeof n, "former-%s-%s", stage, kind);
    int d = open_dir(top, n); static const char *const names[] = { "f", "v", "k" };
    for (int i = 0; i < 3; i++) {
        make_file(d, names[i], "x");
        if (!strcmp(kind, "never")) continue;
        must(linkat(d, names[i], d, "other", 0) == 0 && unlinkat(d, "other", 0) == 0, "former link");
    }
    close(d);
}
void run_former(const char *root, const char *stage) {
    static const struct { const char *name, *path; void (*run)(int); } ops[] = {
        { "write", "f", op_write }, { "chmod", "f", op_chmod }, { "xattr-set", "f", op_xattr }, { "rename", "f", op_rename },
        { "delete", "g", op_delete }, { "replace-by-rename", "v", op_replace }, { "delete-with-folder", "", NULL },
    };
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    static const char *const kinds[] = { "never", "former" };
    if (!strcmp(stage, "before")) for (int k = 0; k < 2; k++) { former_files(top, "before", kinds[k]); former_files(top, "after", kinds[k]); }
    watcher *w = watch(root, false, kFSEventStreamEventIdSinceNow, 0);
    await_ready(w, top);
    for (int k = 0; k < 2; k++) {
        char dname[32]; snprintf(dname, sizeof dname, "former-%s-%s", stage, kinds[k]);
        int d = open_dir(top, dname); uint64_t link, ext; struct stat st = look(d, "f");
        must(extended(d, "f", &link, &ext), "link id");
        report("A.hardlink.former-marker", "observed", "\"stage\":\"%s\",\"file\":\"%s\",\"links\":%d,\"linkid_equals_file_id\":%s",
               stage, kinds[k], (int)st.st_nlink, link == st.st_ino ? "true" : "false");
        for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
            settle(w, 500, 5000);
            size_t from = w->n; char want[64];
            snprintf(want, sizeof want, "%s%s%s", dname, *ops[i].path ? "/" : "", ops[i].path);
            if (ops[i].run) ops[i].run(d);
            else { must(unlinkat(d, "k", 0) == 0 && unlinkat(d, "v", 0) == 0 && unlinkat(top, dname, AT_REMOVEDIR) == 0, "remove folder"); }
            bool seen = false;                               // stop at the event, or call it silent after the deadline
            for (double end = now_ms() + 3000; !(seen = since(w, from, want) > 0) && now_ms() < end;) {
                pthread_mutex_lock(&w->lock); nap(w, 50); pthread_mutex_unlock(&w->lock);
            }
            g_failures += k == 0 && !seen;                   // a file that never had two names is the control
            report("C.events.former-link", k ? "observed" : seen ? "pass" : "fail", "\"stage\":\"%s\",\"file\":\"%s\",\"op\":\"%s\",\"reported\":%s",
                   stage, kinds[k], ops[i].name, seen ? "true" : "false");
        }
        close(d);
    }
    unwatch(w); close(top);
}

void run_events(const char *root) {
    static const struct { const char *name, *path, *other; void (*run)(int); bool required; } ops[] = {
        { "create", "f", NULL, op_create, true }, { "write", "f", NULL, op_write, true },
        { "chmod", "f", NULL, op_chmod, true }, { "xattr-set", "f", NULL, op_xattr, true },
        { "xattr-remove", "f", NULL, op_unxattr, true }, { "mmap-write", "f", NULL, op_mmap, false },
        { "rename", "f", "g", op_rename, true }, { "hardlink-create", "g2", "g", op_link, true },
        { "xattr-through-alias", "g2", "g", op_alias_xattr, false }, { "hardlink-unlink", "g2", "g", op_unlink_alias, true },
        { "delete-former-hardlink", "g", NULL, op_delete, false }, { "create-second", "plain", NULL, op_second, true },
        { "delete", "plain", NULL, op_delete_second, true }, { "save-by-rename", "doc", "doc.tmp", op_save, true },
        { "directory-rename", "sub", "sub2", op_dir_rename, true }, { "directory-chmod", "sub2", NULL, op_dir_chmod, true },
        { "burst-500", "b0", "b499", op_burst, true },
    };
    int top = open(root, O_RDONLY | O_DIRECTORY);
    must(top >= 0, root);
    watcher *w = watch(root, false, kFSEventStreamEventIdSinceNow, 0);
    await_ready(w, top);
    for (int round = 0; round < 3; round++) {
        char dname[16]; snprintf(dname, sizeof dname, "ev%d", round);
        int dir = open_dir(top, dname);
        settle(w, 300, 5000);
        for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
            size_t from = w->n;                               // quiet: the callback is idle
            ops[i].run(dir);
            char want[64], alt[64], list[1500] = "", names[200];
            snprintf(want, sizeof want, "%s/%s", dname, ops[i].path);
            snprintf(alt, sizeof alt, "%s/%s", dname, ops[i].other ? ops[i].other : "-");
            // Every event has its own flush and quiet period; a deadline bounds the wait.
            bool quiet = settle(w, ops[i].required ? 300 : 1000, 5000);
            pthread_mutex_lock(&w->lock);
            bool hit = false, hit_other = false, increasing = true, with_id = true; size_t at = 0, count = w->n - from;
            for (size_t k = from; k < w->n; k++) {
                const event *e = &w->v[k];
                hit |= !strcmp(e->path, want); hit_other |= !strcmp(e->path, alt);
                increasing &= k == from || e->id > w->v[k - 1].id; with_id &= e->file_id != 0;
                describe(e->flags, names, sizeof names);
                if (k - from < 6 && at < sizeof list)
                    at += (size_t)snprintf(list + at, sizeof list - at, "%s\"%s: %s\"", at ? "," : "", e->path, names);
            }
            pthread_mutex_unlock(&w->lock);
#define DETAIL "\"op\":\"%s\",\"round\":%d,\"events\":%zu,\"names_path\":%s,\"names_other_path\":%s,\"ids_increase\":%s,\"file_ids\":%s,\"settled\":%s,\"first\":[%s]", \
               ops[i].name, round, count, hit ? "true" : "false", hit_other ? "true" : "false", increasing ? "true" : "false", \
               with_id && count ? "true" : "false", quiet ? "true" : "false", list
            if (ops[i].required) check(hit || hit_other, "C.events.live", DETAIL);
            else report("C.events.live", "observed", DETAIL);
        }
        close(dir);
    }
    unwatch(w);

    last_link(root, top);
    char sub[PATH_MAX]; snprintf(sub, sizeof sub, "%s/watched-root", root);
    int wr = open_dir(top, "watched-root");
    w = watch(sub, false, kFSEventStreamEventIdSinceNow, kFSEventStreamCreateFlagWatchRoot);
    await_ready(w, wr);
    must(renameat(top, "watched-root", top, "moved-root") == 0, "move root");
    bool changed = false;
    for (double end = now_ms() + 5000; !changed && now_ms() < end;) {
        pthread_mutex_lock(&w->lock); nap(w, 50);
        for (size_t i = 0; i < w->n; i++) changed |= (w->v[i].flags & EV_ROOT_CHANGED) != 0;
        pthread_mutex_unlock(&w->lock);
    }
    check(changed, "C.events.root-changed", "\"flag_seen\":%s,\"scope\":\"full\"", changed ? "true" : "false");
    unwatch(w); close(wr); close(top);
}

// --- Inventory ------------------------------------------------------------
typedef struct {
    char path[160];
    uint64_t id, size, tag; uint32_t mode, links;
    struct timespec birth, mtime, ctime; bool blind, linked;  // linked: seen with a second name, now or earlier
} item;
typedef struct { item *v; size_t n, cap; } inventory;
typedef struct { long entries, dirs; } work;

static void full_path(char *out, const char *root, const char *rel) { snprintf(out, PATH_MAX, "%s/%s", root, rel); }
static bool fill(const char *root, const char *rel, item *it, work *w) {
    char p[PATH_MAX]; struct stat st;
    full_path(p, root, rel);
    w->entries++;
    if (lstat(p, &st) != 0) return false;
    memset(it, 0, sizeof *it);
    must(strlen(rel) < sizeof it->path, "path length");
    snprintf(it->path, sizeof it->path, "%s", rel);
    it->id = st.st_ino; it->size = (uint64_t)st.st_size; it->mode = st.st_mode; it->links = st.st_nlink;
    it->birth = st.st_birthtimespec; it->mtime = st.st_mtimespec; it->ctime = st.st_ctimespec;
    if (S_ISREG(st.st_mode)) {
        uint8_t buf[256]; ssize_t n = getxattr(p, TAG_XATTR, buf, sizeof buf, 0, XATTR_NOFOLLOW);
        it->tag = n >= 0 ? hash_bytes(99, buf, (size_t)n) : errno == ENOATTR ? 0 : 1;
        it->linked = st.st_nlink > 1;
    } else if (S_ISDIR(st.st_mode)) {
        int fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        it->blind = fd < 0; if (fd >= 0) close(fd);
    }
    return true;
}
static int by_path(const void *a, const void *b) { return strcmp(((const item *)a)->path, ((const item *)b)->path); }
static void append(inventory *v, const item *it) {
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 4096; v->v = realloc(v->v, v->cap * sizeof *v->v); must(v->v != NULL, "inventory"); }
    v->v[v->n++] = *it;
}
static void scan_into(const char *root, const char *rel, inventory *v, work *w) {  // rel and everything below
    item it;
    if (!fill(root, rel, &it, w)) return;
    append(v, &it);
    if (!S_ISDIR(it.mode) || it.blind) return;
    char p[PATH_MAX], sub[300]; full_path(p, root, rel);
    DIR *d = opendir(p);
    if (!d) return;
    w->dirs++;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(sub, sizeof sub, "%s/%s", rel, e->d_name);
        scan_into(root, sub, v, w);
    }
    closedir(d);
}
static void sort(inventory *v) { if (v->n) qsort(v->v, v->n, sizeof *v->v, by_path); }
static item *find(inventory *v, const char *path) {
    item key; snprintf(key.path, sizeof key.path, "%s", path);
    return v->n ? bsearch(&key, v->v, v->n, sizeof *v->v, by_path) : NULL;
}
static void drop(inventory *v, const char *path, bool itself) {
    size_t len = strlen(path), k = 0;
    for (size_t i = 0; i < v->n; i++) {
        const char *q = v->v[i].path;
        bool below = !strncmp(q, path, len) && q[len] == '/', same = !strcmp(q, path);
        if (!(below || (same && itself))) { if (k != i) v->v[k] = v->v[i]; k++; }
    }
    v->n = k;
}
static long differences(const inventory *a, const inventory *b, char *first, size_t cap) {
    long d = 0; size_t i = 0, j = 0; first[0] = 0;
    while (i < a->n || j < b->n) {
        int c = i == a->n ? 1 : j == b->n ? -1 : strcmp(a->v[i].path, b->v[j].path);
        const item *x = c <= 0 ? &a->v[i] : &b->v[j];
        bool differ = c != 0;
        if (!c) {
            const item *y = &b->v[j];
            differ = x->id != y->id || x->size != y->size || x->tag != y->tag || x->mode != y->mode || x->links != y->links ||
                     x->blind != y->blind || memcmp(&x->birth, &y->birth, sizeof x->birth) ||
                     memcmp(&x->mtime, &y->mtime, sizeof x->mtime) || memcmp(&x->ctime, &y->ctime, sizeof x->ctime);
        }
        if (differ && !d++) snprintf(first, cap, "%s %s", c < 0 ? "extra" : c > 0 ? "missing" : "stale", x->path);
        i += c <= 0; j += c >= 0;
    }
    return d;
}

// --- Reconciliation: events name places to look, never what happened there.
// A path also resolves through another spelling of its name on a case-insensitive volume.
static bool spelled_so(const char *root, const char *rel, work *w) {
    char p[PATH_MAX]; full_path(p, root, rel);
    const char *name = strrchr(rel, '/') ? strrchr(rel, '/') + 1 : rel;
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_NAME };
    struct { uint32_t len; attrreference_t ref; char text[1024]; } buf;
    if (getattrlist(p, &al, &buf, sizeof buf, FSOPT_NOFOLLOW) != 0) return false;
    if (!strcmp((char *)&buf.ref + buf.ref.attr_dataoffset, name)) return true;
    // The system may answer with another hard link's name, so let the folder decide.
    p[strlen(p) - strlen(name) - 1] = 0;
    DIR *d = opendir(p); bool found = false;
    if (!d) return false;
    w->dirs++;
    for (struct dirent *e; !found && (e = readdir(d));) found = !strcmp(e->d_name, name);
    closedir(d);
    return found;
}
static void refresh(const char *root, inventory *v, const char *path, bool deep, bool careful, work *w) {
    item now = {0}, old = {0}; item *was = find(v, path);
    bool had = was != NULL, there = fill(root, path, &now, w) && (!careful || spelled_so(root, path, w));
    if (had) old = *was;
    if (had && there && old.id == now.id) now.linked |= old.linked;
    if (!there) {
        if (had) drop(v, path, true);
    } else {
        bool same_dir = had && S_ISDIR(old.mode) && S_ISDIR(now.mode) && old.id == now.id &&
                        !memcmp(&old.birth, &now.birth, sizeof old.birth) && old.mode == now.mode && old.blind == now.blind;
        if (S_ISDIR(now.mode) && (deep || !same_dir)) {
            drop(v, path, true); scan_into(root, path, v, w); sort(v);
        } else if (had) {
            if (S_ISDIR(old.mode) && !same_dir) drop(v, path, false);
            *find(v, path) = now;
        } else { append(v, &now); sort(v); }
    }
    if (!careful) return;
    // One object can have several entries, and an event names only one of them.
    uint64_t ids[2] = { had && old.links > 1 && !S_ISDIR(old.mode) ? old.id : 0, there && now.links > 1 && !S_ISDIR(now.mode) ? now.id : 0 };
    for (size_t i = 0; i < v->n; i++) {
        if (!strcmp(v->v[i].path, path) || !v->v[i].id || (v->v[i].id != ids[0] && v->v[i].id != ids[1])) continue;
        item other; char p[160]; memcpy(p, v->v[i].path, sizeof p);
        if (fill(root, p, &other, w)) v->v[i] = other;
        else { memmove(&v->v[i], &v->v[i + 1], (v->n - i - 1) * sizeof *v->v); v->n--; i--; }
    }
}
typedef struct { char path[512]; rc_scope scope; } target;
static int by_target(const void *a, const void *b) {
    int c = strcmp(((const target *)a)->path, ((const target *)b)->path);
    return c ? c : (int)((const target *)b)->scope - (int)((const target *)a)->scope;
}
static bool in_tree(const char *p) { return !strncmp(p, "tree", 4) && (p[4] == '/' || !p[4]); }
static size_t targets_of(const watcher *w, target **out, rc_scope *widest, uint32_t *flags) {
    target *t = malloc((w->n * 2 + 1) * sizeof *t); size_t n = 0, k = 0;
    must(t != NULL, "targets"); *widest = SCOPE_NONE; *flags = 0;
    for (size_t i = 0; i < w->n; i++) {
        const event *e = &w->v[i];
        rc_scope s = rc_event(e->flags, !e->path[0]);
        if (!in_tree(e->path) && s == SCOPE_PATH) continue;
        if (s > *widest) *widest = s;
        *flags |= e->flags & 0xff;
        if (!in_tree(e->path)) continue;
        snprintf(t[n].path, sizeof t[n].path, "%s", e->path); t[n++].scope = s;
        char *slash = strrchr(e->path, '/');                  // the parent's own metadata
        if (slash) { snprintf(t[n].path, sizeof t[n].path, "%.*s", (int)(slash - e->path), e->path); t[n++].scope = SCOPE_PATH; }
    }
    qsort(t, n, sizeof *t, by_target);
    for (size_t i = 0; i < n; i++) if (!k || strcmp(t[k - 1].path, t[i].path)) t[k++] = t[i];
    *out = t;
    return k;
}

// --- Checkpoint -----------------------------------------------------------
typedef struct { uuid_t volume; bool has_history; CFUUIDBytes history; uint64_t before, after; uint64_t count; } header;
static bool history_uuid(const char *root, CFUUIDBytes *out) {
    struct stat st; must(stat(root, &st) == 0, root);
    CFUUIDRef u = FSEventsCopyUUIDForDevice(st.st_dev);
    if (!u) return false;
    *out = CFUUIDGetUUIDBytes(u); CFRelease(u);
    return true;
}
void run_fixture(const char *root) {
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    int tree = open_dir(top, "tree"); char n[32];
    for (int d = 0; d < 20; d++) {
        snprintf(n, sizeof n, "d%02d", d); int dir = open_dir(tree, n);
        for (int f = 0; f < 50; f++) {
            snprintf(n, sizeof n, "f%02d", f); make_file(dir, n, "fixture");
            if (f % 10 == 0) { int fd = op_fd(dir, n); must(fsetxattr(fd, TAG_XATTR, "seed", 4, 0, 0) == 0, "tag"); close(fd); }
        }
        int deep = open_dir(dir, "deep"); make_file(deep, "leaf", "x"); close(deep); close(dir);
    }
    must(linkat(tree, "d08/f00", tree, "d09/alias", 0) == 0 && linkat(tree, "d10/f00", tree, "d11/alias", 0) == 0, "link");
    watcher *w = watch(root, false, kFSEventStreamEventIdSinceNow, 0);
    await_ready(w, top); unwatch(w);
    CFUUIDBytes u; double start = now_ms(); bool has;
    while (!(has = history_uuid(root, &u)) && now_ms() - start < 5000) usleep(50000);
    struct statfs fs; must(statfs(root, &fs) == 0, "statfs");
    report("C.history.available", has ? "observed" : "unsupported", "\"history_uuid\":%s,\"waited_ms\":%.0f,\"hidden_mount\":%s",
           has ? "true" : "false", now_ms() - start, fs.f_flags & MNT_DONTBROWSE ? "true" : "false");
    close(tree); close(top);
}
void run_checkpoint(const char *root, const char *state, bool race) {
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    header h = {0}; work wk = {0}; inventory v = {0};
    volume_uuid(root, h.volume); h.has_history = history_uuid(root, &h.history);
    watcher *w = race ? watch(root, false, kFSEventStreamEventIdSinceNow, 0) : NULL;
    if (w) await_ready(w, top);
    h.before = FSEventsGetCurrentEventId();
    scan_into(root, "tree", &v, &wk); sort(&v);
    if (w) {                                                  // change places already scanned
        int d = openat(top, "tree/d15", O_RDONLY | O_DIRECTORY); must(d >= 0, "d15");
        char during[32]; snprintf(during, sizeof during, "during-%d", getpid());
        make_file(d, during, "new"); int fd = op_fd(d, "f02");
        must(fsetxattr(fd, TAG_XATTR, during, strlen(during), 0, 0) == 0, "tag"); close(fd);
        char seen[64]; snprintf(seen, sizeof seen, "tree/d15/%s", during);
        must(await_path(w, seen, 10000) && await_path(w, "tree/d15/f02", 10000), "race events");
        settle(w, 500, 5000); close(d); unwatch(w);
    }
    h.after = FSEventsGetCurrentEventId(); h.count = v.n;
    // Nothing on the file tells that it had a second name once, so carry that over from the previous checkpoint.
    header old; item was; FILE *f = fopen(state, "rb");
    if (f && fread(&old, sizeof old, 1, f) == 1 && !uuid_compare(old.volume, h.volume))
        while (fread(&was, sizeof was, 1, f) == 1) if (was.linked)
            for (size_t i = 0; i < v.n; i++) v.v[i].linked |= v.v[i].id == was.id;
    if (f) fclose(f);
    f = fopen(state, "wb");
    must(f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(v.v, sizeof *v.v, v.n, f) == v.n && fclose(f) == 0, state);
    free(v.v); close(top);
}
static void put_tag(int tree, const char *p, const char *t) { int fd = op_fd(tree, p); must(fsetxattr(fd, TAG_XATTR, t, strlen(t), 0, 0) == 0, p); close(fd); }
void run_mutate(const char *root, const char *g) {
    char p[PATH_MAX], n[64]; snprintf(p, sizeof p, "%s/tree", root);
    int t = open(p, O_RDONLY | O_DIRECTORY); must(t >= 0, p);
#define OK(x) must((x) == 0, #x)
    if (!strcmp(g, "none")) {
    } else if (!strcmp(g, "ordinary")) {
        int fd = op_fd(t, "d00/f00"); must(pwrite(fd, "longer than before", 18, 0) == 18, "write"); close(fd);
        make_file(t, "d00/new", "n"); OK(unlinkat(t, "d00/f01", 0)); put_tag(t, "d00/f02", "only-xattr");
        OK(fchmodat(t, "d00/f03", 0600, 0)); int s = open_dir(t, "d01/sub"); make_file(s, "in", "i"); close(s);
    } else if (!strcmp(g, "rename")) {
        OK(renameat(t, "d03/f05", t, "d03/renamed")); OK(renameat(t, "d03/f06", t, "d07/moved"));
        OK(renameat(t, "d02", t, "d02-renamed")); OK(renameat(t, "d03/f07", t, "d03/f08")); OK(renameat(t, "d03/f09", t, "d03/F09"));
    } else if (!strcmp(g, "parent")) {
        OK(renameat(t, "d04", t, "d04-old")); int s = open_dir(t, "d04"); make_file(s, "f00", "other object"); close(s);
        int d = open_dir(t, "d05");
        for (int i = 0; i < 50; i++) { snprintf(n, sizeof n, "f%02d", i); OK(unlinkat(d, n, 0)); }
        OK(unlinkat(d, "deep/leaf", 0)); OK(unlinkat(d, "deep", AT_REMOVEDIR)); close(d);
        OK(unlinkat(t, "d05", AT_REMOVEDIR)); make_file(t, "d05", "now a file");
    } else if (!strcmp(g, "hardlink")) {
        OK(linkat(t, "d06/f00", t, "d07/second", 0)); put_tag(t, "d09/alias", "through-alias"); OK(unlinkat(t, "d11/alias", 0));
    } else if (!strcmp(g, "burst")) {
        for (int i = 0; i < 5000; i++) { snprintf(n, sizeof n, "d12/burst%04d", i); make_file(t, n, ""); }
        for (int i = 0; i < 5000; i += 2) { snprintf(n, sizeof n, "d12/burst%04d", i); OK(unlinkat(t, n, 0)); }
    } else if (!strcmp(g, "former-link")) { OK(unlinkat(t, "d10/f00", 0));   // its alias went in "hardlink"
    } else if (!strcmp(g, "short-link")) { OK(linkat(t, "d18/f00", t, "d18/brief", 0)); OK(unlinkat(t, "d18/brief", 0)); OK(unlinkat(t, "d18/f00", 0));
    } else if (!strcmp(g, "remount")) { put_tag(t, "d16/f01", "before-detach"); make_file(t, "d16/before-detach", "");
    } else if (!strcmp(g, "reattached")) { put_tag(t, "d17/f01", "after-attach"); make_file(t, "d17/after-attach", "");
    } else if (!strcmp(g, "revoke")) OK(fchmodat(t, "d13", 0, 0));
    else if (!strcmp(g, "restore")) OK(fchmodat(t, "d13", 0755, 0));
    else if (!strcmp(g, "mmap")) {
        int fd = op_fd(t, "d14/f00"); char *m = mmap(NULL, 7, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        must(m != MAP_FAILED, "mmap"); m[0] = 'M'; munmap(m, 7); close(fd);
    } else must(false, "unknown mutation group");
    close(t);
}

void run_replay(const char *root, const char *state, const char *group, bool late) {
    static const char *const scopes[] = { "none", "path", "subtree", "full" };
    header h; inventory base = {0}, plain = {0}, fresh = {0};
    FILE *f = fopen(state, "rb"); must(f && fread(&h, sizeof h, 1, f) == 1, state);
    base.n = base.cap = h.count; base.v = malloc(h.count * sizeof *base.v);
    must(base.v && fread(base.v, sizeof *base.v, h.count, f) == h.count, state); fclose(f);
    double t0 = now_ms();
    uuid_t vol; CFUUIDBytes hist = {0}; volume_uuid(root, vol); bool has = history_uuid(root, &hist);
    rc_checkpoint cp = { true, !uuid_compare(vol, h.volume), has && h.has_history, has && !memcmp(&hist, &h.history, sizeof hist),
                         late ? h.after : h.before, FSEventsGetCurrentEventId() };
    rc_scope admit = rc_admit(&cp), widest = SCOPE_NONE; bool done = false; uint32_t flags = 0;
    size_t events = 0, live = 0, places = 0; work inc = {0}, all = {0}; double replay_ms = 0, recover_ms;
    inventory local = {0}; target *t = NULL; char first[220], ignored[220]; long naive = -1, path_local = -1; double caught_up_ms = 0;
    if (admit == SCOPE_NONE) {
        watcher *w = watch(root, true, cp.saved_cursor, 0);
        done = await_history(w, 20000); replay_ms = now_ms() - t0;
        int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
        double m = now_ms(); await_ready(w, top); caught_up_ms = now_ms() - m; close(top);
        pthread_mutex_lock(&w->lock);                        // no more events from here on
        events = w->n;
        for (size_t i = 0; i < w->n; i++) live += w->v[i].live && in_tree(w->v[i].path);
        for (size_t i = 0; i < w->n; i++)                    // the second name may have come and gone since the checkpoint
            if (w->v[i].flags & (kFSEventStreamEventFlagItemIsHardlink | kFSEventStreamEventFlagItemIsLastHardlink) && w->v[i].file_id)
                for (size_t k = 0; k < base.n; k++) base.v[k].linked |= base.v[k].id == w->v[i].file_id;
        places = targets_of(w, &t, &widest, &flags); widest = rc_finish(widest, done);
        pthread_mutex_unlock(&w->lock); unwatch(w);
    } else widest = SCOPE_FULL;
    if (admit == SCOPE_NONE) {                               // also kept for what a smaller scope would have given
        plain.v = malloc(base.n * sizeof *plain.v); local.v = malloc(base.n * sizeof *local.v); must(plain.v && local.v, "copy");
        plain.n = plain.cap = local.n = local.cap = base.n;
        memcpy(plain.v, base.v, base.n * sizeof *base.v); memcpy(local.v, base.v, base.n * sizeof *base.v);
    }
    double t1 = now_ms();
    if (widest == SCOPE_FULL) { base.n = 0; scan_into(root, "tree", &base, &inc); sort(&base); }
    else for (size_t i = 0; i < places; i++) refresh(root, &base, t[i].path, t[i].scope == SCOPE_SUBTREE, true, &inc);
    recover_ms = now_ms() - t1; double t2 = now_ms();
    scan_into(root, "tree", &fresh, &all); sort(&fresh); double scan_ms = now_ms() - t2;
    long diff = differences(&base, &fresh, first, sizeof first);
    inventory swept = {0};
    if (admit == SCOPE_NONE) { swept.v = malloc(base.n * sizeof *base.v); must(swept.v, "copy"); swept.n = swept.cap = base.n; memcpy(swept.v, base.v, base.n * sizeof *base.v); }
    if (plain.v) {
        work ignore = {0};
        for (size_t i = 0; i < places; i++) {
            refresh(root, &plain, t[i].path, t[i].scope == SCOPE_SUBTREE, false, &ignore);
            refresh(root, &local, t[i].path, t[i].scope == SCOPE_SUBTREE, true, &ignore);
        }
        naive = differences(&plain, &fresh, ignored, sizeof ignored);
        path_local = differences(&local, &fresh, ignored, sizeof ignored);
    }
    // Events plus a recheck of every entry that has, or had, another name.
    long with_recheck = -1, rechecked = 0; double recheck_ms = 0; work extra = {0};
    if (swept.v) {
        double s0 = now_ms();
        for (size_t i = 0; i < swept.n; i++) if (swept.v[i].linked) {
            char p[160]; memcpy(p, swept.v[i].path, sizeof p); rechecked++;
            size_t n = swept.n; refresh(root, &swept, p, false, true, &extra);
            if (swept.n == n) continue;
            char *slash = strrchr(p, '/');                   // a silent delete hides the folder's own change too
            if (slash) { *slash = 0; refresh(root, &swept, p, false, true, &extra); }
            i = (size_t)-1; rechecked = 0;                   // entries moved: start again
        }
        recheck_ms = now_ms() - s0;
        with_recheck = differences(&swept, &fresh, ignored, sizeof ignored);
    }
    bool replaced = !strcmp(group, "replaced"), soft = late || !strcmp(group, "mmap"), recheck = !strcmp(group, "former-link") || !strcmp(group, "short-link");
    const char *id = replaced ? "C.replay.volume-replaced" : late ? "C.replay.negative-late-cursor" : "C.replay.recover";
#define REPLAY "\"group\":\"%s\",\"history_uuid\":%s,\"admitted\":%s,\"history_done\":%s,\"events\":%zu,\"after_history_done\":%zu,\"drop_flags\":%u," \
    "\"places\":%zu,\"scope\":\"%s\",\"entries_read\":%ld,\"dirs_read\":%ld,\"replay_ms\":%.1f,\"reconcile_ms\":%.2f,\"full_entries\":%ld,\"full_dirs\":%ld," \
    "\"full_ms\":%.2f,\"differences\":%ld,\"first_difference\":\"%s\",\"differences_path_local\":%ld,\"differences_naive\":%ld,\"caught_up_ms\":%.1f," \
    "\"differences_with_recheck\":%ld,\"rechecked\":%ld,\"recheck_ms\":%.2f", \
    group, has ? "true" : "false", admit == SCOPE_NONE ? "true" : "false", done ? "true" : "false", events, live, flags, places, scopes[widest], \
    inc.entries, inc.dirs, replay_ms, recover_ms, all.entries, all.dirs, scan_ms, diff, first, path_local, naive, caught_up_ms, with_recheck, rechecked, recheck_ms
    if (!replaced && admit == SCOPE_FULL) report("C.replay.rescan-only", "unsupported", REPLAY);   // proves nothing about history
    else if (soft) report(id, "observed", REPLAY);
    else check((recheck ? with_recheck : diff) == 0 && (!replaced || admit == SCOPE_FULL), id, REPLAY);
    free(t); free(base.v); free(plain.v); free(local.v); free(swept.v); free(fresh.v);
}
