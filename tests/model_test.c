#include "../src/model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static void packed_records(void) {
    uint8_t r[32] = {0};
    int32_t off = 8; uint32_t len = 4, tail = 7;
    memcpy(r, &off, 4); memcpy(r + 4, &len, 4); memcpy(r + 8, "abc", 4); memcpy(r + 12, &tail, 4);
    size_t n;
    pk_cursor c = pk_open(r, 16);
    const char *s = pk_string(&c, &n);
    CHECK(s && !strcmp(s, "abc") && n == 3 && c.at == 8 && !c.bad);

    c = pk_open(r, 10); CHECK(!pk_string(&c, &n) && c.bad);            // runs past the record
    off = -1; memcpy(r, &off, 4);
    c = pk_open(r, 16); CHECK(!pk_string(&c, &n) && c.bad);            // before the record
    off = INT32_MAX; memcpy(r, &off, 4);
    c = pk_open(r, 16); CHECK(!pk_string(&c, &n) && c.bad);
    off = 8; len = UINT32_MAX; memcpy(r, &off, 4); memcpy(r + 4, &len, 4);
    c = pk_open(r, 16); CHECK(!pk_string(&c, &n) && c.bad);
    len = 3; memcpy(r + 4, &len, 4);
    c = pk_open(r, 16); CHECK(!pk_string(&c, &n) && c.bad);            // no terminator
    len = 0; memcpy(r + 4, &len, 4);
    c = pk_open(r, 16); CHECK(!pk_string(&c, &n) && c.bad);
    c = pk_open(r, 6); pk_u32(&c); CHECK(!c.bad);
    CHECK(pk_u32(&c) == 0 && c.bad && pk_u64(&c) == 0);                // stays failed
}

static void recovery(void) {
    const rc_checkpoint good = { true, true, true, true, 100, 200 };
    CHECK(rc_admit(&good) == SCOPE_NONE && !rc_refusal(&good));
#define REFUSED(field, value, why) do { rc_checkpoint c = good; c.field = value; \
        CHECK(rc_admit(&c) == SCOPE_STREAM && rc_refusal(&c) && !strcmp(rc_refusal(&c), why)); } while (0)
    REFUSED(have_checkpoint, false, "no-checkpoint");
    REFUSED(volume_uuid_same, false, "other-volume");
    REFUSED(history_uuid_present, false, "no-history-uuid");
    REFUSED(history_uuid_same, false, "other-history-uuid");
    REFUSED(saved_cursor, 201, "cursor-ahead");
    REFUSED(saved_cursor, 0, "no-cursor");
    CHECK(rc_event(0x1000, false) == SCOPE_PATH);
    CHECK(rc_event(EV_MUST_SCAN, false) == SCOPE_SUBTREE && rc_event(EV_MUST_SCAN, true) == SCOPE_FULL);
    CHECK(rc_event(EV_IDS_WRAPPED, false) == SCOPE_STREAM);
    CHECK(rc_event(EV_ROOT_CHANGED, false) == SCOPE_FULL);
    CHECK(rc_event(EV_UNMOUNT, false) == SCOPE_FULL && rc_event(EV_MOUNT, false) == SCOPE_FULL);
    CHECK(rc_event(EV_HISTORY_DONE, true) == SCOPE_NONE);
    CHECK(rc_finish(SCOPE_PATH, true) == SCOPE_PATH && rc_finish(SCOPE_NONE, false) == SCOPE_STREAM);
}

