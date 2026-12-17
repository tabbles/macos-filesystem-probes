// A. File identity, namespace policy and binding an action to the intended object.
#include "probe.h"
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <unistd.h>

static int excl(int from_dir, const char *from, int to_dir, const char *to) {
    return renameatx_np(from_dir, from, to_dir, to, RENAME_EXCL) == 0 ? 0 : errno;
}
// Exact bytes of the only entry in a directory, as hex.
static void stored_name(int dir, char *hex, size_t cap) {
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY);
    DIR *d = fdopendir(fd);
    must(d != NULL, "fdopendir");
    hex[0] = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        size_t at = 0;
        for (const unsigned char *p = (void *)e->d_name; *p && at + 3 < cap; p++)
            at += (size_t)snprintf(hex + at, cap - at, "%02x", *p);
    }
    closedir(d);
}

static void volume_policy(const char *root, int dir, bool insensitive) {
    struct statfs fs;
    must(statfs(root, &fs) == 0, "statfs");
    make_file(dir, "CaseProbe", "x");
    bool folds = exists(dir, "caseprobe");
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES };
    struct __attribute__((packed, aligned(4))) { uint32_t len; vol_capabilities_attr_t caps; } buf;
    must(getattrlist(root, &al, &buf, sizeof buf, 0) == 0, "volume capabilities");
#define CAP(set, bit) ((buf.caps.valid[set] & (bit)) ? ((buf.caps.capabilities[set] & (bit)) ? "true" : "false") : "null")
    enum { F = VOL_CAPABILITIES_FORMAT, I = VOL_CAPABILITIES_INTERFACES };
    check(!strcmp(fs.f_fstypename, "apfs") && folds == insensitive, "A.volume.policy",
          "\"type\":\"%s\",\"folds_case\":%s,\"pathconf_case_sensitive\":%ld,\"persistent_object_ids\":%s,"
          "\"ids_64bit\":%s,\"path_from_id\":%s,\"document_id\":%s,\"write_generation\":%s,\"hardlinks\":%s,"
          "\"rename_excl\":%s,\"rename_swap\":%s,\"clone\":%s,\"flock\":%s,\"xattr\":%s",
          fs.f_fstypename, folds ? "true" : "false", pathconf(root, _PC_CASE_SENSITIVE),
          CAP(F, VOL_CAP_FMT_PERSISTENTOBJECTIDS), CAP(F, VOL_CAP_FMT_64BIT_OBJECT_IDS),
          CAP(F, VOL_CAP_FMT_PATH_FROM_ID), CAP(F, VOL_CAP_FMT_DOCUMENT_ID),
          CAP(F, VOL_CAP_FMT_WRITE_GENERATION_COUNT), CAP(F, VOL_CAP_FMT_HARDLINKS),
          CAP(I, VOL_CAP_INT_RENAME_EXCL), CAP(I, VOL_CAP_INT_RENAME_SWAP), CAP(I, VOL_CAP_INT_CLONE),
          CAP(I, VOL_CAP_INT_FLOCK), CAP(I, VOL_CAP_INT_EXTENDED_ATTR));
}

static void observations(int dir) {
    make_file(dir, "seen", "x");
    struct stat p = look(dir, "seen"), f, again;
    int fd = openat(dir, "seen", O_RDONLY | O_NOFOLLOW);
    must(fd >= 0 && fstat(fd, &f) == 0, "open seen");
    bool stable = true;
    for (int i = 0; i < 200; i++) { again = look(dir, "seen"); stable &= same_file(&p, &again) && again.st_gen == p.st_gen; }
    check(same_file(&p, &f) && p.st_nlink == f.st_nlink && stable, "A.identity.path-vs-fd",
          "\"repeats\":200,\"links\":%d,\"st_gen\":%u,\"birth_has_ns\":%s", p.st_nlink, p.st_gen,
          p.st_birthtimespec.tv_nsec ? "true" : "false");
    close(fd);
}

