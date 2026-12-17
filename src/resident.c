// C. One running index, batch after batch: second names that went away, names nobody saw, and
// catching up without writing a marker file.
#include "inventory.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define YES(x) ((x) ? "true" : "false")

static size_t count(watcher *w) { pthread_mutex_lock(&w->lock); size_t n = w->n; pthread_mutex_unlock(&w->lock); return n; }
// Applies the events from `from` on and returns the next position. The callback waits meanwhile.
static size_t apply(const char *root, inventory *v, watcher *w, size_t from, work *did) {
    pthread_mutex_lock(&w->lock);
    size_t n = w->n - from; event *e = malloc((n + 1) * sizeof *e);
    must(e != NULL, "events"); memcpy(e, w->v + from, n * sizeof *e);
    pthread_mutex_unlock(&w->lock);
    step(root, v, e, n, did); free(e);
    return from + n;
}
static long judge(const char *root, const char *tree, const inventory *v, char *first, size_t cap) {
    inventory fresh; inventory_open(&fresh, root); oracle(root, tree, &fresh);
    long d = differences(v, &fresh, first, cap);
    must(fresh.n > 0, "oracle saw nothing"); inventory_free(&fresh);
    return d;
}
static void scan(const char *root, const char *tree, inventory *v) {
    work w = {0}; inventory_open(v, root); scan_into(root, tree, v, &w); sort(v);
}
static event injected(const char *path, uint32_t flags) {
    event e = { .flags = flags }; snprintf(e.path, sizeof e.path, "%s", path);
    return e;
}

