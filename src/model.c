#include "model.h"
#include <stdlib.h>
#include <string.h>

pk_cursor pk_open(const void *record, size_t len) {
    return (pk_cursor){ .base = record, .len = len };
}
bool pk_copy(pk_cursor *c, void *out, size_t n) {
    if (c->bad || n > c->len - c->at) { c->bad = true; memset(out, 0, n); return false; }
    memcpy(out, c->base + c->at, n);
    c->at += n;
    return true;
}
uint32_t pk_u32(pk_cursor *c) { uint32_t v; pk_copy(c, &v, sizeof v); return v; }
uint64_t pk_u64(pk_cursor *c) { uint64_t v; pk_copy(c, &v, sizeof v); return v; }
const char *pk_string(pk_cursor *c, size_t *len) {
    size_t self = c->at;
    int32_t offset = (int32_t)pk_u32(c);
    uint32_t n = pk_u32(c);
    *len = 0;
    if (c->bad) return NULL;
    int64_t start = (int64_t)self + offset;
    if (start < 0 || n == 0 || (uint64_t)start > c->len || n > c->len - (uint64_t)start ||
        c->base[start + n - 1] != 0) { c->bad = true; return NULL; }
    const char *s = (const char *)c->base + start;
    *len = strlen(s);
    return s;
}

const char *rc_refusal(const rc_checkpoint *cp) {
    if (!cp->have_checkpoint) return "no-checkpoint";
    if (!cp->volume_uuid_same) return "other-volume";
    if (!cp->history_uuid_present) return "no-history-uuid";   // the volume keeps no usable log
    if (!cp->history_uuid_same) return "other-history-uuid";
    if (cp->saved_cursor == 0) return "no-cursor";
    if (cp->saved_cursor > cp->current_event_id) return "cursor-ahead";   // from another history
    return NULL;
}
rc_scope rc_admit(const rc_checkpoint *cp) { return rc_refusal(cp) ? SCOPE_STREAM : SCOPE_NONE; }
rc_scope rc_event(uint32_t flags, bool path_is_root) {
    // FSEvents.h: after a drop, scan everything "being monitored by this stream". The path is no limit.
    if (flags & (EV_USER_DROPPED | EV_KERNEL_DROPPED | EV_IDS_WRAPPED)) return SCOPE_STREAM;
    if (flags & (EV_ROOT_CHANGED | EV_MOUNT | EV_UNMOUNT)) return SCOPE_FULL;
    if (flags & EV_MUST_SCAN) return path_is_root ? SCOPE_FULL : SCOPE_SUBTREE;
    if (flags & EV_HISTORY_DONE) return SCOPE_NONE;
    return SCOPE_PATH;
}
void rc_widen(rc_scope *roots, size_t n, size_t named, uint32_t flags, bool path_is_root) {
    rc_scope s = rc_event(flags, path_is_root);
    for (size_t i = 0; i < n; i++)
        if ((s == SCOPE_STREAM || i == named) && s > roots[i]) roots[i] = s;
}
rc_scope rc_finish(rc_scope widest, bool history_done) { return history_done ? widest : SCOPE_STREAM; }

id_support id_qualify(uint32_t valid, uint32_t capabilities, uint32_t needed) {
    if ((valid & capabilities & needed) == needed) return ID_QUALIFIED;
    return (valid & needed) == needed ? ID_UNSUPPORTED : ID_UNCERTAIN;
}

bool object_same(const object_id *a, const object_id *b) {
    return memcmp(a->volume, b->volume, sizeof a->volume) == 0 && a->file_id == b->file_id;
}
ref_status ref_issue(id_support support, uint64_t epoch, uint32_t row, const object_id *cached,
                     const object_id *live, issued_ref *out) {
    if (support != ID_QUALIFIED || !cached->file_id) return REF_UNQUALIFIED;
    if (!object_same(cached, live)) return REF_ROW_STALE;
    *out = (issued_ref){ .epoch = epoch, .row = row, .object = *cached };
    return REF_OK;
}
ref_status ref_check(uint64_t epoch, const issued_ref *ref, const object_id *live) {
    if (ref->epoch != epoch) return REF_STALE_EPOCH;
    return object_same(&ref->object, live) ? REF_OK : REF_REPLACED;
}