static void renames(int dir) {
    int other = open_dir(dir, "other");
    make_file(dir, "a", "a");
    struct stat a = look(dir, "a"), after;
    must(excl(dir, "a", dir, "b") == 0, "same-folder rename");
    after = look(dir, "b");
    check(same_file(&a, &after) && !exists(dir, "a"), "A.rename.same-folder", "\"id_kept\":true");
    must(excl(dir, "b", other, "c") == 0, "cross-parent rename");
    after = look(other, "c");
    check(same_file(&a, &after) && !exists(dir, "b"), "A.rename.cross-parent", "\"id_kept\":true");

    make_file(dir, "taken", "taken");
    struct stat taken = look(dir, "taken"), taken2;
    int e = excl(other, "c", dir, "taken");
    after = look(other, "c"); taken2 = look(dir, "taken");
    check(e == EEXIST && same_file(&a, &after) && same_file(&taken, &taken2), "A.rename.exclusive-occupied",
          "\"errno\":%d,\"both_untouched\":true", e);
    must(renameat(other, "c", dir, "taken") == 0, "plain rename over");
    after = look(dir, "taken");
    check(same_file(&a, &after), "A.rename.plain-replaces", "\"destination_lost\":true");

    make_file(dir, "s1", "1"); make_file(dir, "s2", "2");
    struct stat s1 = look(dir, "s1"), s2 = look(dir, "s2"), n1, n2;
    int rc = renameatx_np(dir, "s1", dir, "s2", RENAME_SWAP) == 0 ? 0 : errno;
    n1 = look(dir, "s1"); n2 = look(dir, "s2");
    check(rc == 0 && same_file(&s1, &n2) && same_file(&s2, &n1), "A.rename.swap", "\"errno\":%d", rc);
    close(other);
}

static void replacement(int dir) {
    make_file(dir, "r", "one");
    struct stat old = look(dir, "r"), now;
    must(unlinkat(dir, "r", 0) == 0, "unlink");
    make_file(dir, "r", "two");
    now = look(dir, "r");
    check(!same_file(&old, &now), "A.replace.same-path", "\"id_reused\":%s,\"birth_differs\":%s",
          old.st_ino == now.st_ino ? "true" : "false",
          old.st_birthtimespec.tv_nsec != now.st_birthtimespec.tv_nsec ? "true" : "false");
    old = now;
    must(unlinkat(dir, "r", 0) == 0, "unlink");
    make_file(dir, "r-elsewhere", "three");
    now = look(dir, "r-elsewhere");
    check(!same_file(&old, &now), "A.replace.other-path", "\"id_reused\":%s",
          old.st_ino == now.st_ino ? "true" : "false");

    // The way many editors save: a new file renamed over the old one.
    make_file(dir, "doc", "v1");
    int fd = openat(dir, "doc", O_RDWR | O_NOFOLLOW);
    must(fd >= 0 && fsetxattr(fd, TAG_XATTR, "t", 1, 0, 0) == 0, "tag doc");
    old = look(dir, "doc");
    make_file(dir, "doc.tmp", "v2");
    must(renameat(dir, "doc.tmp", dir, "doc") == 0, "save by rename");
    now = look(dir, "doc");
    int nfd = openat(dir, "doc", O_RDONLY | O_NOFOLLOW);
    ssize_t size = fgetxattr(nfd, TAG_XATTR, NULL, 0, 0, 0);
    check(!same_file(&old, &now) && size < 0 && errno == ENOATTR, "A.replace.save-by-rename",
          "\"id_changed\":true,\"xattr_lost\":true");
    close(fd); close(nfd);
}

static void id_reuse(int dir) {
    enum { N = 3000 };
    uint64_t first = 0, last = 0, backwards = 0, repeats = 0, max_step = 0;
    for (int i = 0; i < N; i++) {
        make_file(dir, "again", "");
        uint64_t id = look(dir, "again").st_ino;
        if (!i) first = id;
        else {
            repeats += id == first || id == last;
            if (id <= last) backwards++;
            else if (id - last > max_step) max_step = id - last;
        }
        last = id;
        must(unlinkat(dir, "again", 0) == 0, "unlink again");
    }
    report("A.identity.reuse-attempt", "observed",
           "\"attempts\":%d,\"reused\":%llu,\"not_increasing\":%llu,\"max_step\":%llu,\"bounded\":true",
           N, repeats, backwards, max_step);
}

