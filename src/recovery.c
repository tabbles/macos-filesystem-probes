// C. Checkpoint, changes while stopped, replay, and the full scan that has to work without any history.
#include "inventory.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/xattr.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static int op_fd(int d, const char *n) { int fd = openat(d, n, O_RDWR); must(fd >= 0, n); return fd; }
void put_tag(int dir, const char *p, const char *t) { int fd = op_fd(dir, p); must(fsetxattr(fd, TAG_XATTR, t, strlen(t), 0, 0) == 0, p); close(fd); }

// --- Checkpoint -----------------------------------------------------------
typedef struct { uuid_t volume; id_support support; bool has_history; CFUUIDBytes history; uint64_t before, after, rows, linked; } header;
bool history_uuid(const char *root, CFUUIDBytes *out) {
    struct stat st; must(stat(root, &st) == 0, root);
    CFUUIDRef u = FSEventsCopyUUIDForDevice(st.st_dev);
    if (!u) return false;
    *out = CFUUIDGetUUIDBytes(u); CFRelease(u);
    return true;
}
static void save(const char *state, header h, const inventory *v) {
    memcpy(h.volume, v->linked.volume, sizeof h.volume); h.support = v->linked.support; h.rows = v->n; h.linked = v->linked.n;
    FILE *f = fopen(state, "wb");
    must(f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(v->v, sizeof *v->v, v->n, f) == v->n &&
         fwrite(v->linked.ids, sizeof *v->linked.ids, v->linked.n, f) == v->linked.n && fclose(f) == 0, state);
}
// The history comes back bound to the volume it was saved for, whatever is mounted now.
static bool load(const char *state, header *h, inventory *v) {
    FILE *f = fopen(state, "rb");
    if (!f) return false;
    must(fread(h, sizeof *h, 1, f) == 1, state);
    *v = (inventory){ .v = malloc((h->rows + 1) * sizeof *v->v), .n = h->rows, .cap = h->rows + 1 };
    uint64_t *ids = malloc((h->linked + 1) * sizeof *ids);
    must(v->v && ids && fread(v->v, sizeof *v->v, h->rows, f) == h->rows && fread(ids, sizeof *ids, h->linked, f) == h->linked, state);
    fclose(f);
    v->linked = (link_history){ .support = h->support, .ids = ids, .n = h->linked, .cap = h->linked + 1 };
    memcpy(v->linked.volume, h->volume, sizeof h->volume);
    return true;
}
void save_inventory(const char *state, const inventory *v) { save(state, (header){0}, v); }
bool load_inventory(const char *state, inventory *v) { header h; return load(state, &h, v); }