// First position whose ID is not below `id`.
static size_t lh_at(const link_history *h, uint64_t id) {
    size_t lo = 0, hi = h->n;
    while (lo < hi) { size_t mid = lo + (hi - lo) / 2; if (h->ids[mid] < id) lo = mid + 1; else hi = mid; }
    return lo;
}
static bool lh_scope(const link_history *h, const object_id *o) {
    return h->support == ID_QUALIFIED && o->file_id && !memcmp(h->volume, o->volume, sizeof h->volume);
}
void lh_open(link_history *h, const uint8_t volume[16], id_support support) {
    *h = (link_history){ .support = support };
    memcpy(h->volume, volume, sizeof h->volume);
}
bool lh_has(const link_history *h, const object_id *o) {
    size_t at = lh_at(h, o->file_id);
    return lh_scope(h, o) && at < h->n && h->ids[at] == o->file_id;
}
bool lh_add(link_history *h, const object_id *o) {
    if (!lh_scope(h, o)) return false;
    size_t at = lh_at(h, o->file_id);
    if (at < h->n && h->ids[at] == o->file_id) return true;
    if (h->n == h->cap) {
        size_t cap = h->cap ? h->cap * 2 : 64;
        uint64_t *ids = realloc(h->ids, cap * sizeof *ids);
        if (!ids) abort();
        h->ids = ids; h->cap = cap;
    }
    memmove(h->ids + at + 1, h->ids + at, (h->n - at) * sizeof *h->ids);
    h->ids[at] = o->file_id; h->n++;
    return true;
}
void lh_forget(link_history *h, const object_id *o) {
    if (!lh_has(h, o)) return;
    size_t at = lh_at(h, o->file_id);
    memmove(h->ids + at, h->ids + at + 1, (h->n - at - 1) * sizeof *h->ids);
    h->n--;
}
bool lh_restore(link_history *h, const link_history *saved) {
    if (h->support != ID_QUALIFIED || saved->support != ID_QUALIFIED ||
        memcmp(h->volume, saved->volume, sizeof h->volume)) return false;
    object_id o;
    memcpy(o.volume, h->volume, sizeof o.volume);
    for (size_t i = 0; i < saved->n; i++) { o.file_id = saved->ids[i]; lh_add(h, &o); }
    return true;
}
void lh_free(link_history *h) { free(h->ids); h->ids = NULL; h->n = h->cap = 0; }

static unsigned width(uint64_t v) { return v ? 64u - (unsigned)__builtin_clzll(v) : 0; }
static int by_value(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
id_distribution id_describe(const uint64_t *ids, size_t n) {
    id_distribution d = {0};
    if (!n) return d;
    d.min = ids[0]; d.max = ids[n - 1]; d.span = d.max - d.min + 1; d.bits = width(d.max);
    if (n < 2) return d;
    uint64_t *gap = malloc((n - 1) * sizeof *gap);
    if (!gap) abort();
    for (size_t i = 1; i < n; i++) {
        gap[i - 1] = ids[i] - ids[i - 1];
        d.adjacent += gap[i - 1] == 1;
    }
    qsort(gap, n - 1, sizeof *gap, by_value);
    d.median_gap = gap[(n - 1) / 2];
    d.max_gap = gap[n - 2];
    free(gap);
    return d;
}
page_cost id_page_cost(const uint64_t *ids, size_t n, unsigned slots) {
    page_cost c = {0};
    for (size_t i = 0; i < n; i++) c.pages += i == 0 || ids[i] / slots != ids[i - 1] / slots;
    if (!c.pages) return c;
    uint64_t index = 1;                               // page lookup at load <= 0.5,
    while (index < c.pages * 2) index *= 2;           // 8-byte group + 4-byte ordinal
    uint64_t overhead = c.pages * (slots / 8 + 16) + index * 12;
    c.direct_bytes = c.pages * slots * 4 + overhead;
    c.packed_bytes = n * 4 + overhead;
    c.occupancy = (double)n / ((double)c.pages * slots);
    return c;
}
uint64_t id_block_bytes(const uint64_t *ids, size_t n) {
    uint64_t total = 0;
    for (size_t i = 0; i < n; i += 64) {
        size_t count = n - i < 64 ? n - i : 64;
        total += 9 + (width(ids[i + count - 1] - ids[i]) * count + 7) / 8;
    }
    return total;
}

static uint64_t mix(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
bool id_map_build(id_map *m, const uint64_t *ids, size_t n) {
    *m = (id_map){ .rows = n, .slots = 16 };
    if (n >= UINT32_MAX) return false;
    while (m->slots * 3 < n * 4) m->slots *= 2;        // load factor at most 0.75
    m->row_id = malloc((n ? n : 1) * sizeof *m->row_id);
    m->table = calloc(m->slots, sizeof *m->table);     // 0 is empty, otherwise row + 1
    if (!m->row_id || !m->table) { id_map_free(m); return false; }
    for (size_t row = 0; row < n; row++) {
        m->row_id[row] = ids[row];
        size_t at = mix(ids[row]) & (m->slots - 1);
        while (m->table[at]) {
            if (m->row_id[m->table[at] - 1] == ids[row]) { id_map_free(m); return false; }
            at = (at + 1) & (m->slots - 1);
        }
        m->table[at] = (uint32_t)row + 1;
    }
    return true;
}
bool id_map_find(const id_map *m, uint64_t id, uint32_t *row) {
    for (size_t at = mix(id) & (m->slots - 1); m->table[at]; at = (at + 1) & (m->slots - 1))
        if (m->row_id[m->table[at] - 1] == id) { *row = m->table[at] - 1; return true; }
    return false;
}
uint64_t id_map_bytes(const id_map *m) {
    return m->rows * sizeof *m->row_id + m->slots * sizeof *m->table;
}
void id_map_free(id_map *m) { free(m->row_id); free(m->table); *m = (id_map){0}; }