static void hard_links(int dir, const uuid_t vol) {
    make_file(dir, "h1", "h");
    must(linkat(dir, "h1", dir, "h2", 0) == 0, "link");
    struct stat a = look(dir, "h1"), b = look(dir, "h2");
    uint64_t l1 = 0, l2 = 0, x;
    bool got = extended(dir, "h1", &l1, &x) && extended(dir, "h2", &l2, &x);
    check(same_file(&a, &b) && a.st_nlink == 2, "A.hardlink.shared-object",
          "\"links\":%d,\"linkid_valid\":%s,\"linkid_distinguishes_paths\":%s,\"linkid_equals_file_id\":[%s,%s]",
          a.st_nlink, got ? "true" : "false", got && l1 != l2 ? "true" : "false",
          l1 == a.st_ino ? "true" : "false", l2 == a.st_ino ? "true" : "false");
    // The object is right through either path, so path choice needs its own check.
    object_id cached = object_of(&a, vol), live = object_of(&b, vol);
    issued_ref ref;
    check(ref_issue(1, 1, &cached, &live, &ref) == REF_OK && ref_check(1, &ref, &live) == REF_OK,
          "A.hardlink.reference-does-not-select-path", "\"accepted_through_other_alias\":true");
    must(unlinkat(dir, "h1", 0) == 0, "unlink alias");
    b = look(dir, "h2");
    check(same_file(&a, &b) && b.st_nlink == 1, "A.hardlink.survivor", "\"links\":%d", b.st_nlink);
}

static void symlinks(int dir) {
    int real = open_dir(dir, "real");
    make_file(real, "target", "t");
    must(symlinkat("real/target", dir, "link") == 0 && symlinkat("real", dir, "dirlink") == 0, "symlink");
    int e1 = openat(dir, "link", O_RDONLY | O_NOFOLLOW) < 0 ? errno : 0;
    int through = openat(dir, "dirlink/target", O_RDONLY | O_NOFOLLOW);
    int e2 = openat(dir, "dirlink/target", O_RDONLY | O_NOFOLLOW_ANY) < 0 ? errno : 0;
    check(e1 == ELOOP && through >= 0 && e2 == ELOOP, "A.symlink.rejected",
          "\"final_component_errno\":%d,\"nofollow_allows_parent_symlink\":%s,\"nofollow_any_errno\":%d",
          e1, through >= 0 ? "true" : "false", e2);
    close(through); close(real);
}