void run_fixture(const char *root) {
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    int tree = open_dir(top, "tree"); char n[32];
    for (int d = 0; d < 20; d++) {
        snprintf(n, sizeof n, "d%02d", d); int dir = open_dir(tree, n);
        for (int f = 0; f < 50; f++) {
            snprintf(n, sizeof n, "f%02d", f); make_file(dir, n, "fixture");
            if (f % 10 == 0) { put_tag(dir, n, "seed"); }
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
    header h = {0}, old; work wk = {0}; inventory v, was;
    inventory_open(&v, root); h.has_history = history_uuid(root, &h.history);
    watcher *w = race ? watch(root, false, kFSEventStreamEventIdSinceNow, 0) : NULL;
    if (w) await_ready(w, top);
    h.before = FSEventsGetCurrentEventId();
    scan_into(root, "tree", &v, &wk); sort(&v);
    if (w) {                                                  // change places already scanned
        int d = openat(top, "tree/d15", O_RDONLY | O_DIRECTORY); must(d >= 0, "d15");
        char during[32]; snprintf(during, sizeof during, "during-%d", getpid());
        make_file(d, during, "new"); put_tag(d, "f02", during);
        char seen[64]; snprintf(seen, sizeof seen, "tree/d15/%s", during);
        must(await_path(w, 0, seen, 10000) && await_path(w, 0, "tree/d15/f02", 10000), "race events");
        settle(w, 500, 5000); close(d); unwatch(w);
    }
    h.after = FSEventsGetCurrentEventId();
    // Nothing on a file tells that it had a second name once, so carry that over from the previous checkpoint.
    if (load(state, &old, &was)) { lh_restore(&v.linked, &was.linked); inventory_free(&was); }
    save(state, h, &v); inventory_free(&v); close(top);
}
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

// Changes made by another thread while the index scans or replays.
static void *change(void *arg) {
    static const char *const dirs[] = { "d00", "d07", "d14", "d17", "d19" };
    static int serial;                                       // names stay unique over all rounds of one process
    changer *c = arg; int t = openat(c->top, "tree", O_RDONLY | O_DIRECTORY); must(t >= 0, "tree");
    for (int i = 0; i < 40; i++) {
        char a[64], b[64]; int k = serial++; c->made++;
        snprintf(a, sizeof a, "%s/live-%d-%d", dirs[i % 5], getpid(), k); snprintf(b, sizeof b, "%s/moved-%d-%d", dirs[(i + 2) % 5], getpid(), k);
        make_file(t, a, "live");
        if (i % 4 == 1) put_tag(t, a, "during");
        if (i % 4 == 2) OK(renameat(t, a, t, b));
        if (i % 4 == 3) OK(unlinkat(t, a, 0));
        if (i % 8 == 5) put_tag(t, "d17/f10", a);
        usleep(1000);
    }
    close(t);
    return NULL;
}
void change_start(changer *c, int top) { c->top = top; must(pthread_create(&c->thread, NULL, change, c) == 0, "thread"); }
void change_join(changer *c) { must(pthread_join(c->thread, NULL) == 0, "join"); }

static uint64_t device_event_id(const char *root) {
    struct stat st; must(stat(root, &st) == 0, root);
    return FSEventsGetLastEventIdForDeviceBeforeTime(st.st_dev, CFAbsoluteTimeGetCurrent());
}
static uint64_t last_tree_id(const event *e, size_t n) {
    uint64_t id = 0;
    for (size_t i = 0; i < n; i++) if (in_tree(e[i].path) && e[i].id > id) id = e[i].id;
    return id;
}
size_t tree_events(const event *e, size_t from, size_t to) {
    size_t n = 0;
    for (size_t i = from; i < to; i++) n += in_tree(e[i].path);
    return n;
}
#define YES(x) ((x) ? "true" : "false")
void run_replay(const char *root, const char *state, const char *group, const char *mode) {
    static const char *const scopes[] = { "none", "path", "subtree", "full", "stream" };
    bool late = !strcmp(mode, "late"), during = !strcmp(mode, "during"), timeout = !strcmp(mode, "injected-timeout");
    bool hidden = !strcmp(mode, "injected-no-history"), replaced = !strcmp(group, "replaced"), injected = hidden || timeout;
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    header h; inventory saved; must(load(state, &h, &saved), state);
    double t0 = now_ms();
    uuid_t vol; CFUUIDBytes hist = {0}; volume_uuid(root, vol); bool has = history_uuid(root, &hist) && !hidden;
    rc_checkpoint cp = { true, !uuid_compare(vol, h.volume), has && h.has_history, has && !memcmp(&hist, &h.history, sizeof hist),
                         late ? h.after : h.before, FSEventsGetCurrentEventId() };
    const char *why = rc_refusal(&cp);

    // Where a catch-up could stop reading: at HistoryDone, after a flush, after half a second of
    // silence, and once a marker file made last of all has been reported. Only the last writes.
    enum { DONE, FLUSH, QUIET, MARKER, CUTS };
    event *e = NULL; size_t cut[CUTS] = {0}; double at_ms[CUTS] = {0}; uint64_t latest = 0, target_id = 0, system_id = 0; changer c = {0};
    if (!why) {
        watcher *w = watch(root, true, cp.saved_cursor, 0);
        if (during) { change_start(&c, top); change_join(&c); }
        bool done = await_history(w, timeout ? 0 : 20000) && !timeout; at_ms[DONE] = now_ms() - t0;
        if (rc_finish(SCOPE_NONE, done) != SCOPE_NONE) why = "history-timeout";
        else {
            FSEventStreamFlushSync(w->stream); at_ms[FLUSH] = now_ms() - t0;
            latest = FSEventStreamGetLatestEventId(w->stream); target_id = device_event_id(root); system_id = FSEventsGetCurrentEventId();
            pthread_mutex_lock(&w->lock); cut[DONE] = w->done_at; cut[FLUSH] = w->n; pthread_mutex_unlock(&w->lock);
            settle(w, 500, 10000); at_ms[QUIET] = now_ms() - t0;
            pthread_mutex_lock(&w->lock); cut[QUIET] = w->n; pthread_mutex_unlock(&w->lock);
            double m = now_ms(); await_ready(w, top); at_ms[MARKER] = at_ms[FLUSH] + now_ms() - m;
            pthread_mutex_lock(&w->lock); cut[MARKER] = w->n;
            e = malloc((w->n + 1) * sizeof *e); must(e != NULL, "events"); memcpy(e, w->v, w->n * sizeof *e);
            pthread_mutex_unlock(&w->lock);
        }
        unwatch(w);
    }
    inventory base; work inc = {0}, all = {0}, ignore = {0}; char first[220], ignored[220];
    target *t = NULL; size_t places = 0; rc_scope widest = SCOPE_STREAM; uint32_t flags = 0;
    if (cp.volume_uuid_same) inventory_copy(&base, &saved); else inventory_open(&base, root);   // another volume: nothing is carried over
    if (!why) { remember_events(&base, e, cut[MARKER]); places = targets_of(e, cut[MARKER], &t, &widest, &flags); }
    double t1 = now_ms(); reconcile(root, &base, t, places, widest, &inc); double recover_ms = now_ms() - t1;
    inventory scanned, fresh; inventory_open(&scanned, root); inventory_open(&fresh, root);
    double t2 = now_ms(); scan_into(root, "tree", &scanned, &all); sort(&scanned); double scan_ms = now_ms() - t2;
    oracle(root, "tree", &fresh);
    long diff = differences(&base, &fresh, first, sizeof first);

    // Whether history was usable is one question. Whether the index is right is another, and always asserted.
    if (why) report("C.replay.history", "unsupported", "\"group\":\"%s\",\"reason\":\"%s\",\"injected\":%s,\"missing\":\"history\"", group, why, YES(injected));
#define SCAN "\"group\":\"%s\",\"reason\":\"%s\",\"injected\":%s,\"rows\":%zu,\"entries_read\":%ld,\"dirs_read\":%ld,\"xattr_reads\":%ld,\"ms\":%.2f," \
        "\"differences\":%ld,\"first_difference\":\"%s\"", group, why ? why : "history-used", YES(injected), fresh.n, \
        why ? inc.entries : all.entries, why ? inc.dirs : all.dirs, why ? inc.xattrs : all.xattrs, why ? recover_ms : scan_ms
    if (why) check(diff == 0 && fresh.n > 0, "C.fallback.full-scan", SCAN, diff, first);
    else { long full = differences(&scanned, &fresh, ignored, sizeof ignored); check(full == 0 && fresh.n > 0, "C.scan.parity", SCAN, full, ignored); }
    if (replaced) check(why && !strcmp(why, "other-volume") && diff == 0 && !lh_restore(&base.linked, &saved.linked), "C.replay.volume-replaced",
                        "\"reason\":\"%s\",\"differences\":%ld,\"link_history_refused\":true", why ? why : "", diff);
    if (!why) {
        inventory plain, swept; inventory_copy(&plain, &saved); inventory_copy(&swept, &base);
        for (size_t i = 0; i < places; i++) refresh(root, &plain, t[i].path, t[i].scope == SCOPE_SUBTREE, false, &ignore);
        long naive = differences(&plain, &fresh, ignored, sizeof ignored);
        work extra = {0}; double s0 = now_ms();               // events, plus every entry that has, or had, another name
        long rechecked = recheck(root, &swept, &extra); double recheck_ms = now_ms() - s0;
        long with_recheck = differences(&swept, &fresh, ignored, sizeof ignored);
        bool soft = late || !strcmp(group, "mmap"), needs = !strcmp(group, "former-link") || !strcmp(group, "short-link");
#define REPLAY "\"group\":\"%s\",\"events\":%zu,\"after_history_done\":%zu,\"drop_flags\":%u,\"places\":%zu,\"scope\":\"%s\"," \
        "\"entries_read\":%ld,\"dirs_read\":%ld,\"xattr_reads\":%ld,\"replay_ms\":%.1f,\"caught_up_ms\":%.1f,\"reconcile_ms\":%.2f," \
        "\"full_entries\":%ld,\"full_dirs\":%ld,\"full_xattr_reads\":%ld,\"full_ms\":%.2f,\"differences\":%ld,\"first_difference\":\"%s\"," \
        "\"differences_naive\":%ld,\"differences_with_recheck\":%ld,\"rechecked\":%ld,\"recheck_ms\":%.2f", \
        group, cut[MARKER], tree_events(e, cut[DONE], cut[MARKER]), flags, places, scopes[widest], inc.entries, inc.dirs, inc.xattrs, at_ms[DONE], \
        at_ms[MARKER], recover_ms, all.entries, all.dirs, all.xattrs, scan_ms, diff, first, naive, with_recheck, rechecked, recheck_ms
        const char *id = late ? "C.replay.negative-late-cursor" : "C.replay.recover";
        if (soft) report(id, "observed", REPLAY);
        else check((needs ? with_recheck : diff) == 0, id, REPLAY);
        if (!late) {
            long d[CUTS];
            for (int k = 0; k < CUTS; k++) {
                inventory v; inventory_copy(&v, &saved); step(root, &v, e, cut[k], &ignore);
                d[k] = differences(&v, &fresh, ignored, sizeof ignored); inventory_free(&v);
            }
            report("C.catchup.replay", "observed", "\"group\":\"%s\",\"changes_during_replay\":%s,\"tree_events\":[%zu,%zu,%zu,%zu],\"differences\":[%ld,%ld,%ld,%ld],"
                   "\"ms\":[%.1f,%.1f,%.1f,%.1f],\"cuts\":[\"history-done\",\"flush\",\"quiet\",\"marker\"],\"stream_behind_device_id\":%s,\"stream_behind_system_id\":%s,"
                   "\"device_id_behind_last_tree_event\":%s", group, YES(during), tree_events(e, 0, cut[DONE]), tree_events(e, 0, cut[FLUSH]), tree_events(e, 0, cut[QUIET]),
                   tree_events(e, 0, cut[MARKER]), d[0], d[1], d[2], d[3], at_ms[0], at_ms[1], at_ms[2], at_ms[3], YES(latest < target_id), YES(latest < system_id),
                   YES(target_id < last_tree_id(e, cut[MARKER])));
        }
        inventory_free(&plain); inventory_free(&swept);
    }
    free(t); free(e); inventory_free(&saved); inventory_free(&base); inventory_free(&scanned); inventory_free(&fresh); close(top);
}

// The comparison above is worth something only if it fails for a wrong index. Each case here hands
// it one, and passes because the comparison did not.
void run_fallback_control(const char *root) {
    static const char *const kinds[] = { "missing-row", "other-name", "other-file-id", "high-bits-of-file-id", "other-tag", "lost-tag", "other-mtime", "nothing-scanned" };
    inventory good, fresh; work w = {0}; char first[220];
    inventory_open(&good, root); inventory_open(&fresh, root);
    scan_into(root, "tree", &good, &w); sort(&good); oracle(root, "tree", &fresh);
    check(good.n > 100 && differences(&good, &fresh, first, sizeof first) == 0, "C.fallback.control-baseline", "\"rows\":%zu", good.n);
    for (size_t k = 0; k < sizeof kinds / sizeof *kinds; k++) {
        inventory bad; inventory_copy(&bad, &good); size_t at = 0;
        while (at < bad.n && bad.v[at].tag < 2) at++;
        must(at < bad.n, "a tagged file");
        item *x = &bad.v[at];
        switch (k) {
        case 0: memmove(x, x + 1, (bad.n - at - 1) * sizeof *x); bad.n--; break;
        case 1: snprintf(bad.v[bad.n - 1].path, sizeof x->path, "%s-extra", good.v[good.n - 1].path); break;
        case 2: x->id++; break;
        case 3: x->id += 1ULL << 48; break;
        case 4: x->tag ^= 2; break;
        case 5: x->tag = 0; break;
        case 6: x->mtime.tv_nsec ^= 1; break;
        default: bad.n = 0;
        }
        long d = differences(&bad, &fresh, first, sizeof first);
        check(d > 0, "C.fallback.negative-control", "\"wrong_index\":\"%s\",\"comparison_failed\":%s,\"differences\":%ld,\"first_difference\":\"%s\",\"expected_to_fail\":true", kinds[k], YES(d > 0), d, first);
        inventory_free(&bad);
    }
    inventory_free(&good); inventory_free(&fresh);
}
