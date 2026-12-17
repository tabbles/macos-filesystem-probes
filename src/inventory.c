#include "inventory.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/xattr.h>
#include <unistd.h>

void inventory_open(inventory *v, const char *root) {
    uuid_t volume; uint32_t valid, caps;
    volume_uuid(root, volume);
    *v = (inventory){0};
    lh_open(&v->linked, volume, volume_support(root, &valid, &caps));
}
void inventory_copy(inventory *to, const inventory *from) {
    *to = (inventory){ .v = malloc((from->n ? from->n : 1) * sizeof *to->v), .n = from->n, .cap = from->n };
    must(to->v != NULL, "copy");
    memcpy(to->v, from->v, from->n * sizeof *to->v);
    lh_open(&to->linked, from->linked.volume, from->linked.support);
    must(lh_restore(&to->linked, &from->linked), "copy history");
}
void inventory_free(inventory *v) { free(v->v); lh_free(&v->linked); *v = (inventory){0}; }
object_id object_in(const inventory *v, uint64_t file_id) {
    object_id o = { .file_id = file_id };
    memcpy(o.volume, v->linked.volume, sizeof o.volume);
    return o;
}

void full_path(char *out, const char *root, const char *rel) { snprintf(out, PATH_MAX, "%s/%s", root, rel); }
static uint64_t tag_print(ssize_t n, const uint8_t *value) {   // 0: no tag, 1: cannot be read
    return n >= 0 ? hash_bytes(99, value, (size_t)n) : errno == ENOATTR ? 0 : 1;
}
static void set_stat(item *it, const char *rel, const struct stat *st) {
    memset(it, 0, sizeof *it);
    must(strlen(rel) < sizeof it->path, "path length");
    snprintf(it->path, sizeof it->path, "%s", rel);
    it->id = st->st_ino; it->size = (uint64_t)st->st_size; it->mode = st->st_mode; it->links = st->st_nlink;
    it->birth = st->st_birthtimespec; it->mtime = st->st_mtimespec; it->ctime = st->st_ctimespec;
}
bool fill(const char *root, const char *rel, item *it, bool tags, work *w) {
    char p[PATH_MAX]; struct stat st;
    full_path(p, root, rel);
    w->entries++;
    if (lstat(p, &st) != 0) return false;
    set_stat(it, rel, &st);
    if (S_ISREG(st.st_mode) && tags) {
        uint8_t buf[256]; w->xattrs++;
        it->tag = tag_print(getxattr(p, TAG_XATTR, buf, sizeof buf, 0, XATTR_NOFOLLOW), buf);
    } else if (S_ISDIR(st.st_mode)) {
        int fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        it->blind = fd < 0; if (fd >= 0) close(fd);
    }
    return true;
}
static int by_path(const void *a, const void *b) { return strcmp(((const item *)a)->path, ((const item *)b)->path); }
// Every row goes in through here, so that a second name is noticed whenever one is seen.
static void remember(inventory *v, const item *it) {
    if (S_ISDIR(it->mode) || it->links < 2) return;
    object_id o = object_in(v, it->id);
    must(lh_add(&v->linked, &o), "link history");
}
static void append(inventory *v, const item *it) {
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 4096; v->v = realloc(v->v, v->cap * sizeof *v->v); must(v->v != NULL, "inventory"); }
    v->v[v->n++] = *it; remember(v, it);
}
static void replace(inventory *v, item *row, const item *now) { *row = *now; remember(v, now); }
void scan_into(const char *root, const char *rel, inventory *v, work *w) {
    item it;
    if (!fill(root, rel, &it, true, w)) return;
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
void sort(inventory *v) { if (v->n) qsort(v->v, v->n, sizeof *v->v, by_path); }
item *find(inventory *v, const char *path) {
    size_t at = lower_bound(v, path);
    return at < v->n && !strcmp(v->v[at].path, path) ? &v->v[at] : NULL;
}
size_t lower_bound(const inventory *v, const char *path) {
    size_t lo = 0, hi = v->n;
    while (lo < hi) { size_t mid = lo + (hi - lo) / 2; if (strcmp(v->v[mid].path, path) < 0) lo = mid + 1; else hi = mid; }
    return lo;
}
void drop(inventory *v, const char *path, bool itself) {
    size_t len = strlen(path), k = 0;
    for (size_t i = 0; i < v->n; i++) {
        const char *q = v->v[i].path;
        bool below = !strncmp(q, path, len) && q[len] == '/', same = !strcmp(q, path);
        if (!(below || (same && itself))) { if (k != i) v->v[k] = v->v[i]; k++; }
    }
    v->n = k;
}

// --- Judge ------------------------------------------------------------------
void oracle(const char *root, const char *rel, inventory *v) {
    char base[PATH_MAX]; full_path(base, root, rel);
    char *const paths[] = { base, NULL }; size_t skip = strlen(root) + 1;
    FTS *t = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    must(t != NULL, "fts_open");
    for (FTSENT *e; (e = fts_read(t));) {
        const char *name = e->fts_path + skip; struct stat st; item it;
        if (e->fts_info == FTS_DP) continue;
        if (e->fts_info == FTS_DNR) {                        // announced as a folder before, or not at all
            for (size_t i = v->n; i-- > 0;) if (!strcmp(v->v[i].path, name)) { v->v[i].blind = true; name = NULL; break; }
            if (!name) continue;
        } else must(e->fts_info != FTS_ERR && e->fts_info != FTS_NS, e->fts_path);
        int fd = open(e->fts_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        must((fd >= 0 ? fstat(fd, &st) : lstat(e->fts_path, &st)) == 0, e->fts_path);
        set_stat(&it, name, &st);
        it.blind = S_ISDIR(st.st_mode) && fd < 0;
        if (S_ISREG(st.st_mode)) {
            must(fd >= 0, "open for the oracle"); uint8_t value[4096];
            it.tag = tag_print(fgetxattr(fd, TAG_XATTR, value, sizeof value, 0, 0), value);
        }
        if (fd >= 0) close(fd);
        append(v, &it);
    }
    must(errno == 0, "fts_read");
    fts_close(t); sort(v);
}
long differences(const inventory *a, const inventory *b, char *first, size_t cap) {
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

// --- Reconciliation ---------------------------------------------------------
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
void refresh(const char *root, inventory *v, const char *path, bool deep, bool careful, work *w) {
    item now = {0}, old = {0}; item *was = find(v, path);
    bool had = was != NULL, there = fill(root, path, &now, true, w) && (!careful || spelled_so(root, path, w));
    if (had) old = *was;
    if (!there) {
        if (had) drop(v, path, true);
    } else {
        bool same_dir = had && S_ISDIR(old.mode) && S_ISDIR(now.mode) && old.id == now.id &&
                        old.mode == now.mode && old.blind == now.blind;
        if (S_ISDIR(now.mode) && (deep || !same_dir)) {
            drop(v, path, true); scan_into(root, path, v, w); sort(v);
        } else if (had) {
            if (S_ISDIR(old.mode) && !same_dir) drop(v, path, false);
            replace(v, find(v, path), &now);
        } else { append(v, &now); sort(v); }
    }
    if (!careful) return;
    // One object can have several entries, and an event names only one of them.
    uint64_t ids[2] = { had && old.links > 1 && !S_ISDIR(old.mode) ? old.id : 0, there && now.links > 1 && !S_ISDIR(now.mode) ? now.id : 0 };
    for (size_t i = 0; i < v->n; i++) {
        if (!strcmp(v->v[i].path, path) || !v->v[i].id || (v->v[i].id != ids[0] && v->v[i].id != ids[1])) continue;
        item other; char p[160]; memcpy(p, v->v[i].path, sizeof p);
        if (fill(root, p, &other, true, w)) replace(v, &v->v[i], &other);
        else { memmove(&v->v[i], &v->v[i + 1], (v->n - i - 1) * sizeof *v->v); v->n--; i--; }
    }
}
static int by_target(const void *a, const void *b) {
    int c = strcmp(((const target *)a)->path, ((const target *)b)->path);
    return c ? c : (int)((const target *)b)->scope - (int)((const target *)a)->scope;
}
bool in_tree(const char *p) { return !strncmp(p, "tree", 4) && (p[4] == '/' || !p[4]); }
size_t targets_of(const event *e, size_t count, target **out, rc_scope *widest, uint32_t *flags) {
    target *t = malloc((count * 2 + 1) * sizeof *t); size_t n = 0, k = 0;
    must(t != NULL, "targets"); *widest = SCOPE_NONE; *flags = 0;
    for (size_t i = 0; i < count; i++, e++) {
        rc_scope s = rc_event(e->flags, !e->path[0]);
        if (!in_tree(e->path) && s <= SCOPE_SUBTREE) continue;   // elsewhere; only a wider scope reaches the tree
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
// The second name may have come and gone before anyone looked at the file.
void remember_events(inventory *v, const event *e, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (e[i].flags & (kFSEventStreamEventFlagItemIsHardlink | kFSEventStreamEventFlagItemIsLastHardlink) && e[i].file_id) {
            object_id o = object_in(v, e[i].file_id);
            must(lh_add(&v->linked, &o), "link history");
        }
}
void reconcile(const char *root, inventory *v, const target *t, size_t n, rc_scope widest, work *w) {
    if (widest >= SCOPE_FULL) { v->n = 0; scan_into(root, "tree", v, w); sort(v); }   // the link history stays
    else for (size_t i = 0; i < n; i++) refresh(root, v, t[i].path, t[i].scope == SCOPE_SUBTREE, true, w);
}
long recheck(const char *root, inventory *v, work *w) {
    long looked = 0;
    for (size_t i = 0; i < v->n; i++) {
        uint64_t id = v->v[i].id; object_id o = object_in(v, id);
        if (S_ISDIR(v->v[i].mode) || !lh_has(&v->linked, &o)) continue;
        char p[160]; memcpy(p, v->v[i].path, sizeof p); looked++;
        size_t n = v->n; refresh(root, v, p, false, true, w);
        item *row = find(v, p);
        if (v->n == n && row && row->id == id) continue;
        char *slash = strrchr(p, '/');                       // a silent delete hides the folder's own change too
        if (slash) { *slash = 0; refresh(root, v, p, false, true, w); }
        i = (size_t)-1;                                      // entries moved: start again
    }
    return looked;
}
long forget_gone(const char *root, inventory *v) {
    struct statfs fs; must(statfs(root, &fs) == 0, "statfs");
    long gone = 0;
    for (size_t i = v->linked.n; i-- > 0;) {
        uint64_t id = v->linked.ids[i]; bool row = false; char path[PATH_MAX];
        for (size_t k = 0; k < v->n && !row; k++) row = v->v[k].id == id;
        if (row || fsgetpath(path, sizeof path, &fs.f_fsid, id) >= 0 || errno != ENOENT) continue;
        object_id o = object_in(v, id);
        lh_forget(&v->linked, &o); gone++;
    }
    return gone;
}
void step(const char *root, inventory *v, const event *e, size_t n, work *w) {
    target *t; rc_scope widest; uint32_t flags;
    remember_events(v, e, n);
    size_t places = targets_of(e, n, &t, &widest, &flags);
    reconcile(root, v, t, places, widest, w); recheck(root, v, w); forget_gone(root, v);
    free(t);
}