// --- A second name that went away -------------------------------------------
enum { PLAIN, WITHHELD, SUBTREE, FULL, RESTORED, WAYS };
static void two_batches(const char *root, const char *state, int top, watcher *w, int way, int first, bool renamed) {
    static const char *const ways[] = { "events-as-delivered", "last-event-withheld", "subtree-rescan", "full-rescan", "checkpoint-restored" };
    static const char *const ids[] = { "C.former.consecutive-batches", "C.former.withheld", "C.former.after-subtree-rescan",
                                       "C.former.after-full-rescan", "C.former.after-restore" };
    char dir[64], gone[96], kept[96], moved[96], text[220] = "", t1[220], t2[220], t3[220]; work did = {0};
    snprintf(dir, sizeof dir, "tree/former-%d-%d-%d", way, first, renamed);
    snprintf(gone, sizeof gone, "%s/%s", dir, first ? "b" : "a"); snprintf(kept, sizeof kept, "%s/%s", dir, first ? "a" : "b");
    snprintf(moved, sizeof moved, "%s/z", dir);
    int d = open_dir(top, dir); make_file(d, "a", "x"); must(linkat(d, "a", d, "b", 0) == 0, "link"); close(d);
    settle(w, 300, 5000);
    inventory v; scan(root, "tree", &v);                     // the only full scan this inventory gets, unless `way` asks for one
    uint64_t id = find(&v, kept)->id; object_id o = object_in(&v, id);
    bool known = lh_has(&v.linked, &o);
    size_t at = count(w);

    must(unlinkat(top, gone, 0) == 0, "unlink one name");
    bool one = await_path(w, at, gone, 5000); settle(w, 300, 5000);
    at = apply(root, &v, w, at, &did);
    long d1 = judge(root, "tree", &v, t1, sizeof t1);
    if (renamed) {                                           // the name that is left changes as well
        must(renameat(top, kept, top, moved) == 0, "rename"); await_path(w, at, moved, 5000); settle(w, 300, 5000);
        at = apply(root, &v, w, at, &did); memcpy(kept, moved, sizeof kept);
        d1 += judge(root, "tree", &v, t1, sizeof t1);
    }
    item *row = find(&v, kept);
    bool eligible = row && row->id == id && row->links == 1 && lh_has(&v.linked, &o);

    if (way == SUBTREE || way == FULL) {
        event e = injected(dir, way == FULL ? EV_USER_DROPPED : EV_MUST_SCAN); step(root, &v, &e, 1, &did);
    } else if (way == RESTORED) {                            // written, dropped, read back into a new index
        save_inventory(state, &v); inventory_free(&v); inventory saved;
        must(load_inventory(state, &saved), state); inventory_open(&v, root);
        bool taken = lh_restore(&v.linked, &saved.linked); link_history mine = v.linked;
        v = saved; lh_free(&v.linked); v.linked = mine; must(taken, "restore on the same volume");
    }
    bool still = lh_has(&v.linked, &o);
    inventory forgot; inventory_copy(&forgot, &v); forgot.linked.n = 0;   // control: the memory is lost

    must(unlinkat(top, kept, 0) == 0, "unlink last name");
    bool reported = await_path(w, at, kept, 2000); settle(w, 300, 5000);
    size_t later = count(w);
    if (way == PLAIN) apply(root, &v, w, at, &did); else step(root, &v, NULL, 0, &did);
    step(root, &forgot, NULL, 0, &did);
    long d2 = judge(root, "tree", &v, t2, sizeof t2), without = judge(root, "tree", &forgot, text, sizeof text);
    bool remembered_gone = lh_has(&v.linked, &o);
#define BATCHES "\"way\":\"%s\",\"removed_first\":\"%s\",\"survivor_renamed\":%s,\"withheld\":%s,\"first_removal_reported\":%s,\"last_removal_reported\":%s," \
    "\"known_at_baseline\":%s,\"eligible_after_first_batch\":%s,\"eligible_before_second_batch\":%s,\"differences_first_batch\":%ld,\"differences_second_batch\":%ld," \
    "\"first_difference\":\"%s%s\",\"differences_without_memory\":%ld,\"forgotten_once_gone\":%s", ways[way], first ? "second-name" : "original-name", \
    YES(renamed), YES(way != PLAIN), YES(one), YES(reported), YES(known), YES(eligible), YES(still), d1, d2, t1, t2, without, YES(!remembered_gone)
    check(known && eligible && still && !d1 && !d2 && without > 0 && !remembered_gone, ids[way], BATCHES);

    // Another object at the same path must not inherit the history.
    int back = openat(top, kept, O_CREAT | O_EXCL | O_WRONLY, 0644); must(back >= 0, "replacement"); close(back);
    bool seen = await_path(w, later, kept, 5000); settle(w, 300, 5000);
    apply(root, &v, w, at, &did); row = find(&v, kept);
    object_id other = object_in(&v, row ? row->id : 0);
    long d3 = judge(root, "tree", &v, t3, sizeof t3);
    check(seen && row && row->id != id && !lh_has(&v.linked, &other) && !d3, "C.former.replacement-same-path",
          "\"way\":\"%s\",\"new_id\":%s,\"inherits_history\":%s,\"differences\":%ld", ways[way], YES(row && row->id != id), YES(lh_has(&v.linked, &other)), d3);
    inventory_free(&v); inventory_free(&forgot);
}
static void scopes(const char *root, const char *state, int top, watcher *w) {
    inventory v, saved; scan(root, "tree", &v);
    object_id o = object_in(&v, 77); must(lh_add(&v.linked, &o), "history");
    save_inventory(state, &v); must(load_inventory(state, &saved), state);
    inventory here; inventory_open(&here, root);
    bool same = lh_restore(&here.linked, &saved.linked) && lh_has(&here.linked, &o); lh_free(&here.linked);
    saved.linked.volume[15] ^= 1;                            // saved on another volume
    inventory_open(&here, root); bool other = lh_restore(&here.linked, &saved.linked) || here.linked.n; lh_free(&here.linked);
    saved.linked.volume[15] ^= 1; inventory_open(&here, root); here.linked.support = ID_UNCERTAIN;
    bool unsure = lh_restore(&here.linked, &saved.linked) || here.linked.n; lh_free(&here.linked);
    check(same && !other && !unsure, "C.former.restore-scope", "\"injected\":true,\"same_volume_taken\":%s,\"other_volume_taken\":%s,\"unqualified_taken\":%s",
          YES(same), YES(other), YES(unsure));
    inventory_free(&saved); inventory_free(&v);

    // Dropped events: the change is in d19, the event names a folder far away from it.
    static const struct { uint32_t flags; const char *name; } drops[] = {
        { EV_MUST_SCAN, "MustScanSubDirs" }, { EV_USER_DROPPED, "UserDropped" }, { EV_KERNEL_DROPPED, "KernelDropped" },
        { EV_USER_DROPPED | EV_MUST_SCAN, "UserDropped+MustScanSubDirs" }, { EV_KERNEL_DROPPED | EV_MUST_SCAN, "KernelDropped+MustScanSubDirs" },
    };
    inventory before; scan(root, "tree", &before); char name[64], first[220];
    snprintf(name, sizeof name, "tree/d19/unseen-%d", getpid()); make_file(top, name, "x");
    for (size_t i = 0; i < sizeof drops / sizeof *drops; i++) {
        work did = {0}; event e = injected("tree/d00", drops[i].flags);
        inventory_copy(&v, &before); step(root, &v, &e, 1, &did); long d = judge(root, "tree", &v, first, sizeof first);
        bool wide = i > 0;                                   // plain coalescing stays local, so it must miss d19
        check(wide ? d == 0 : d > 0 && did.dirs <= 10, "C.recovery.dropped-scope", "\"injected\":true,\"flags\":\"%s\",\"event_path\":\"nested\",\"dirs_read\":%ld,\"differences\":%ld,\"expected\":\"%s\"",
              drops[i].name, did.dirs, d, wide ? "whole stream rescanned" : "only the named folder rescanned");
        inventory_free(&v);
    }
    inventory_free(&before); settle(w, 300, 5000);
}
void run_resident(const char *root, const char *state) {
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    watcher *w = watch(root, false, kFSEventStreamEventIdSinceNow, 0);
    await_ready(w, top);
    for (int way = 0; way < WAYS; way++) for (int first = 0; first < 2; first++) for (int renamed = 0; renamed < 2; renamed++)
        two_batches(root, state, top, w, way, first, renamed);
    scopes(root, state, top, w);
    unwatch(w); close(top);
}