static void names(int dir, bool insensitive) {
    int c = open_dir(dir, "case");
    char hex[600];
    make_file(c, "name", "n");
    struct stat before = look(c, "name"), after;
    int e = excl(c, "name", c, "NAME");
    stored_name(c, hex, sizeof hex);
    bool changed = !strcmp(hex, "4e414d45");
    int plain = 0;
    if (!changed) { plain = renameat(c, "name", c, "NAME") == 0 ? 0 : errno; stored_name(c, hex, sizeof hex); }
    after = look(c, "NAME");
    check(same_file(&before, &after) && !strcmp(hex, "4e414d45"), "A.names.case-only-rename",
          "\"exclusive_errno\":%d,\"exclusive_changed_spelling\":%s,\"plain_rename_errno\":%d",
          e, changed ? "true" : "false", plain);
    int second = openat(c, "name", O_CREAT | O_EXCL | O_WRONLY, 0644);
    e = second < 0 ? errno : 0;
    check(insensitive ? e == EEXIST : e == 0, "A.names.case-variant-create", "\"errno\":%d", e);
    if (!insensitive) {
        e = excl(c, "name", c, "NAME");
        check(e == EEXIST, "A.names.case-rename-onto-sibling", "\"errno\":%d", e);
    }
    if (second >= 0) close(second);

    static const struct { const char *id, *stored, *lookup; } pairs[] = {
        { "nfc-vs-nfd", "\xc3\xa9", "e\xcc\x81" }, { "nfd-vs-nfc", "e\xcc\x81", "\xc3\xa9" },
        { "accent-case", "\xc3\xa9", "\xc3\x89" }, { "sharp-s-vs-ss", "\xc3\x9f", "ss" },
        { "long-s-vs-s", "\xc5\xbf", "s" }, { "kelvin-vs-k", "\xe2\x84\xaa", "k" },
        { "dotless-i-vs-i", "\xc4\xb1", "i" }, { "ligature-fi", "\xef\xac\x81", "fi" },
        { "greek-final-sigma", "\xcf\x82", "\xcf\x83" },
    };
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; i++) {
        char sub[32]; snprintf(sub, sizeof sub, "u%zu", i);
        int u = open_dir(dir, sub);
        make_file(u, pairs[i].stored, "u");
        char want[64] = ""; size_t at = 0;
        for (const unsigned char *p = (void *)pairs[i].stored; *p; p++) at += (size_t)snprintf(want + at, sizeof want - at, "%02x", *p);
        stored_name(u, hex, sizeof hex);
        bool match = exists(u, pairs[i].lookup);
        if (i < 2) check(match && !strcmp(hex, want), "A.names.normalization",
                         "\"pair\":\"%s\",\"equivalent\":%s,\"bytes_preserved\":true", pairs[i].id, match ? "true" : "false");
        else report("A.names.folding", "observed", "\"pair\":\"%s\",\"equivalent\":%s,\"bytes_preserved\":%s",
                    pairs[i].id, match ? "true" : "false", !strcmp(hex, want) ? "true" : "false");
        close(u);
    }
    int s = open_dir(dir, "special");
    make_file(s, "colon:back\\slash", "s");
    int bad = openat(s, "bad\xff", O_CREAT | O_EXCL | O_WRONLY, 0644);
    e = bad < 0 ? errno : 0;
    report("A.names.special", "observed", "\"colon_and_backslash\":true,\"invalid_utf8_errno\":%d", e);
    if (bad >= 0) close(bad);
    close(s); close(c);
}

static void references(int dir, const uuid_t vol) {
    issued_ref ref, none;
    make_file(dir, "ref", "1");
    struct stat st = look(dir, "ref");
    object_id cached = object_of(&st, vol), live = cached;
    must(ref_issue(1, 1, &cached, &live, &ref) == REF_OK, "issue");
    must(excl(dir, "ref", dir, "ref-moved") == 0, "rename");
    st = look(dir, "ref-moved"); live = object_of(&st, vol);
    check(ref_check(1, &ref, &live) == REF_OK, "A.reference.live-rename-accepted", "\"accepted\":true");
    check(ref_check(2, &ref, &live) == REF_STALE_EPOCH, "A.reference.epoch-invalidation", "\"rejected\":true");

    // Replaced after issuance, then a second issuance from the still-stale row.
    must(unlinkat(dir, "ref-moved", 0) == 0, "unlink"); make_file(dir, "ref-moved", "2");
    st = look(dir, "ref-moved"); live = object_of(&st, vol);
    check(ref_check(1, &ref, &live) == REF_REPLACED, "A.reference.replaced-after-issue", "\"rejected\":true");
    check(ref_issue(1, 1, &cached, &live, &none) == REF_ROW_STALE, "A.reference.replaced-before-issue", "\"rejected\":true");
    // Negative control: a bare path, or an ID read only at issuance, binds the wrong object.
    check(ref_issue(1, 1, &live, &live, &none) == REF_OK, "A.reference.negative-on-demand-issue",
          "\"binds_replacement\":true");
    object_id collision = live; collision.file_id = cached.file_id;
    check(collision.file_id == ref.object.file_id && ref_check(1, &ref, &collision) == REF_REPLACED,
          "A.reference.model-id-collision", "\"model\":true,\"bare_id_accepts\":true,\"birth_time_rejects\":true");
}

