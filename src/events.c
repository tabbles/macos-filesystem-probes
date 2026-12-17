// C. FSEvents: the stream, and what it reports live.
#include "stream.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// --- Stream ---------------------------------------------------------------
static void on_events(ConstFSEventStreamRef s, void *info, size_t n, void *paths,
                      const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)s;
    watcher *w = info;
    pthread_mutex_lock(&w->lock);
    for (size_t i = 0; i < n; i++) {
        if (flags[i] & kFSEventStreamEventFlagHistoryDone) { w->history_done = true; w->done_at = w->n; continue; }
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
watcher *watch(const char *path, bool device, uint64_t since, uint32_t extra) {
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
void unwatch(watcher *w) {
    FSEventStreamStop(w->stream); FSEventStreamInvalidate(w->stream); FSEventStreamRelease(w->stream);
    dispatch_sync(w->queue, ^{});
    dispatch_release(w->queue); free(w->v); free(w);
}
void nap(watcher *w, double ms) {                            // lock held
    struct timespec rel = { 0, (long)(ms * 1e6) };
    pthread_cond_timedwait_relative_np(&w->wake, &w->lock, &rel);
}
bool await_history(watcher *w, double ms) {
    double end = now_ms() + ms;
    pthread_mutex_lock(&w->lock);
    while (!w->history_done && now_ms() < end) nap(w, 50);
    bool ok = w->history_done;
    pthread_mutex_unlock(&w->lock);
    return ok;
}
bool await_path(watcher *w, size_t from, const char *path, double ms) {
    bool seen = false; size_t at = from;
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
bool settle(watcher *w, double quiet, double ms) {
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
void await_ready(watcher *w, int top) {
    static int made; char name[64];
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "ready-%d-%d", getpid(), made++);
        make_file(top, name, "");
        if (await_path(w, 0, name, 1000)) return;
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
        await_path(files, 0, "never", 2000); settle(files, 300, 5000); settle(dirs, 300, 5000);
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