// --- A second name nobody saw -----------------------------------------------
typedef struct { char name[256]; uint64_t id; bool known; } listed;
static int by_name(const void *a, const void *b) { return strcmp(((const listed *)a)->name, ((const listed *)b)->name); }
enum { FOLDER_TIMES, NAMES, METADATA };
// Looks at one folder: at its own times only, at the names and IDs it lists, or at each entry's metadata.
// Attributes are read only for entries that turn out to be new or different.
static void sweep_folder(const char *root, inventory *v, const char *path, int how, work *w) {
    item now, *row = find(v, path); char p[PATH_MAX];
    if (!fill(root, path, &now, false, w)) { drop(v, path, true); return; }
    bool same = row->id == now.id && row->mode == now.mode && row->blind == now.blind &&
                !memcmp(&row->mtime, &now.mtime, sizeof now.mtime) && !memcmp(&row->ctime, &now.ctime, sizeof now.ctime);
    *row = now;
    if (!S_ISDIR(now.mode) || now.blind) { drop(v, path, false); return; }
    if (how == FOLDER_TIMES && same) return;
    full_path(p, root, path); DIR *d = opendir(p); if (!d) return;
    w->dirs++;
    listed *l = NULL; size_t n = 0, cap = 0, len = strlen(path);
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 128; l = realloc(l, cap * sizeof *l); must(l != NULL, "listing"); }
        l[n] = (listed){ .id = e->d_ino }; snprintf(l[n++].name, sizeof l->name, "%s", e->d_name);
    }
    closedir(d);
    if (n) qsort(l, n, sizeof *l, by_name);
    char (*places)[160] = NULL; size_t m = 0, room = 0; char from[170]; snprintf(from, sizeof from, "%s/", path);
