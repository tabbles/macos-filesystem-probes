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

rc_scope rc_admit(const rc_checkpoint *cp) {
    // A volume without a history UUID keeps no usable log, and a cursor ahead of the
    // system counter belongs to another history.
    bool ok = cp->have_checkpoint && cp->volume_uuid_same && cp->history_uuid_present &&
              cp->history_uuid_same && cp->saved_cursor != 0 &&
              cp->saved_cursor <= cp->current_event_id;
    return ok ? SCOPE_NONE : SCOPE_FULL;
}
rc_scope rc_event(uint32_t flags, bool path_is_root) {
    if (flags & (EV_IDS_WRAPPED | EV_ROOT_CHANGED | EV_MOUNT | EV_UNMOUNT)) return SCOPE_FULL;
    if (flags & (EV_MUST_SCAN | EV_USER_DROPPED | EV_KERNEL_DROPPED))
        return path_is_root ? SCOPE_FULL : SCOPE_SUBTREE;
    if (flags & EV_HISTORY_DONE) return SCOPE_NONE;
    return SCOPE_PATH;
}
rc_scope rc_finish(rc_scope widest, bool history_done) { return history_done ? widest : SCOPE_FULL; }

bool object_same(const object_id *a, const object_id *b) {
    return memcmp(a->volume, b->volume, sizeof a->volume) == 0 && a->file_id == b->file_id &&
           a->birth_s == b->birth_s && a->birth_ns == b->birth_ns;
}
ref_status ref_issue(uint64_t epoch, uint32_t row, const object_id *cached,
                     const object_id *live, issued_ref *out) {
    if (!object_same(cached, live)) return REF_ROW_STALE;
    *out = (issued_ref){ .epoch = epoch, .row = row, .object = *cached };
    return REF_OK;
}
ref_status ref_check(uint64_t epoch, const issued_ref *ref, const object_id *live) {
    if (ref->epoch != epoch) return REF_STALE_EPOCH;
    return object_same(&ref->object, live) ? REF_OK : REF_REPLACED;
}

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