static void action_binding(int dir) {
    make_file(dir, "act", "intended"); make_file(dir, "imp", "impostor");
    struct stat intended = look(dir, "act"), impostor = look(dir, "imp"), st;
    int fd = openat(dir, "act", O_RDWR | O_NOFOLLOW);
    must(fd >= 0 && fstat(fd, &st) == 0 && same_file(&st, &intended), "pin");
    must(renameat(dir, "imp", dir, "act") == 0, "replace");
    must(fsetxattr(fd, TAG_XATTR, "v", 1, 0, 0) == 0, "write pinned");
    int now = openat(dir, "act", O_RDONLY | O_NOFOLLOW);
    bool untouched = fgetxattr(now, TAG_XATTR, NULL, 0, 0, 0) < 0 && errno == ENOATTR;
    st = look(dir, "act");
    must(fstat(fd, &intended) == 0, "fstat pinned");
    check(untouched && same_file(&st, &impostor) && intended.st_nlink == 0, "A.action.descriptor-write-stays-bound",
          "\"replacement_untouched\":true,\"pinned_links\":%d,\"path_recheck_detects\":true", intended.st_nlink);
    close(fd); close(now);

    // Check, then lose the race, then rename. EXCL protects only the destination.
    make_file(dir, "src", "intended"); make_file(dir, "src-imp", "impostor");
    struct stat want = look(dir, "src");
    fd = openat(dir, "src", O_RDONLY | O_NOFOLLOW);
    must(renameat(dir, "src-imp", dir, "src") == 0, "race");
    int e = excl(dir, "src", dir, "dst");
    st = look(dir, "dst");
    check(e == 0 && !same_file(&st, &want), "A.action.rename-source-race",
          "\"exclusive_rename_moved_wrong_object\":true,\"detected_after\":true,\"prevented\":false");
    close(fd);
}

static void by_id(const char *root, int dir) {
    struct statfs fs; char path[PATH_MAX];
    must(statfs(root, &fs) == 0, "statfs");
    make_file(dir, "byid", "x");
    uint64_t id = look(dir, "byid").st_ino;
    must(excl(dir, "byid", dir, "byid-moved") == 0, "rename");
    ssize_t n = fsgetpath(path, sizeof path, &fs.f_fsid, id);
    bool found = n > 0 && strlen(path) > 11 && !strcmp(path + strlen(path) - 11, "/byid-moved");
    must(unlinkat(dir, "byid-moved", 0) == 0, "unlink");
    int gone = fsgetpath(path, sizeof path, &fs.f_fsid, id) < 0 ? errno : 0;
    make_file(dir, "byid-moved", "y");
    int replaced = fsgetpath(path, sizeof path, &fs.f_fsid, id) < 0 ? errno : 0;
    check(found && gone == ENOENT && replaced == ENOENT, "A.identity.path-from-id",
          "\"resolves_after_rename\":%s,\"after_delete_errno\":%d,\"after_replacement_errno\":%d",
          found ? "true" : "false", gone, replaced);
}