// Injected flags, two roots watched by one stream.
static void dropped_events(void) {
    static const uint32_t drops[] = { EV_USER_DROPPED, EV_KERNEL_DROPPED, EV_USER_DROPPED | EV_KERNEL_DROPPED };
    for (size_t i = 0; i < 3; i++) for (int scan = 0; scan < 2; scan++) for (int at_root = 0; at_root < 2; at_root++)
        for (size_t named = 0; named < 3; named++) {         // the third is a path outside both roots, such as "/"
            uint32_t flags = drops[i] | (scan ? EV_MUST_SCAN : 0u);
            rc_scope roots[2] = { SCOPE_NONE, SCOPE_PATH };
            CHECK(rc_event(flags, at_root) == SCOPE_STREAM);
            rc_widen(roots, 2, named, flags, at_root);
            CHECK(roots[0] >= SCOPE_FULL && roots[1] >= SCOPE_FULL);   // neither is left trusted
        }
    rc_scope roots[2] = { SCOPE_NONE, SCOPE_NONE };
    rc_widen(roots, 2, 0, EV_MUST_SCAN, false);               // ordinary coalescing stays local
    CHECK(roots[0] == SCOPE_SUBTREE && roots[1] == SCOPE_NONE);
    rc_widen(roots, 2, 1, EV_MUST_SCAN, true);
    CHECK(roots[0] == SCOPE_SUBTREE && roots[1] == SCOPE_FULL);
    rc_widen(roots, 2, 1, 0x1000, false);                     // never narrows
    CHECK(roots[1] == SCOPE_FULL);
    rc_scope moved[2] = { SCOPE_NONE, SCOPE_NONE };
    rc_widen(moved, 2, 0, EV_ROOT_CHANGED, true);
    CHECK(moved[0] == SCOPE_FULL && moved[1] == SCOPE_NONE);
    rc_widen(moved, 2, 0, EV_IDS_WRAPPED, false);
    CHECK(moved[0] == SCOPE_STREAM && moved[1] == SCOPE_STREAM);
}

static void references(void) {
    const uint64_t HIGH = 1ULL << 48;
    object_id a = { .volume = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, .file_id = 50 }, b = a;
    issued_ref ref, none;
    CHECK(ref_issue(ID_QUALIFIED, 1, 7, &a, &b, &ref) == REF_OK && ref_check(1, &ref, &b) == REF_OK);
    CHECK(ref_check(2, &ref, &b) == REF_STALE_EPOCH);
    b.file_id = 51; CHECK(ref_check(1, &ref, &b) == REF_REPLACED && ref_issue(ID_QUALIFIED, 1, 7, &a, &b, &none) == REF_ROW_STALE);
    // Full width: either half of the volume UUID, and the upper 16 bits of the ID, must count.
    for (size_t i = 0; i < 16; i++) { b = a; b.volume[i] ^= 0x80; CHECK(!object_same(&a, &b) && ref_check(1, &ref, &b) == REF_REPLACED); }
    b = a; memset(b.volume + 8, 0xee, 8); CHECK(!memcmp(a.volume, b.volume, 8) && !object_same(&a, &b));
    b = a; memset(b.volume, 0xee, 8);     CHECK(!memcmp(a.volume + 8, b.volume + 8, 8) && !object_same(&a, &b));
    b = a; b.file_id += HIGH; CHECK((a.file_id & (HIGH - 1)) == (b.file_id & (HIGH - 1)) && !object_same(&a, &b) && ref_check(1, &ref, &b) == REF_REPLACED);
    b = a; b.file_id |= 1ULL << 63; CHECK(!object_same(&a, &b));
    // Model of a full collision: every compared field is equal, so nothing can tell.
    b = a; CHECK(ref_check(1, &ref, &b) == REF_OK);
    // The volume has to vouch for its IDs. Silence is not a yes, and neither is refused quietly.
    CHECK(id_qualify(6, 6, 6) == ID_QUALIFIED && id_qualify(7, 6, 6) == ID_QUALIFIED);
    CHECK(id_qualify(6, 2, 6) == ID_UNSUPPORTED && id_qualify(6, 0, 6) == ID_UNSUPPORTED);
    CHECK(id_qualify(2, 6, 6) == ID_UNCERTAIN && id_qualify(0, 6, 6) == ID_UNCERTAIN && id_qualify(0, 0, 6) == ID_UNCERTAIN);
    CHECK(ref_issue(ID_UNSUPPORTED, 1, 7, &a, &a, &none) == REF_UNQUALIFIED && ref_issue(ID_UNCERTAIN, 1, 7, &a, &a, &none) == REF_UNQUALIFIED);
    b = a; b.file_id = 0; CHECK(ref_issue(ID_QUALIFIED, 1, 7, &b, &b, &none) == REF_UNQUALIFIED);
}