#define LOOK(q) do { if (m == room) { room = room ? room * 2 : 16; places = realloc(places, room * sizeof *places); must(places != NULL, "places"); } snprintf(places[m++], sizeof *places, "%s", q); } while (0)
    for (size_t i = lower_bound(v, from); i < v->n && !strncmp(v->v[i].path, from, len + 1); i++) {
        const char *name = v->v[i].path + len + 1; if (strchr(name, '/')) continue;
        listed key; snprintf(key.name, sizeof key.name, "%s", name);
        listed *hit = n ? bsearch(&key, l, n, sizeof *l, by_name) : NULL; item it;
        if (hit) hit->known = true;
        bool ok = hit && hit->id == v->v[i].id;
        if (ok && how == METADATA && !S_ISDIR(v->v[i].mode))
            ok = fill(root, v->v[i].path, &it, false, w) && it.size == v->v[i].size && it.mode == v->v[i].mode && it.links == v->v[i].links &&
                 !memcmp(&it.mtime, &v->v[i].mtime, sizeof it.mtime) && !memcmp(&it.ctime, &v->v[i].ctime, sizeof it.ctime);
        if (!ok) LOOK(v->v[i].path);
    }
    for (size_t i = 0; i < n; i++) if (!l[i].known) { char q[600]; snprintf(q, sizeof q, "%s/%s", path, l[i].name); must(strlen(q) < sizeof *places, "path length"); LOOK(q); }
    for (size_t i = 0; i < m; i++) refresh(root, v, places[i], false, false, w);
    free(places); free(l);
}
// Visits at most `limit` known folders after `cursor`, in path order. False at the end of a round.
static bool sweep(const char *root, inventory *v, int how, long limit, char cursor[160], work *w) {
    for (long seen = 0; seen < limit; seen++) {
        size_t i = lower_bound(v, cursor);
        while (i < v->n && (!strcmp(v->v[i].path, cursor) || !S_ISDIR(v->v[i].mode))) i++;
        if (i == v->n) { cursor[0] = 0; return false; }
        memcpy(cursor, v->v[i].path, 160); sweep_folder(root, v, cursor, how, w);
    }
    return true;
}
static long folders(const inventory *v) { long n = 0; for (size_t i = 0; i < v->n; i++) n += S_ISDIR(v->v[i].mode); return n; }

