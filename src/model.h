// Portable models and parsers: no Darwin headers, so they are tested on any host.
#ifndef MODEL_H
#define MODEL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// --- Bounds-checked cursor over one packed getattrlist(2) style record.
// Any read past the record sets `bad`, and every later read returns zero.
typedef struct { const uint8_t *base; size_t len, at; bool bad; } pk_cursor;
pk_cursor pk_open(const void *record, size_t len);
uint32_t pk_u32(pk_cursor *c);
uint64_t pk_u64(pk_cursor *c);
bool pk_copy(pk_cursor *c, void *out, size_t n);
// Reads an attrreference (int32 offset relative to itself, uint32 length) that
// names a NUL-terminated string inside the record. NULL if it does not.
const char *pk_string(pk_cursor *c, size_t *len);

// --- Recovery decision. Values equal the kFSEventStreamEventFlag* constants;
// the native probe asserts that at compile time.
enum {
    EV_MUST_SCAN = 0x1, EV_USER_DROPPED = 0x2, EV_KERNEL_DROPPED = 0x4, EV_IDS_WRAPPED = 0x8,
    EV_HISTORY_DONE = 0x10, EV_ROOT_CHANGED = 0x20, EV_MOUNT = 0x40, EV_UNMOUNT = 0x80
};
typedef enum { SCOPE_NONE, SCOPE_PATH, SCOPE_SUBTREE, SCOPE_FULL } rc_scope;
typedef struct {
    bool have_checkpoint, volume_uuid_same, history_uuid_present, history_uuid_same;
    uint64_t saved_cursor, current_event_id;
} rc_checkpoint;
// Can history be requested at all? SCOPE_NONE means yes, SCOPE_FULL means no.
rc_scope rc_admit(const rc_checkpoint *cp);
rc_scope rc_event(uint32_t flags, bool path_is_root);
// After replay: without the history-done marker, continuity is not established.
rc_scope rc_finish(rc_scope widest, bool history_done);

// --- Issued references. `row` is an internal key and never proves identity.
typedef struct { uint8_t volume[16]; uint64_t file_id; int64_t birth_s, birth_ns; } object_id;
typedef struct { uint64_t epoch; uint32_t row; object_id object; } issued_ref;
typedef enum { REF_OK, REF_STALE_EPOCH, REF_REPLACED, REF_ROW_STALE } ref_status;
bool object_same(const object_id *a, const object_id *b);
// `cached` is what the index row holds, `live` what is on disk now.
ref_status ref_issue(uint64_t epoch, uint32_t row, const object_id *cached,
                     const object_id *live, issued_ref *out);
ref_status ref_check(uint64_t epoch, const issued_ref *ref, const object_id *live);

// --- Native-ID layouts. `ids` is sorted ascending without duplicates.
typedef struct {
    uint64_t min, max, span, adjacent, max_gap, median_gap;
    unsigned bits;                      // width of the largest ID
} id_distribution;
id_distribution id_describe(const uint64_t *ids, size_t n);

typedef struct { uint64_t pages, direct_bytes, packed_bytes; double occupancy; } page_cost;
// Pages of `slots` 4-byte row IDs addressed by native ID. direct: a full array per
// page. packed: live slots only. Both count bitmap, 16-byte page header and index.
page_cost id_page_cost(const uint64_t *ids, size_t n, unsigned slots);
// Dense rows hold IDs in blocks of 64: 8-byte base, 1-byte width, bit-packed offsets.
// Rows must be numbered in ID order, so this is a static lower bound under churn.
uint64_t id_block_bytes(const uint64_t *ids, size_t n);

// Dense rows: an 8-byte ID per row plus an open-addressing table of 4-byte rows.
typedef struct { uint64_t *row_id; uint32_t *table; size_t rows, slots; } id_map;
bool id_map_build(id_map *m, const uint64_t *ids, size_t n);
bool id_map_find(const id_map *m, uint64_t id, uint32_t *row);
uint64_t id_map_bytes(const id_map *m);
void id_map_free(id_map *m);
#endif