// A disk and an index of it, each a list of (name, object). The index keeps running: nothing here
// rebuilds it from a checkpoint between two batches.
typedef struct { const char *name; uint64_t id; } entry;
typedef struct { entry v[8]; size_t n; } names;
static size_t links(const names *t, uint64_t id) { size_t k = 0; for (size_t i = 0; i < t->n; i++) k += t->v[i].id == id; return k; }
static entry *named(names *t, const char *name) { for (size_t i = 0; i < t->n; i++) if (!strcmp(t->v[i].name, name)) return &t->v[i]; return NULL; }
static void erase(names *t, const char *name) { entry *e = named(t, name); if (e) *e = t->v[--t->n]; }
static void put(names *t, const char *name, uint64_t id) { erase(t, name); t->v[t->n++] = (entry){ name, id }; }
static bool equal(names *a, names *b) {
    for (size_t i = 0; i < a->n; i++) { entry *e = named(b, a->v[i].name); if (!e || e->id != a->v[i].id) return false; }
    return a->n == b->n;
}
typedef struct { names rows; link_history linked; } index_model;
static object_id on(const link_history *h, uint64_t id) { object_id o = { .file_id = id }; memcpy(o.volume, h->volume, 16); return o; }
static void look_again(index_model *x, names *disk, const char *name) {
    entry *e = named(disk, name);
    if (!e) { erase(&x->rows, name); return; }
    put(&x->rows, name, e->id);
    object_id o = on(&x->linked, e->id);
    if (links(disk, e->id) > 1) lh_add(&x->linked, &o);
}
// One batch: the places that were reported, then every row whose object once had a second name.
static void batch(index_model *x, names *disk, const char *const *reported, size_t n) {
    for (size_t i = 0; i < n; i++) look_again(x, disk, reported[i]);
    for (size_t i = x->rows.n; i-- > 0;) {
        object_id o = on(&x->linked, x->rows.v[i].id);
        if (i < x->rows.n && lh_has(&x->linked, &o)) look_again(x, disk, x->rows.v[i].name);
    }
}
static void former_links(void) {
    static const uint8_t volume[16] = { 1, 2, 3 }, other[16] = { 1, 2, 4 };
    static const char *const gone_first[] = { "a", "b" };
    for (int first = 0; first < 2; first++) for (int renamed = 0; renamed < 2; renamed++) {
        const char *removed = gone_first[first], *survivor = gone_first[!first];
        names disk = { { { "a", 70 }, { "b", 70 }, { "c", 71 } }, 3 };
        index_model x = { .rows = { .n = 0 } }; lh_open(&x.linked, volume, ID_QUALIFIED);
        for (size_t i = 0; i < 3; i++) look_again(&x, &disk, disk.v[i].name);
        object_id o = on(&x.linked, 70), plain = on(&x.linked, 71);
        CHECK(lh_has(&x.linked, &o) && !lh_has(&x.linked, &plain));
        erase(&disk, removed); batch(&x, &disk, &removed, 1);  // first batch, then the same index goes on
        CHECK(equal(&x.rows, &disk) && links(&disk, 70) == 1 && lh_has(&x.linked, &o));
        if (renamed) {                                         // the remaining name changes too
            const char *const both[] = { survivor, "z" };
            erase(&disk, survivor); put(&disk, "z", 70); batch(&x, &disk, both, 2); survivor = "z";
            CHECK(equal(&x.rows, &disk) && lh_has(&x.linked, &o));
        }
        index_model reviewed = x; reviewed.linked = (link_history){0}; lh_open(&reviewed.linked, volume, ID_QUALIFIED);
        erase(&disk, survivor);                                // second batch: the notification is withheld
        batch(&x, &disk, NULL, 0); batch(&reviewed, &disk, NULL, 0);
        CHECK(equal(&x.rows, &disk));
        CHECK(!equal(&reviewed.rows, &disk));                  // control: without the memory the row stays
        put(&disk, survivor, 72);                              // another object at the same path
        batch(&x, &disk, &survivor, 1); object_id replacement = on(&x.linked, 72);
        CHECK(equal(&x.rows, &disk) && !lh_has(&x.linked, &replacement));
        lh_free(&x.linked);
    }
    // Carried to a new index of the same volume, never to another volume or an unqualified one.
    link_history old, next; object_id o;
    lh_open(&old, volume, ID_QUALIFIED); o = on(&old, 70); CHECK(lh_add(&old, &o) && lh_add(&old, &o) && old.n == 1);
    lh_open(&next, volume, ID_QUALIFIED); CHECK(lh_restore(&next, &old) && lh_has(&next, &o)); lh_free(&next);
    lh_open(&next, other, ID_QUALIFIED); CHECK(!lh_restore(&next, &old) && next.n == 0 && !lh_add(&next, &o) && !lh_has(&next, &o));
    lh_open(&next, volume, ID_UNCERTAIN); CHECK(!lh_restore(&next, &old) && !lh_add(&next, &o));
    o.file_id += 1ULL << 48; CHECK(!lh_has(&old, &o));         // not the same low 48 bits
    for (uint64_t i = 500; i > 0; i--) { o.file_id = i; CHECK(lh_add(&old, &o)); }
    for (uint64_t i = 1; i <= 500; i += 2) { o.file_id = i; lh_forget(&old, &o); CHECK(!lh_has(&old, &o)); }
    CHECK(old.n == 250 && (o.file_id = 2, lh_has(&old, &o)));
    lh_free(&old);
}

