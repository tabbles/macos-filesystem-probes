// A. A reference to a file, from the index that issues it to the descriptor that carries the write.
// Identity is the volume UUID and the 64-bit file ID. Birth time takes no part.
#include "probe.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/xattr.h>
#include <unistd.h>

#define YES(x) ((x) ? "true" : "false")
static const char *const said[] = { "accepted", "stale-epoch", "replaced", "row-stale", "unqualified" };

typedef struct { const char *path; int dir; const char *with; } swap;   // put `with` at the path, between check and write
typedef struct { ref_status status; bool written, same_descriptor; object_id seen; } outcome;

// One descriptor from start to end: opened, identified, written and read back. Nothing uses the path again.
static outcome edit(int dir, const char *name, uint64_t epoch, const issued_ref *ref, const char *value, const swap *race) {
    outcome r = { .status = REF_REPLACED }; struct stat st, end; struct statfs fs; uuid_t volume; uint32_t valid, caps; char back[128];
    int fd = openat(dir, name, O_RDWR | O_NOFOLLOW | O_NONBLOCK);
    must(fd >= 0 && fstat(fd, &st) == 0 && fstatfs(fd, &fs) == 0, name);
    struct stat holder; must(S_ISREG(st.st_mode) && stat(fs.f_mntonname, &holder) == 0 && holder.st_dev == st.st_dev, "regular file on its own volume");
    if (volume_support(fs.f_mntonname, &valid, &caps) != ID_QUALIFIED) { close(fd); r.status = REF_UNQUALIFIED; return r; }
    volume_uuid(fs.f_mntonname, volume); r.seen = object_of(&st, volume);
    r.status = ref_check(epoch, ref, &r.seen);
    if (r.status == REF_OK) {
        if (race) must(renameat(race->dir, race->with, dir, name) == 0, "swap");
        size_t n = strlen(value);
        r.written = fsetxattr(fd, TAG_XATTR, value, n, 0, 0) == 0 && fgetxattr(fd, TAG_XATTR, back, sizeof back, 0, 0) == (ssize_t)n && !memcmp(back, value, n);
        r.same_descriptor = fstat(fd, &end) == 0 && same_file(&st, &end);
    }
    close(fd);
    return r;
}
static bool tag_is(int dir, const char *name, const char *value) {   // NULL: none
    char back[128]; int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW); must(fd >= 0, name);
    ssize_t n = fgetxattr(fd, TAG_XATTR, back, sizeof back, 0, 0); int e = errno; close(fd);
    return value ? n == (ssize_t)strlen(value) && !memcmp(back, value, (size_t)n) : n < 0 && e == ENOATTR;
}
static bool untouched(int dir, const char *name, const struct stat *before) {
    struct stat now = look(dir, name);
    return same_file(before, &now) && !memcmp(&before->st_ctimespec, &now.st_ctimespec, sizeof now.st_ctimespec) &&
           !memcmp(&before->st_mtimespec, &now.st_mtimespec, sizeof now.st_mtimespec) && before->st_size == now.st_size && tag_is(dir, name, NULL);
}
static object_id row_of(int dir, const char *name, const uuid_t volume) { struct stat st = look(dir, name); return object_of(&st, volume); }
static void replace_file(int dir, const char *name) {
    make_file(dir, "new", "replacement"); must(renameat(dir, "new", dir, name) == 0, "replace");
}