static void birth_time(int dir) {
    make_file(dir, "orig", "x");
    int fd = openat(dir, "orig", O_RDONLY);
    must(fsetxattr(fd, TAG_XATTR, "t", 1, 0, 0) == 0, "tag");
    must(clonefileat(dir, "orig", dir, "clone", CLONE_NOFOLLOW) == 0, "clone");
    struct stat a = look(dir, "orig"), b = look(dir, "clone");
    int cfd = openat(dir, "clone", O_RDONLY);
    report("A.identity.clone", "observed", "\"new_id\":%s,\"birth_copied\":%s,\"xattr_copied\":%s",
           a.st_ino != b.st_ino ? "true" : "false",
           a.st_birthtimespec.tv_sec == b.st_birthtimespec.tv_sec && a.st_birthtimespec.tv_nsec == b.st_birthtimespec.tv_nsec ? "true" : "false",
           fgetxattr(cfd, TAG_XATTR, NULL, 0, 0, 0) == 1 ? "true" : "false");
    close(cfd);
    // Birth time is ordinary writable metadata: any program may change it.
    struct timeval old[2] = { { 1000000000, 0 }, { 1000000000, 0 } };
    must(futimes(fd, old) == 0, "futimes");
    struct stat c = look(dir, "orig");
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME };
    struct timespec ts = { 1234567890, 5 };
    int e = fsetattrlist(fd, &al, &ts, sizeof ts, 0) == 0 ? 0 : errno;
    struct stat d = look(dir, "orig");
    check(a.st_ino == d.st_ino, "A.identity.birth-time-mutable",
          "\"old_mtime_moves_birth\":%s,\"setattrlist_errno\":%d,\"setattrlist_moves_birth\":%s,\"id_kept\":true",
          c.st_birthtimespec.tv_sec != a.st_birthtimespec.tv_sec ? "true" : "false", e,
          d.st_birthtimespec.tv_sec == 1234567890 ? "true" : "false");
    close(fd);
}

void run_identity(const char *root, bool insensitive) {
    int top = open(root, O_RDONLY | O_DIRECTORY);
    must(top >= 0, root);
    int dir = open_dir(top, "identity");
    uuid_t vol;
    volume_uuid(root, vol);
    volume_policy(root, dir, insensitive);
    observations(dir);
    renames(dir);
    replacement(dir);
    id_reuse(dir);
    hard_links(dir, vol);
    symlinks(dir);
    names(dir, insensitive);
    references(dir, vol);
    action_binding(dir);
    by_id(root, dir);
    birth_time(dir);
    close(dir); close(top);
}

// Same volume before and after detach and attach, in separate processes.
typedef struct { uuid_t vol; dev_t dev; ino_t ino, next; struct timespec birth; fsid_t fsid; uint64_t link; } saved_id;
void run_remount(const char *root, const char *state, bool save) {
    int top = open(root, O_RDONLY | O_DIRECTORY);
    must(top >= 0, root);
    saved_id s = {0}, old; struct statfs fs; uint64_t ext;
    if (save) make_file(top, "kept", "k");
    struct stat st = look(top, "kept");
    must(statfs(root, &fs) == 0 && extended(top, "kept", &s.link, &ext), "remount state");
    volume_uuid(root, s.vol);
    s.dev = st.st_dev; s.ino = st.st_ino; s.birth = st.st_birthtimespec; s.fsid = fs.f_fsid;
    if (save) {
        make_file(top, "last", "l"); s.next = look(top, "last").st_ino;
        must(unlinkat(top, "last", 0) == 0, "unlink last");
        FILE *f = fopen(state, "wb");
        must(f && fwrite(&s, sizeof s, 1, f) == 1 && fclose(f) == 0, state);
        return;
    }
    FILE *f = fopen(state, "rb");
    must(f && fread(&old, sizeof old, 1, f) == 1, state);
    fclose(f);
    make_file(top, "after-remount", "n");
    uint64_t fresh = look(top, "after-remount").st_ino;
    check(!uuid_compare(old.vol, s.vol) && old.ino == s.ino && old.birth.tv_sec == s.birth.tv_sec &&
          old.birth.tv_nsec == s.birth.tv_nsec && fresh != old.next, "A.identity.remount",
          "\"volume_uuid_kept\":true,\"file_id_kept\":true,\"birth_kept\":true,\"st_dev_kept\":%s,\"fsid_kept\":%s,"
          "\"linkid_kept\":%s,\"last_deleted_id_reused\":false,\"new_id_greater\":%s",
          old.dev == s.dev ? "true" : "false", !memcmp(&old.fsid, &s.fsid, sizeof s.fsid) ? "true" : "false",
          old.link == s.link ? "true" : "false", fresh > old.next ? "true" : "false");
    close(top);
}
