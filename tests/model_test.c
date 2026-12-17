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
    CHECK(rc_admit(&good) == SCOPE_NONE);
    rc_checkpoint c = good; c.have_checkpoint = false;      CHECK(rc_admit(&c) == SCOPE_FULL);
    c = good; c.volume_uuid_same = false;                   CHECK(rc_admit(&c) == SCOPE_FULL);
    c = good; c.history_uuid_present = false;               CHECK(rc_admit(&c) == SCOPE_FULL);
    c = good; c.history_uuid_same = false;                  CHECK(rc_admit(&c) == SCOPE_FULL);
    c = good; c.saved_cursor = 201;                         CHECK(rc_admit(&c) == SCOPE_FULL);
    c = good; c.saved_cursor = 0;                           CHECK(rc_admit(&c) == SCOPE_FULL);
    CHECK(rc_event(0x1000, false) == SCOPE_PATH);
    CHECK(rc_event(EV_MUST_SCAN, false) == SCOPE_SUBTREE);
    CHECK(rc_event(EV_MUST_SCAN | EV_KERNEL_DROPPED, true) == SCOPE_FULL);
    CHECK(rc_event(EV_USER_DROPPED, false) == SCOPE_SUBTREE);
    CHECK(rc_event(EV_IDS_WRAPPED, false) == SCOPE_FULL);
    CHECK(rc_event(EV_ROOT_CHANGED, false) == SCOPE_FULL);
    CHECK(rc_event(EV_UNMOUNT, false) == SCOPE_FULL && rc_event(EV_MOUNT, false) == SCOPE_FULL);
    CHECK(rc_event(EV_HISTORY_DONE, true) == SCOPE_NONE);
    CHECK(rc_finish(SCOPE_PATH, true) == SCOPE_PATH && rc_finish(SCOPE_NONE, false) == SCOPE_FULL);
}

static void references(void) {
    object_id a = { .volume = {1}, .file_id = 50, .birth_s = 10, .birth_ns = 1 }, b = a;
    issued_ref ref;
    CHECK(ref_issue(1, 7, &a, &b, &ref) == REF_OK && ref_check(1, &ref, &b) == REF_OK);
    CHECK(ref_check(2, &ref, &b) == REF_STALE_EPOCH);
    b.birth_ns = 2;                                                    // same ID, new object
    CHECK(ref_check(1, &ref, &b) == REF_REPLACED && ref_issue(1, 7, &a, &b, &ref) == REF_ROW_STALE);
    b = a; b.volume[15] = 9; CHECK(ref_check(1, &ref, &b) == REF_REPLACED);
    b = a; b.file_id = 51;   CHECK(ref_check(1, &ref, &b) == REF_REPLACED);
    // Negative control: every compared field collides, so the model cannot tell.
    b = a; CHECK(ref_check(1, &ref, &b) == REF_OK);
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
    packed_records(); recovery(); references(); layouts();
    printf("model: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