void run_reference(const char *root) {
    enum { EPOCH = 7 };
    uuid_t vol; uint32_t valid, caps; id_support support = volume_support(root, &valid, &caps); issued_ref ref, none;
    volume_uuid(root, vol);
    check(support == ID_QUALIFIED && !uuid_is_null(vol), "A.reference.capability", "\"path_from_id\":{\"valid\":%s,\"set\":%s},\"persistent_object_ids\":{\"valid\":%s,\"set\":%s},"
          "\"ids_64bit\":{\"valid\":%s,\"set\":%s},\"volume_uuid_bytes\":16,\"file_id_bytes\":8",
          YES(valid & VOL_CAP_FMT_PATH_FROM_ID), YES(caps & VOL_CAP_FMT_PATH_FROM_ID), YES(valid & VOL_CAP_FMT_PERSISTENTOBJECTIDS), YES(caps & VOL_CAP_FMT_PERSISTENTOBJECTIDS),
          YES(valid & VOL_CAP_FMT_64BIT_OBJECT_IDS), YES(caps & VOL_CAP_FMT_64BIT_OBJECT_IDS));
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    int d = open_dir(top, "reference");

    // The same object with another birth time.
    make_file(d, "birth", "x"); object_id row = row_of(d, "birth", vol), live = row;
    must(ref_issue(support, EPOCH, 1, &row, &live, &ref) == REF_OK, "issue");
    struct stat before = look(d, "birth"), after; int fd = openat(d, "birth", O_RDWR);
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME }; struct timespec old = { 1234567890, 5 };
    must(fsetattrlist(fd, &al, &old, sizeof old, 0) == 0, "set birth time"); close(fd);
    after = look(d, "birth");
    bool moved = after.st_birthtimespec.tv_sec == 1234567890 && before.st_birthtimespec.tv_sec != 1234567890;
    outcome r = edit(d, "birth", EPOCH, &ref, "after-birth-change", NULL);
    check(moved && same_file(&before, &after) && r.status == REF_OK && r.written && r.same_descriptor && tag_is(d, "birth", "after-birth-change"),
          "A.reference.birth-change-keeps-identity", "\"birth_changed\":%s,\"reference\":\"%s\",\"exact_readback\":%s,\"same_descriptor\":%s,\"user_is_root\":%s",
          YES(moved), said[r.status], YES(r.written), YES(r.same_descriptor), YES(geteuid() == 0));

    // Proof that check and write share the descriptor: the path is swapped in between.
    make_file(d, "pinned", "x"); make_file(d, "impostor", "y"); must(linkat(d, "pinned", d, "pinned-elsewhere", 0) == 0, "second name");
    struct stat impostor = look(d, "impostor"); row = row_of(d, "pinned", vol); must(ref_issue(support, EPOCH, 2, &row, &row, &ref) == REF_OK, "issue");
    swap race = { .dir = d, .with = "impostor" }; r = edit(d, "pinned", EPOCH, &ref, "pinned-value", &race);
    struct stat now = look(d, "pinned");
    check(r.status == REF_OK && r.written && same_file(&now, &impostor) && tag_is(d, "pinned", NULL) && tag_is(d, "pinned-elsewhere", "pinned-value"),
          "A.reference.check-and-write-share-descriptor", "\"path_swapped_between\":true,\"intended_written\":%s,\"impostor_untouched\":%s", YES(tag_is(d, "pinned-elsewhere", "pinned-value")), YES(tag_is(d, "pinned", NULL)));

    // Replaced before the reference was issued: the row still holds the old ID.
    make_file(d, "early", "1"); row = row_of(d, "early", vol); replace_file(d, "early"); live = row_of(d, "early", vol);
    struct stat kept = look(d, "early"); ref_status s = ref_issue(support, EPOCH, 3, &row, &live, &none);
    check(s == REF_ROW_STALE && untouched(d, "early", &kept), "A.reference.replaced-before-issue", "\"reference\":\"%s\",\"replacement_untouched\":true", said[s]);
    check(ref_issue(support, EPOCH, 3, &live, &live, &none) == REF_OK, "A.reference.negative-on-demand-issue", "\"binds_replacement\":true");

    // Replaced after it was issued. Then the index catches up, and the old result is still on screen.
    make_file(d, "late", "1"); row = row_of(d, "late", vol); must(ref_issue(support, EPOCH, 4, &row, &row, &ref) == REF_OK, "issue");
    replace_file(d, "late"); kept = look(d, "late"); r = edit(d, "late", EPOCH, &ref, "wrong", NULL);
    check(r.status == REF_REPLACED && !r.written && untouched(d, "late", &kept), "A.reference.replaced-after-issue", "\"reference\":\"%s\",\"replacement_untouched\":true", said[r.status]);
    row = row_of(d, "late", vol); r = edit(d, "late", EPOCH, &ref, "wrong", NULL);      // same row number, new object
    bool refused = r.status == REF_REPLACED && !r.written && untouched(d, "late", &kept); issued_ref fresh;
    must(ref_issue(support, EPOCH, 4, &row, &row, &fresh) == REF_OK, "issue again"); outcome r2 = edit(d, "late", EPOCH, &fresh, "right", NULL);
    check(refused && r2.status == REF_OK && r2.written && tag_is(d, "late", "right"), "A.reference.stale-result-after-reconcile",
          "\"old_result\":\"%s\",\"replacement_untouched\":%s,\"refreshed_result\":\"%s\",\"written\":%s", said[r.status], YES(refused), said[r2.status], YES(r2.written));

    // A clone copies birth time and attributes. Only the ID tells it apart.
    make_file(d, "original", "1"); row = row_of(d, "original", vol); must(ref_issue(support, EPOCH, 5, &row, &row, &ref) == REF_OK, "issue");
    struct stat first = look(d, "original"); must(clonefileat(d, "original", d, "clone", CLONE_NOFOLLOW) == 0 && renameat(d, "clone", d, "original") == 0, "clone over");
    kept = look(d, "original"); r = edit(d, "original", EPOCH, &ref, "wrong", NULL);
    check(r.status == REF_REPLACED && untouched(d, "original", &kept), "A.reference.clone-with-same-birth", "\"birth_equal\":%s,\"reference\":\"%s\",\"replacement_untouched\":true",
          YES(!memcmp(&first.st_birthtimespec, &kept.st_birthtimespec, sizeof kept.st_birthtimespec)), said[r.status]);

    // The same object under another name, and the same object from an older index or another volume.
    make_file(d, "name", "1"); row = row_of(d, "name", vol); must(ref_issue(support, EPOCH, 6, &row, &row, &ref) == REF_OK, "issue");
    must(renameatx_np(d, "name", d, "renamed", RENAME_EXCL) == 0, "rename"); kept = look(d, "renamed");
    r = edit(d, "renamed", EPOCH + 1, &ref, "wrong", NULL);
    check(r.status == REF_STALE_EPOCH && untouched(d, "renamed", &kept), "A.reference.old-epoch", "\"reference\":\"%s\",\"file_untouched\":true", said[r.status]);
    issued_ref elsewhere = ref; elsewhere.object.volume[12] ^= 1; r = edit(d, "renamed", EPOCH, &elsewhere, "wrong", NULL);
    check(r.status == REF_REPLACED && untouched(d, "renamed", &kept), "A.reference.other-volume", "\"injected\":true,\"uuid_bits_changed\":1,\"reference\":\"%s\",\"file_untouched\":true", said[r.status]);
    r = edit(d, "renamed", EPOCH, &ref, "followed", NULL);
    check(r.status == REF_OK && r.written && tag_is(d, "renamed", "followed"), "A.reference.rename-accepted", "\"reference\":\"%s\",\"written\":%s", said[r.status], YES(r.written));

    // Capabilities that say no, or say nothing.
    uint32_t need = VOL_CAP_FMT_PATH_FROM_ID;
    id_support no = id_qualify(valid, caps & ~need, need), silent = id_qualify(valid & ~need, caps, need);
    check(no == ID_UNSUPPORTED && silent == ID_UNCERTAIN && ref_issue(no, EPOCH, 7, &row, &row, &none) == REF_UNQUALIFIED && ref_issue(silent, EPOCH, 7, &row, &row, &none) == REF_UNQUALIFIED,
          "A.reference.refuses-unqualified", "\"injected\":true,\"capability_off\":\"refused\",\"capability_not_valid\":\"refused\"");
    object_id twin = row;                                    // model: a full collision cannot be told apart
    check(ref_check(EPOCH, &ref, &twin) == REF_OK, "A.reference.model-full-collision", "\"model\":true,\"accepted\":true");
    close(d); close(top);
}