void run_unseen(const char *root, const char *tree, int repeats) {
    static const char *const ways[] = { "known-links", "folder-times", "names", "metadata", "full-scan" };
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    char a[96], deep[120], path[160], tagged[160], text[220], first[220];
    snprintf(a, sizeof a, "%s/unseen-%d", tree, getpid()); snprintf(deep, sizeof deep, "%s/below", a);
    close(open_dir(top, a)); int d = open_dir(top, deep);
    snprintf(path, sizeof path, "%s/lost", deep); snprintf(tagged, sizeof tagged, "%s/tagged", deep);
    make_file(d, "lost", "x"); make_file(d, "tagged", "x"); put_tag(d, "tagged", "old");
    must(linkat(d, "lost", d, "second", 0) == 0 && unlinkat(d, "second", 0) == 0, "second name comes and goes");

    inventory base, fresh; scan(root, tree, &base);          // the index sees the file for the first time here
    object_id o = object_in(&base, find(&base, path)->id);
    bool blank = find(&base, path)->links == 1 && !lh_has(&base.linked, &o);
    watcher *w = watch(root, false, kFSEventStreamEventIdSinceNow, 0); await_ready(w, top); size_t at = count(w);
    must(unlinkat(d, "lost", 0) == 0, "unlink last name");
    bool reported = await_path(w, at, path, 3000); settle(w, 300, 5000); unwatch(w);
    report("C.unseen.native-event", "observed", "\"tree\":\"%s\",\"links_at_baseline\":1,\"history_at_baseline\":%s,\"last_removal_reported\":%s", tree, YES(!blank), YES(reported));
    put_tag(d, "tagged", "new");                             // and a tag whose event is withheld below
    inventory_open(&fresh, root); oracle(root, tree, &fresh);

    for (int r = 0; r < repeats; r++) for (int k = 0; k < 5; k++) {
        int how = (k + r) % 5; inventory v; work did = {0}; char cursor[160] = "";
        if (how < 4) inventory_copy(&v, &base); else inventory_open(&v, root);
        double t = now_ms();
        if (how == 0) recheck(root, &v, &did);
        else if (how < 4) while (sweep(root, &v, how - 1, 1000, cursor, &did)) {}
        else { scan_into(root, tree, &v, &did); sort(&v); }
        t = now_ms() - t;
        long diff = differences(&v, &fresh, first, sizeof first);
        item *parent = find(&v, deep), *want = find(&fresh, deep), *tag = find(&v, tagged), *new_tag = find(&fresh, tagged);
        bool gone = !find(&v, path), folder = parent && !memcmp(&parent->ctime, &want->ctime, sizeof want->ctime) && parent->links == want->links && parent->size == want->size;
        bool tag_ok = tag && tag->tag == new_tag->tag;
        bool expected = how == 0 ? !gone && !tag_ok : how < 3 ? gone && folder && !tag_ok && diff == 1 : gone && folder && tag_ok && diff == 0;
        check(blank && expected, "C.unseen.sweep", "\"tree\":\"%s\",\"notification\":\"withheld\",\"way\":\"%s\",\"repeat\":%d,\"rows\":%zu,\"folders\":%ld,\"stale_row_removed\":%s,\"parent_right\":%s,"
              "\"tag_right\":%s,\"differences\":%ld,\"entries_read\":%ld,\"dirs_read\":%ld,\"xattr_reads\":%ld,\"ms\":%.3f",
              tree, ways[how], r, base.n, folders(&base), YES(gone), YES(folder), YES(tag_ok), diff, did.entries, did.dirs, did.xattrs, t);
        inventory_free(&v);
    }
    // Bounded: a fixed number of folders per turn. The row can stay for at most one whole round.
    inventory v; inventory_copy(&v, &base); work did = {0}; char cursor[160] = ""; long known = folders(&v), limit = known / 8 + 1, turns = 0, until = 0, most = 0; bool more = true;
    while (more) {
        work one = {0}; more = sweep(root, &v, METADATA, limit, cursor, &one); turns++;
        if (one.dirs > most) most = one.dirs;
        if (!until && !find(&v, path)) until = turns;
        did.entries += one.entries; did.dirs += one.dirs; did.xattrs += one.xattrs;
    }
    long diff = differences(&v, &fresh, first, sizeof first);
    check(until > 0 && most <= limit && diff == 0, "C.unseen.bounded-sweep", "\"tree\":\"%s\",\"folders\":%ld,\"folders_per_turn\":%ld,\"most_in_a_turn\":%ld,\"turns_per_round\":%ld,\"row_removed_in_turn\":%ld,\"differences_after_round\":%ld",
          tree, known, limit, most, turns, until, diff);
    inventory_free(&v); inventory_free(&fresh);

    // A folder that cannot be listed hides its rows; nothing may be claimed about them until it can.
    make_file(d, "lost-too", "x"); must(linkat(d, "lost-too", d, "second", 0) == 0 && unlinkat(d, "second", 0) == 0, "second name comes and goes");
    inventory x; scan(root, tree, &x); must(unlinkat(d, "lost-too", 0) == 0 && fchmodat(top, a, 0, 0) == 0, "unlink, then hide");
    char c1[160] = "", c2[160] = ""; work shut = {0}; snprintf(text, sizeof text, "%s/lost-too", deep);
    while (sweep(root, &x, NAMES, 1000, c1, &shut)) {}
    long hidden = judge(root, tree, &x, first, sizeof first); bool rows_hidden = !find(&x, deep);
    must(fchmodat(top, a, 0755, 0) == 0, "show again");
    while (sweep(root, &x, NAMES, 1000, c2, &shut)) {}
    long shown = judge(root, tree, &x, first, sizeof first);
    check(!hidden && rows_hidden && !shown && !find(&x, text) && find(&x, deep), "C.unseen.unreadable-folder", "\"tree\":\"%s\",\"differences_while_hidden\":%ld,\"rows_hidden\":%s,\"differences_after\":%ld", tree, hidden, YES(rows_hidden), shown);
    inventory_free(&x); inventory_free(&base); close(d); close(top);
}

