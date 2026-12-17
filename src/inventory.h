// An index of one folder tree, kept current from events, and an independent scan to judge it by.
#ifndef INVENTORY_H
#define INVENTORY_H
#include "stream.h"

typedef struct {
    char path[160];
    uint64_t id, size, tag; uint32_t mode, links;
    struct timespec birth, mtime, ctime; bool blind;         // blind: a folder that cannot be listed
} item;
// Rows are per path. `linked` is per object and outlives its rows: see link_history.
typedef struct { item *v; size_t n, cap; link_history linked; } inventory;
typedef struct { long entries, dirs, xattrs; } work;         // lstat, opendir and getxattr calls

void inventory_open(inventory *v, const char *root);         // empty, bound to the volume of root
void inventory_copy(inventory *to, const inventory *from);
void inventory_free(inventory *v);
object_id object_in(const inventory *v, uint64_t file_id);
void full_path(char *out, const char *root, const char *rel);
bool fill(const char *root, const char *rel, item *it, bool tags, work *w);
item *find(inventory *v, const char *path);
size_t lower_bound(const inventory *v, const char *path);    // first row not before path
void drop(inventory *v, const char *path, bool itself);      // everything below path, and maybe path
void scan_into(const char *root, const char *rel, inventory *v, work *w);   // rel and everything below
void sort(inventory *v);

// The judge: other calls than the scan above (fts, and a descriptor per object instead of paths).
void oracle(const char *root, const char *rel, inventory *v);
long differences(const inventory *a, const inventory *b, char *first, size_t cap);

// Events name places to look, never what happened there.
typedef struct { char path[512]; rc_scope scope; } target;
bool in_tree(const char *path);
size_t targets_of(const event *e, size_t n, target **out, rc_scope *widest, uint32_t *flags);
void remember_events(inventory *v, const event *e, size_t n);
void refresh(const char *root, inventory *v, const char *path, bool deep, bool careful, work *w);
void reconcile(const char *root, inventory *v, const target *t, size_t n, rc_scope widest, work *w);
// Looks again at every row whose object has, or once had, another name. Returns how many.
long recheck(const char *root, inventory *v, work *w);
// Drops objects that no longer exist from the history. A missing row is not enough: the object may
// have moved out of the tree or into a folder that cannot be listed.
long forget_gone(const char *root, inventory *v);
// One batch on a running index: the events, then the recheck.
void step(const char *root, inventory *v, const event *e, size_t n, work *w);

// --- Shared by the recovery cases (recovery.c) ------------------------------
void put_tag(int dir, const char *path, const char *text);
bool history_uuid(const char *root, CFUUIDBytes *out);
void save_inventory(const char *state, const inventory *v);
bool load_inventory(const char *state, inventory *v);
size_t tree_events(const event *e, size_t from, size_t to);  // how many name the tree
typedef struct { pthread_t thread; int top, made; } changer; // a thread that makes 40 changes in the tree
void change_start(changer *c, int top);
void change_join(changer *c);
#endif
