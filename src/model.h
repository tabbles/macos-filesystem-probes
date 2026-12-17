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
// SCOPE_FULL is everything below the one root an event belongs to, SCOPE_STREAM every root of the stream.
typedef enum { SCOPE_NONE, SCOPE_PATH, SCOPE_SUBTREE, SCOPE_FULL, SCOPE_STREAM } rc_scope;
typedef struct {
    bool have_checkpoint, volume_uuid_same, history_uuid_present, history_uuid_same;
    uint64_t saved_cursor, current_event_id;
} rc_checkpoint;
// Can history be requested at all? NULL means yes, otherwise the reason why not.
const char *rc_refusal(const rc_checkpoint *cp);
rc_scope rc_admit(const rc_checkpoint *cp);             // SCOPE_NONE if it can, SCOPE_STREAM if not
rc_scope rc_event(uint32_t flags, bool path_is_root);
// Widens what each root of one stream needs after an event that named root `named`,
// or no known root if `named` >= n. Dropped events reach every root, whatever the path says.
void rc_widen(rc_scope *roots, size_t n, size_t named, uint32_t flags, bool path_is_root);
// After replay: without the history-done marker, continuity is not established.
rc_scope rc_finish(rc_scope widest, bool history_done);

// --- Object identity: the full volume UUID and the full 64-bit file ID. Birth time is
// ordinary writable metadata and takes no part. This holds only where the volume says that its
// IDs persist and are not recycled; every other answer is a refusal, never a weaker identity.
typedef struct { uint8_t volume[16]; uint64_t file_id; } object_id;
typedef enum { ID_QUALIFIED, ID_UNSUPPORTED, ID_UNCERTAIN } id_support;
// `needed` are capability bits; a bit the volume does not mark as valid says nothing.
id_support id_qualify(uint32_t valid, uint32_t capabilities, uint32_t needed);
bool object_same(const object_id *a, const object_id *b);

// --- Issued references. `row` is an internal key and never proves identity. The epoch says
// which index the reference came from; it is a lifetime check, not part of the identity.
typedef struct { uint64_t epoch; uint32_t row; object_id object; } issued_ref;
typedef enum { REF_OK, REF_STALE_EPOCH, REF_REPLACED, REF_ROW_STALE, REF_UNQUALIFIED } ref_status;
// `cached` is what the index row holds, `live` what is on disk now.
ref_status ref_issue(id_support support, uint64_t epoch, uint32_t row, const object_id *cached,
                     const object_id *live, issued_ref *out);
ref_status ref_check(uint64_t epoch, const issued_ref *ref, const object_id *live);

// --- Objects that have, or once had, a second name. No attribute of a file tells, and deleting
// its last name may go unreported, so an index has to remember. Keyed by object, never by path:
// names come and go while the object stays. One history belongs to one qualified volume.
typedef struct { uint8_t volume[16]; id_support support; uint64_t *ids; size_t n, cap; } link_history;
void lh_open(link_history *h, const uint8_t volume[16], id_support support);
bool lh_add(link_history *h, const object_id *o);        // false if it belongs to another scope
bool lh_has(const link_history *h, const object_id *o);
void lh_forget(link_history *h, const object_id *o);      // only once the object itself is known to be gone
// Takes over saved history. Refused, and nothing is added, unless both are the same qualified volume.
bool lh_restore(link_history *h, const link_history *saved);
void lh_free(link_history *h);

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