// --- Catching up without a marker file --------------------------------------
// The stream starts before the scan and stays. After the scan and a flush, what was delivered is applied.
static void live(const char *root, int top, bool cursor, bool changes, int round) {
    char f1[220], f2[220], f3[220]; work did = {0}; changer c = {0}; inventory v; double start = now_ms();
    watcher *w = watch(root, false, cursor ? FSEventsGetCurrentEventId() : kFSEventStreamEventIdSinceNow, 0);
    if (changes) change_start(&c, top);
    scan(root, "tree", &v); double scanned = now_ms() - start;
    if (changes) change_join(&c);                            // everything has happened now; has it been delivered?
    size_t at = 0, seen; int flushes = 0;
    do {
        FSEventStreamFlushSync(w->stream); flushes++; seen = at; at = apply(root, &v, w, at, &did);
    } while (at > seen && flushes < 20);
    double flushed = now_ms() - start;
    long d1 = judge(root, "tree", &v, f1, sizeof f1), d2 = d1;
    size_t boundary = at; double right = flushed;
    // No marker yet: just keep listening.
    for (double quiet = now_ms(); now_ms() - quiet < 1500;) {
        pthread_mutex_lock(&w->lock); if (w->n == at) nap(w, 50); pthread_mutex_unlock(&w->lock);
        seen = at; at = apply(root, &v, w, at, &did);
        if (at > seen) { right = now_ms() - start; quiet = now_ms(); }
    }
    d2 = judge(root, "tree", &v, f2, sizeof f2);
    pthread_mutex_lock(&w->lock); size_t late = tree_events(w->v, boundary, at), total = tree_events(w->v, 0, at); pthread_mutex_unlock(&w->lock);
    await_ready(w, top); size_t alive = at; at = apply(root, &v, w, at, &did);   // control, after the candidate is done
    long d3 = judge(root, "tree", &v, f3, sizeof f3);
    pthread_mutex_lock(&w->lock); size_t after = tree_events(w->v, alive, at); pthread_mutex_unlock(&w->lock);
#define LIVE "\"start\":\"%s\",\"changes_during_scan\":%d,\"round\":%d,\"tree_events\":%zu,\"late_after_flush\":%zu,\"late_after_listening\":%zu,\"flushes\":%d," \
    "\"differences_after_flush\":%ld,\"differences_after_listening\":%ld,\"differences_after_marker\":%ld,\"first_difference\":\"%s\",\"scan_ms\":%.1f,\"flushed_ms\":%.1f,\"last_event_applied_ms\":%.1f," \
    "\"entries_read\":%ld,\"xattr_reads\":%ld", cursor ? "event-id-before-scan" : "since-now", c.made, round, total, late, after, flushes, d1, d2, d3, d1 ? f1 : d2 ? f2 : f3, \
    scanned, flushed, right, did.entries, did.xattrs
    report("C.catchup.live", "observed", LIVE);
    unwatch(w);
    // What to do when the boundary cannot be trusted: forget the events and scan.
    event e = injected("tree", EV_USER_DROPPED); work again = {0}; step(root, &v, &e, 1, &again);
    long d4 = judge(root, "tree", &v, f1, sizeof f1);
    check(d4 == 0, "C.catchup.fallback", "\"injected\":true,\"differences\":%ld,\"entries_read\":%ld,\"xattr_reads\":%ld", d4, again.entries, again.xattrs);
    inventory_free(&v);
}
void run_catchup(const char *root) {
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    CFUUIDBytes u; bool history = history_uuid(root, &u);
    for (int cursor = 0; cursor < 2; cursor++) for (int changes = 0; changes < 2; changes++) {
        if (cursor && !history) { report("C.catchup.live", "unsupported", "\"start\":\"event-id-before-scan\",\"reason\":\"no-history-uuid\",\"missing\":\"history\""); continue; }
        for (int round = 0; round < (changes ? 10 : 2); round++) live(root, top, cursor, changes, round);
    }
    close(top);
}