static void layouts(void) {
    enum { N = 10000 };
    uint64_t *ids = malloc(N * sizeof *ids);
    if (!ids) abort();
    for (size_t i = 0; i < N; i++) ids[i] = 4096 + i;
    id_distribution d = id_describe(ids, N);
    CHECK(d.span == N && d.adjacent == N - 1 && d.max_gap == 1 && d.median_gap == 1 && d.bits == 14);
    page_cost p = id_page_cost(ids, N, 1024);
    CHECK(p.pages == 10 && p.direct_bytes == 10 * 4096 + 10 * 144 + 32 * 12);
    CHECK(p.packed_bytes == N * 4 + 10 * 144 + 32 * 12);
    CHECK(id_block_bytes(ids, 64) == 9 + 6 * 8);
    for (size_t i = 0; i < N; i++) ids[i] = (i + 1) * 5000;            // one live slot per page
    CHECK(id_page_cost(ids, N, 1024).pages == N);
    ids[N - 1] = UINT64_MAX;
    CHECK(id_describe(ids, N).bits == 64);
    id_map m; uint32_t row; bool all = true;
    CHECK(id_map_build(&m, ids, N));
    for (size_t i = 0; i < N; i++) all &= id_map_find(&m, ids[i], &row) && row == i;
    CHECK(all && !id_map_find(&m, 1, &row) && !id_map_find(&m, 0, &row));
    CHECK(m.rows * 4 <= m.slots * 3 && id_map_bytes(&m) == N * 8 + m.slots * 4);
    id_map_free(&m);
    ids[1] = ids[0]; CHECK(!id_map_build(&m, ids, N));                 // duplicates refused
    CHECK(id_describe(ids, 0).span == 0 && id_page_cost(ids, 0, 1024).pages == 0);
    free(ids);
}

int main(void) {
    packed_records(); recovery(); dropped_events(); references(); former_links(); layouts();
    printf("model: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
