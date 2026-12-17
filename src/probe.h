// Shared helpers of the native probe. Every result is one JSON line on stdout.
#ifndef PROBE_H
#define PROBE_H
#include "model.h"
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <uuid/uuid.h>

#define TAG_XATTR "org.example.probe.tags"
#define OTHER_XATTR "org.example.probe.unrelated"

extern const char *g_volume;
extern int g_failures;
// `fmt` is the body of a JSON object. Fixture names never need escaping.
void report(const char *id, const char *status, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
bool check(bool ok, const char *id, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void must(bool ok, const char *what);               // harness failure: exit 3
double now_ms(void);
void make_file(int dir, const char *name, const char *text);
int open_dir(int parent, const char *name);          // creates it when missing
struct stat look(int dir, const char *name);         // fstatat without following
bool exists(int dir, const char *name);
bool same_file(const struct stat *a, const struct stat *b);   // same device and file ID
void volume_uuid(const char *path, uuid_t out);     // of the volume holding path
// Does that volume say its 64-bit object IDs persist and are not recycled?
id_support volume_support(const char *path, uint32_t *valid, uint32_t *capabilities);
object_id object_of(const struct stat *st, const uuid_t volume);
bool extended(int dir, const char *name, uint64_t *link_id, uint64_t *ext_flags);
uint64_t hash_bytes(uint64_t seed, const void *data, size_t n);

void run_identity(const char *root, bool insensitive);
void run_remount(const char *root, const char *state, bool save);
void run_xattr(const char *root);
void run_events(const char *root);
void run_former(const char *root, const char *stage);
void run_reference(const char *root);
void run_fixture(const char *root);
void run_checkpoint(const char *root, const char *state, bool race);
void run_mutate(const char *root, const char *group);
void run_replay(const char *root, const char *state, const char *group, const char *mode);
void run_fallback_control(const char *root);
void run_resident(const char *root, const char *state);
void run_unseen(const char *root, const char *tree, int repeats);
void run_catchup(const char *root);
void run_matrix(const char *root);
void run_corpus(const char *root, long files);
void run_churn(const char *root);
void run_bench(const char *root, const char *mode, const char *cache);
void run_ids(const char *root, const char *label);
#endif
