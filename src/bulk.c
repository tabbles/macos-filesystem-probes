// D. Bulk metadata and finding tags.  E. Native ID distribution and layout cost.
#include "probe.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/resource.h>
#include <sys/vnode.h>
#include <sys/xattr.h>
#include <unistd.h>

#define NO_XATTRS 0x2                                        // EF_NO_XATTRS, sys/stat.h

// Fixed-size attributes in the order getattrlist(2) packs them.
enum { CMN, DIRA, FILEA, EXT };
enum { DEVID, FSID, OBJTYPE, OBJID, PERMID, PAROBJID, CRTIME, MODTIME, CHGTIME, ACCTIME, OWNERID, GRPID, ACCESSMASK, FLAGS,
       GENCOUNT, DOCID, USERACCESS, FILEID, PARENTID, ADDEDTIME, DLINKS, DENTRIES, DMOUNT, FLINKS, TOTALSIZE, ALLOCSIZE,
       DATALENGTH, PRIVATESIZE, LINKID, CLONEID, EXTFLAGS, RECGEN, CLONEREF, ATTRS };
static const struct { const char *name; int group; uint32_t bit; uint8_t size; } A[ATTRS] = {
    [DEVID] = { "CMN_DEVID", CMN, ATTR_CMN_DEVID, 4 }, [FSID] = { "CMN_FSID", CMN, ATTR_CMN_FSID, 8 },
    [OBJTYPE] = { "CMN_OBJTYPE", CMN, ATTR_CMN_OBJTYPE, 4 }, [OBJID] = { "CMN_OBJID", CMN, ATTR_CMN_OBJID, 8 },
    [PERMID] = { "CMN_OBJPERMANENTID", CMN, ATTR_CMN_OBJPERMANENTID, 8 }, [PAROBJID] = { "CMN_PAROBJID", CMN, ATTR_CMN_PAROBJID, 8 },
    [CRTIME] = { "CMN_CRTIME", CMN, ATTR_CMN_CRTIME, 16 }, [MODTIME] = { "CMN_MODTIME", CMN, ATTR_CMN_MODTIME, 16 },
    [CHGTIME] = { "CMN_CHGTIME", CMN, ATTR_CMN_CHGTIME, 16 }, [ACCTIME] = { "CMN_ACCTIME", CMN, ATTR_CMN_ACCTIME, 16 },
    [OWNERID] = { "CMN_OWNERID", CMN, ATTR_CMN_OWNERID, 4 }, [GRPID] = { "CMN_GRPID", CMN, ATTR_CMN_GRPID, 4 },
    [ACCESSMASK] = { "CMN_ACCESSMASK", CMN, ATTR_CMN_ACCESSMASK, 4 }, [FLAGS] = { "CMN_FLAGS", CMN, ATTR_CMN_FLAGS, 4 },
    [GENCOUNT] = { "CMN_GEN_COUNT", CMN, ATTR_CMN_GEN_COUNT, 4 }, [DOCID] = { "CMN_DOCUMENT_ID", CMN, ATTR_CMN_DOCUMENT_ID, 4 },
    [USERACCESS] = { "CMN_USERACCESS", CMN, ATTR_CMN_USERACCESS, 4 }, [FILEID] = { "CMN_FILEID", CMN, ATTR_CMN_FILEID, 8 },
    [PARENTID] = { "CMN_PARENTID", CMN, ATTR_CMN_PARENTID, 8 }, [ADDEDTIME] = { "CMN_ADDEDTIME", CMN, ATTR_CMN_ADDEDTIME, 16 },
    [DLINKS] = { "DIR_LINKCOUNT", DIRA, ATTR_DIR_LINKCOUNT, 4 }, [DENTRIES] = { "DIR_ENTRYCOUNT", DIRA, ATTR_DIR_ENTRYCOUNT, 4 },
    [DMOUNT] = { "DIR_MOUNTSTATUS", DIRA, ATTR_DIR_MOUNTSTATUS, 4 }, [FLINKS] = { "FILE_LINKCOUNT", FILEA, ATTR_FILE_LINKCOUNT, 4 },
    [TOTALSIZE] = { "FILE_TOTALSIZE", FILEA, ATTR_FILE_TOTALSIZE, 8 }, [ALLOCSIZE] = { "FILE_ALLOCSIZE", FILEA, ATTR_FILE_ALLOCSIZE, 8 },
    [DATALENGTH] = { "FILE_DATALENGTH", FILEA, ATTR_FILE_DATALENGTH, 8 }, [PRIVATESIZE] = { "CMNEXT_PRIVATESIZE", EXT, ATTR_CMNEXT_PRIVATESIZE, 8 },
    [LINKID] = { "CMNEXT_LINKID", EXT, ATTR_CMNEXT_LINKID, 8 }, [CLONEID] = { "CMNEXT_CLONEID", EXT, ATTR_CMNEXT_CLONEID, 8 },
    [EXTFLAGS] = { "CMNEXT_EXT_FLAGS", EXT, ATTR_CMNEXT_EXT_FLAGS, 8 }, [RECGEN] = { "CMNEXT_RECURSIVE_GENCOUNT", EXT, ATTR_CMNEXT_RECURSIVE_GENCOUNT, 8 },
    [CLONEREF] = { "CMNEXT_CLONE_REFCNT", EXT, ATTR_CMNEXT_CLONE_REFCNT, 4 },
};
typedef struct { const char *name; uint32_t error; uint64_t v[ATTRS][2]; bool has[ATTRS]; } entry;

static struct attrlist request(const int *want, size_t n) {
    struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_ERROR };
    for (size_t i = 0; i < n; i++) {
        uint32_t bit = A[want[i]].bit;
        switch (A[want[i]].group) {
        case CMN: al.commonattr |= bit; break;
        case DIRA: al.dirattr |= bit; break;
        case FILEA: al.fileattr |= bit; break;
        default: al.forkattr |= bit;
        }
    }
    return al;
}
static bool parse(const uint8_t *rec, size_t len, entry *e) {
    pk_cursor c = pk_open(rec, len);
    uint32_t got[4];
    memset(e, 0, sizeof *e);
    pk_u32(&c); got[CMN] = pk_u32(&c); pk_u32(&c); got[DIRA] = pk_u32(&c); got[FILEA] = pk_u32(&c); got[EXT] = pk_u32(&c);
    if (got[CMN] & ATTR_CMN_ERROR) e->error = pk_u32(&c);
    size_t n;
    if (got[CMN] & ATTR_CMN_NAME) e->name = pk_string(&c, &n);
    got[CMN] &= ~(uint32_t)(ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME);
    for (int i = 0; i < ATTRS; i++) {
        if (!(got[A[i].group] & A[i].bit)) continue;
        e->has[i] = true; got[A[i].group] &= ~A[i].bit;
        if (A[i].size == 4) e->v[i][0] = pk_u32(&c);
        else { e->v[i][0] = pk_u64(&c); if (A[i].size == 16) e->v[i][1] = pk_u64(&c); }
    }
    // An attribute nobody knows how to size would misplace everything after it.
    return !c.bad && e->name && !got[CMN] && !got[DIRA] && !got[FILEA] && !got[EXT];
}
typedef void (*visitor)(const entry *e, void *arg);
// Entries seen, or -1 with errno. Counts system calls.
static long bulk(int fd, struct attrlist *al, void *buf, size_t cap, long *calls, visitor visit, void *arg) {
    long total = 0; entry e;
    // GEN_COUNT and DOCUMENT_ID share their bits with obsolete attributes without this option.
    bool extra = al->forkattr || (al->commonattr & (ATTR_CMN_GEN_COUNT | ATTR_CMN_DOCUMENT_ID));
    uint64_t opt = extra ? FSOPT_ATTR_CMN_EXTENDED : 0;
    for (;;) {
        int n = getattrlistbulk(fd, al, buf, cap, opt);
        ++*calls;
        if (n <= 0) return n < 0 ? -1 : total;
        size_t at = 0;
        for (int i = 0; i < n; i++) {
            uint32_t len;
            must(cap - at >= sizeof len, "record header"); memcpy(&len, (uint8_t *)buf + at, sizeof len);
            must(len >= 24 && len <= cap - at && parse((uint8_t *)buf + at, len, &e), "packed record");
            visit(&e, arg); at += len;
        }
        total += n;
    }
}

// --- Field matrix ---------------------------------------------------------
typedef struct { int dir, attr; uint64_t parent; long valid[3], seen[3], compared, agree, errors; } matrix;
static bool reference(const matrix *m, const entry *e, const struct stat *st, uint64_t r[2]) {
    r[1] = 0;
#define TIME(f) (r[0] = (uint64_t)st->f.tv_sec, r[1] = (uint64_t)st->f.tv_nsec, true)
    uint64_t link, ext;
    switch (m->attr) {
    case DEVID: r[0] = (uint32_t)st->st_dev; return true;
    case OBJTYPE: r[0] = S_ISREG(st->st_mode) ? VREG : S_ISDIR(st->st_mode) ? VDIR : S_ISLNK(st->st_mode) ? VLNK : VFIFO; return true;
    case CRTIME: return TIME(st_birthtimespec);
    case MODTIME: return TIME(st_mtimespec);
    case CHGTIME: return TIME(st_ctimespec);
    case ACCTIME: return TIME(st_atimespec);
    case OWNERID: r[0] = st->st_uid; return true;
    case GRPID: r[0] = st->st_gid; return true;
    case ACCESSMASK: r[0] = st->st_mode; return true;
    case FLAGS: r[0] = st->st_flags; return true;
    case FILEID: r[0] = st->st_ino; return true;
    case PARENTID: r[0] = m->parent; return true;
    case DLINKS: case FLINKS: r[0] = st->st_nlink; return true;
    case TOTALSIZE: case DATALENGTH: r[0] = (uint64_t)st->st_size; return true;
    case ALLOCSIZE: r[0] = (uint64_t)st->st_blocks * 512; return true;
    case LINKID: return extended(m->dir, e->name, &r[0], &ext);
    case EXTFLAGS: return extended(m->dir, e->name, &link, &r[0]);
    default: return false;
    }
}
static void matrix_row(const entry *e, void *arg) {
    matrix *m = arg; struct stat st = look(m->dir, e->name); uint64_t r[2];
    int kind = S_ISREG(st.st_mode) ? 0 : S_ISDIR(st.st_mode) ? 1 : 2;
    m->seen[kind]++; m->errors += e->error != 0;
    if (!e->has[m->attr]) return;
    m->valid[kind]++;
    if (!reference(m, e, &st, r)) return;
    m->compared++; m->agree += r[0] == e->v[m->attr][0] && r[1] == e->v[m->attr][1];
}
typedef struct { int dir; long flagged_clear, false_clear, unneeded, system_only; } presence;
static void presence_row(const entry *e, void *arg) {
    presence *p = arg; char names[2048]; bool named = false, ours = false;
    int fd = openat(p->dir, e->name, O_RDONLY | O_SYMLINK | O_NONBLOCK);
    if (fd < 0) return;
    ssize_t n = flistxattr(fd, names, sizeof names, 0); close(fd);
    must(n >= 0, "list xattrs");
    for (char *q = names; q < names + n; q += strlen(q) + 1) { named |= !strcmp(q, TAG_XATTR); ours |= !strncmp(q, "org.example", 11); }
    bool clear = e->has[EXTFLAGS] && (e->v[EXTFLAGS][0] & NO_XATTRS);
    p->flagged_clear += clear; p->false_clear += clear && n > 0; p->unneeded += !clear && !named; p->system_only += n > 0 && !ours;
    if (!strcmp(e->name, "subdir") || !strcmp(e->name, "symlink") || !strcmp(e->name, "fifo") || strncmp(e->name, "p0", 2) == 0 ||
        !strncmp(e->name, "x-", 2))
        report("D.presence.entry", "observed", "\"entry\":\"%s\",\"flag_valid\":%s,\"flag_says_none\":%s,\"any_xattr\":%s,\"named_xattr\":%s",
               e->name, e->has[EXTFLAGS] ? "true" : "false", clear ? "true" : "false", n > 0 ? "true" : "false", named ? "true" : "false");
}
static void tag(int dir, const char *name, const char *attr, const char *v) {
    int fd = openat(dir, name, O_RDWR); must(fd >= 0 && fsetxattr(fd, attr, v, strlen(v), 0, 0) == 0, name); close(fd);
}
static void count_row(const entry *e, void *arg) { (void)e; ++*(long *)arg; }
void run_matrix(const char *root) {
    static uint8_t buf[262144];
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    int d = open_dir(top, "matrix"); char n[16];
    for (int i = 0; i < 40; i++) { snprintf(n, sizeof n, "p%02d", i); make_file(d, n, "plain"); }
    make_file(d, "x-tagged", "t"); tag(d, "x-tagged", TAG_XATTR, "value");
    make_file(d, "x-zero", "t"); tag(d, "x-zero", TAG_XATTR, "");
    make_file(d, "x-unrelated", "t"); tag(d, "x-unrelated", OTHER_XATTR, "value");
    make_file(d, "x-both", "t"); tag(d, "x-both", TAG_XATTR, "v"); tag(d, "x-both", OTHER_XATTR, "v");
    make_file(d, "x-removed", "t"); tag(d, "x-removed", TAG_XATTR, "v");
    int fd = openat(d, "x-removed", O_RDWR); must(fremovexattr(fd, TAG_XATTR, 0) == 0, "remove"); close(fd);
    must(linkat(d, "x-tagged", d, "x-alias", 0) == 0 && clonefileat(d, "x-tagged", d, "x-clone", 0) == 0, "link, clone");
    must(symlinkat("p00", d, "symlink") == 0, "symlink");
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s/matrix/fifo", root); must(mkfifo(path, 0644) == 0, "fifo");
    int sub = open_dir(d, "subdir"); make_file(sub, "inner", "x"); close(sub);
    uint64_t parent = look(top, "matrix").st_ino;

    for (int a = 0; a < ATTRS; a++) {
        struct attrlist al = request(&a, 1); matrix m = { .dir = d, .attr = a, .parent = parent }; long calls = 0;
        int s = openat(d, ".", O_RDONLY | O_DIRECTORY); long got = bulk(s, &al, buf, sizeof buf, &calls, matrix_row, &m); int e = got < 0 ? errno : 0;
        close(s);
        bool needed = a == OBJTYPE || a == FILEID || a == CRTIME || a == MODTIME || a == CHGTIME || a == TOTALSIZE || a == FLINKS || a == EXTFLAGS;
#define MATRIX "\"attribute\":\"%s\",\"errno\":%d,\"valid_files\":\"%ld/%ld\",\"valid_dirs\":\"%ld/%ld\",\"valid_other\":\"%ld/%ld\",\"compared\":%ld,\"agree\":%ld,\"entry_errors\":%ld", \
        A[a].name, e, m.valid[0], m.seen[0], m.valid[1], m.seen[1], m.valid[2], m.seen[2], m.compared, m.agree, m.errors
        if (needed) check(got > 0 && m.valid[0] == m.seen[0] && m.agree == m.compared && !m.errors, "D.matrix", MATRIX);
        else report("D.matrix", got < 0 ? "unsupported" : "observed", MATRIX);
    }
    int flag = EXTFLAGS; struct attrlist al = request(&flag, 1); presence p = { .dir = d }; long calls = 0;
    int s = openat(d, ".", O_RDONLY | O_DIRECTORY); long all = bulk(s, &al, buf, sizeof buf, &calls, presence_row, &p); close(s);
    check(all > 0 && p.false_clear == 0, "D.presence.flag",
          "\"entries\":%ld,\"flag_says_none\":%ld,\"wrongly_says_none\":%ld,\"needless_reads\":%ld,\"only_system_xattrs\":%ld",
          all, p.flagged_clear, p.false_clear, p.unneeded, p.system_only);

    long small = 0, small_calls = 0, tiny_calls = 0, ignore = 0; uint64_t aligned[32];
    s = openat(d, ".", O_RDONLY | O_DIRECTORY); long few = bulk(s, &al, aligned, sizeof aligned, &small_calls, count_row, &small); close(s);
    s = openat(d, ".", O_RDONLY | O_DIRECTORY); long none = bulk(s, &al, aligned, 24, &tiny_calls, count_row, &ignore); int tiny = none < 0 ? errno : 0; close(s);
    check(few == all && none < 0, "D.bulk.buffer-sizes", "\"entries\":%ld,\"calls_256_bytes\":%ld,\"calls_256_kib\":%ld,\"too_small_errno\":%d", all, small_calls, calls, tiny);

    int listed = open_dir(d, "list-only"); make_file(listed, "hidden-metadata", "x"); must(fchmod(listed, 0444) == 0, "chmod");
    s = openat(d, "list-only", O_RDONLY | O_DIRECTORY); must(s >= 0, "open list-only");
    long n2 = bulk(s, &al, buf, sizeof buf, &calls, count_row, &ignore); int e1 = n2 < 0 ? errno : 0; struct stat st;
    int e2 = fstatat(s, "hidden-metadata", &st, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno;
    must(lseek(s, 0, SEEK_SET) == 0, "rewind"); DIR *dir = fdopendir(s); int names = 0;
    while (readdir(dir)) names++;
    closedir(dir); must(fchmod(listed, 0755) == 0, "chmod"); close(listed);
    report("D.bulk.list-without-search", "observed", "\"bulk_errno\":%d,\"fstatat_errno\":%d,\"readdir_lists_names\":%s", e1, e2, names > 2 ? "true" : "false");
    close(d); close(top);
}

// --- Corpus ---------------------------------------------------------------
enum { PER_DIR = 100, DIRS_PER_TOP = 50 };
static void corpus_name(long i, char *out, size_t cap) {
    snprintf(out, cap, "corpus/t%03ld/s%02ld/file-%07ld.dat", i / (PER_DIR * DIRS_PER_TOP), i / PER_DIR % DIRS_PER_TOP, i);
}
void run_corpus(const char *root, long files) {
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0 && files > 0, root);
    must(mkdirat(top, "corpus", 0755) == 0, "corpus"); char p[96], q[96]; double t = now_ms(); long tagged = 0, other = 0, links = 0;
    for (long i = 0; i < files; i++) {
        if (i % (PER_DIR * DIRS_PER_TOP) == 0) { snprintf(p, sizeof p, "corpus/t%03ld", i / (PER_DIR * DIRS_PER_TOP)); must(mkdirat(top, p, 0755) == 0, p); }
        if (i % PER_DIR == 0) { snprintf(p, sizeof p, "corpus/t%03ld/s%02ld", i / (PER_DIR * DIRS_PER_TOP), i / PER_DIR % DIRS_PER_TOP); must(mkdirat(top, p, 0755) == 0, p); }
        corpus_name(i, p, sizeof p);
        int fd = openat(top, p, O_CREAT | O_EXCL | O_RDWR, 0644); must(fd >= 0 && ftruncate(fd, i % 9973) == 0, p);
        char v[200]; memset(v, 'a' + (int)(i % 26), sizeof v);
        if (i % 100 == 7) { must(fsetxattr(fd, TAG_XATTR, v, i % 1000 == 7 ? 0 : sizeof v, 0, 0) == 0, "tag"); tagged++; }
        if (i % 20 == 3) { must(fsetxattr(fd, OTHER_XATTR, v, 40, 0, 0) == 0, "other"); other++; }
        close(fd);
        if (i % 500 == 11) { snprintf(q, sizeof q, "%.*s/link-%07ld", (int)(strrchr(p, '/') - p), p, i); must(linkat(top, p, top, q, 0) == 0, q); links++; }
    }
    report("D.corpus", "observed", "\"files\":%ld,\"tagged\":%ld,\"unrelated_xattr\":%ld,\"extra_links\":%ld,\"create_ms\":%.0f", files, tagged, other, links, now_ms() - t);
    close(top);
}
void run_churn(const char *root) {                           // remove scattered files, add new ones
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root); char p[96]; long gone = 0, made = 0; struct stat st;
    for (long i = 0;; i++) {
        corpus_name(i, p, sizeof p);
        if (fstatat(top, p, &st, AT_SYMLINK_NOFOLLOW) != 0) break;
        if ((uint64_t)i * 2654435761u % 100 < 60) { must(unlinkat(top, p, 0) == 0, p); gone++; }
        if (i % 4 == 0) { char q[110]; snprintf(q, sizeof q, "%s.new", p); make_file(top, q, ""); made++; }
    }
    report("E.churn", "observed", "\"removed\":%ld,\"created\":%ld", gone, made); close(top);
}

// --- Acquisition benchmark ------------------------------------------------
enum { W_STAT = 1, W_ID = 2, W_TAGS = 4, W_FLAG = 8, W_FD = 16, W_BULK = 32 };
typedef struct {
    int what, fd; const char *dir; uint64_t parent;
    char **stack; size_t depth, cap;
    long files, dirs, tagged, stats, bulks, xattrs, opens;
    uint64_t names, meta, ids, tags;
} walk;
static uint64_t scramble(uint64_t h) { h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; return h ^ (h >> 33); }
static void take(walk *w, const char *name, uint32_t type, const uint64_t mtime[2], uint64_t size, uint64_t id, const uint64_t birth[2], uint64_t links, bool maybe) {
    uint64_t h = hash_bytes(w->parent ^ 14695981039346656037ULL, name, strlen(name)); h = hash_bytes(h, &type, sizeof type);
    w->names += scramble(h);
    if (w->what & W_STAT) { uint64_t m[3] = { mtime[0], mtime[1], type == VREG ? size : 0 }; w->meta += scramble(hash_bytes(h, m, sizeof m)); }
    if (w->what & W_ID) { uint64_t m[4] = { id, birth[0], birth[1], type == VREG ? links : 0 }; w->ids += scramble(hash_bytes(h, m, sizeof m)); }
    if (type == VDIR) {
        if (w->depth == w->cap) { w->cap *= 2; w->stack = realloc(w->stack, w->cap * sizeof *w->stack); must(w->stack != NULL, "stack"); }
        must(asprintf(&w->stack[w->depth++], "%s/%s", w->dir, name) > 0, "path"); return;
    }
    w->files++;
    if (!(w->what & W_TAGS) || type != VREG || !maybe) return;
    uint8_t v[1024]; ssize_t n; w->xattrs++;
    if (w->what & W_FD) {
        int fd = openat(w->fd, name, O_RDONLY | O_NOFOLLOW); must(fd >= 0, name); w->opens++;
        n = fgetxattr(fd, TAG_XATTR, v, sizeof v, 0, 0); int e = errno; close(fd); errno = e;
    } else { char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", w->dir, name); n = getxattr(p, TAG_XATTR, v, sizeof v, 0, XATTR_NOFOLLOW); }
    must(n >= 0 || errno == ENOATTR, "read tag");
    if (n >= 0) { w->tagged++; w->tags += scramble(hash_bytes(h + 1, v, (size_t)n)); }
}
static void take_bulk(const entry *e, void *arg) {
    must(e->error == 0 && e->has[OBJTYPE], "entry error");
    take(arg, e->name, (uint32_t)e->v[OBJTYPE][0], e->v[MODTIME], e->v[TOTALSIZE][0], e->v[FILEID][0], e->v[CRTIME], e->v[FLINKS][0],
         !e->has[EXTFLAGS] || !(e->v[EXTFLAGS][0] & NO_XATTRS));
}
static const struct { const char *name; int what; } modes[] = {
    { "readdir-names", 0 }, { "bulk-names", W_BULK }, { "readdir-stat", W_STAT | W_ID }, { "bulk-meta", W_BULK | W_STAT },
    { "bulk-id", W_BULK | W_STAT | W_ID }, { "readdir-stat-tags", W_STAT | W_ID | W_TAGS }, { "bulk-id-tags", W_BULK | W_STAT | W_ID | W_TAGS },
    { "bulk-id-flag-tags", W_BULK | W_STAT | W_ID | W_TAGS | W_FLAG }, { "bulk-id-flag-tags-fd", W_BULK | W_STAT | W_ID | W_TAGS | W_FLAG | W_FD },
};
static void traverse(const char *root, walk *w, visitor each) {
    static uint8_t buf[262144];
    int want[8], n = 0; want[n++] = OBJTYPE;
    if (w->what & W_STAT) { want[n++] = MODTIME; want[n++] = TOTALSIZE; }
    if (w->what & W_ID) { want[n++] = FILEID; want[n++] = CRTIME; want[n++] = FLINKS; }
    if (w->what & W_FLAG) want[n++] = EXTFLAGS;
    struct attrlist al = request(want, (size_t)n);
    w->cap = 256; w->stack = malloc(sizeof *w->stack * w->cap); must(w->stack && asprintf(&w->stack[w->depth++], "%s/corpus", root) > 0, "stack");
    while (w->depth) {
        char *dir = w->stack[--w->depth]; struct stat st; w->dir = dir; w->dirs++;
        w->fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW); must(w->fd >= 0 && fstat(w->fd, &st) == 0, dir); w->parent = st.st_ino;
        if (w->what & W_BULK) { must(bulk(w->fd, &al, buf, sizeof buf, &w->bulks, each, w) >= 0, "bulk"); close(w->fd); }
        else {
            DIR *d = fdopendir(w->fd); must(d != NULL, dir);
            for (struct dirent *e; (e = readdir(d));) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                uint32_t type = e->d_type == DT_REG ? VREG : e->d_type == DT_DIR ? VDIR : VLNK; uint64_t m[2] = {0}, b[2] = {0}; memset(&st, 0, sizeof st);
                if (w->what & W_STAT) {
                    st = look(w->fd, e->d_name); w->stats++; type = S_ISREG(st.st_mode) ? VREG : S_ISDIR(st.st_mode) ? VDIR : VLNK;
                    m[0] = (uint64_t)st.st_mtimespec.tv_sec; m[1] = (uint64_t)st.st_mtimespec.tv_nsec; b[0] = (uint64_t)st.st_birthtimespec.tv_sec; b[1] = (uint64_t)st.st_birthtimespec.tv_nsec;
                }
                take(w, e->d_name, type, m, (uint64_t)st.st_size, st.st_ino, b, st.st_nlink, true);
            }
            closedir(d);
        }
        free(dir);
    }
    free(w->stack);
}
void run_bench(const char *root, const char *mode, const char *cache) {
    for (size_t i = 0; i < sizeof modes / sizeof *modes; i++) {
        if (strcmp(modes[i].name, mode)) continue;
        walk w = { .what = modes[i].what }; struct rusage r;
        double t = now_ms(); traverse(root, &w, take_bulk); t = now_ms() - t;
        must(getrusage(RUSAGE_SELF, &r) == 0, "rusage");
        report("D.bench", "observed", "\"mode\":\"%s\",\"cache\":\"%s\",\"ms\":%.3f,\"user_ms\":%.1f,\"system_ms\":%.1f,\"files\":%ld,\"dirs\":%ld,\"tagged\":%ld,\"fstatat\":%ld,\"bulk_calls\":%ld,"
               "\"xattr_reads\":%ld,\"opens\":%ld,\"peak_rss\":%ld,\"fp_names\":\"%016llx\",\"fp_meta\":\"%016llx\",\"fp_id\":\"%016llx\",\"fp_tags\":\"%016llx\"",
               mode, cache, t, (double)r.ru_utime.tv_sec * 1e3 + r.ru_utime.tv_usec / 1e3, (double)r.ru_stime.tv_sec * 1e3 + r.ru_stime.tv_usec / 1e3,
               w.files, w.dirs, w.tagged, w.stats, w.bulks, w.xattrs, w.opens, r.ru_maxrss, w.names, w.meta, w.ids, w.tags);
        return;
    }
    must(false, "unknown bench mode");
}

// --- Native IDs -----------------------------------------------------------
static uint64_t *ids; static size_t id_count, id_cap;
static void collect(const entry *e, void *arg) {
    if (id_count == id_cap) { id_cap = id_cap ? id_cap * 2 : 4096; ids = realloc(ids, id_cap * sizeof *ids); must(ids != NULL, "ids"); }
    ids[id_count++] = e->v[FILEID][0]; take_bulk(e, arg);
}
static int by_id(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return (x > y) - (x < y); }
void run_ids(const char *root, const char *label) {
    walk w = { .what = W_BULK | W_STAT | W_ID }; traverse(root, &w, collect);
    size_t entries = id_count, n = 0; qsort(ids, id_count, sizeof *ids, by_id);
    for (size_t i = 0; i < id_count; i++) if (!n || ids[n - 1] != ids[i]) ids[n++] = ids[i];
    id_distribution d = id_describe(ids, n); double each = (double)n;
    report("E.ids.distribution", "observed", "\"label\":\"%s\",\"entries\":%zu,\"objects\":%zu,\"min\":%llu,\"max\":%llu,\"bits\":%u,\"span_per_object\":%.2f,\"adjacent_pct\":%.1f,\"median_gap\":%llu,\"max_gap\":%llu",
           label, entries, n, d.min, d.max, d.bits, (double)d.span / each, 100.0 * (double)d.adjacent / each, d.median_gap, d.max_gap);
    static const unsigned slots[] = { 256, 1024, 4096 };
    for (int i = 0; i < 3; i++) {
        page_cost c = id_page_cost(ids, n, slots[i]);
        report("E.layout.sparse-pages", "observed", "\"label\":\"%s\",\"model\":true,\"slots\":%u,\"pages\":%llu,\"occupancy_pct\":%.1f,\"direct_bytes_per_object\":%.2f,\"packed_bytes_per_object\":%.2f",
               label, slots[i], c.pages, 100 * c.occupancy, (double)c.direct_bytes / each, (double)c.packed_bytes / each);
    }
    id_map m; double t = now_ms(); must(id_map_build(&m, ids, n), "map"); double built = now_ms() - t; bool ok = true; uint32_t row; t = now_ms();
    for (size_t i = 0, k = 0; i < n; i++, k = (k + 611953) % n) ok &= id_map_find(&m, ids[k], &row) && ids[k] == m.row_id[row];
    double found = now_ms() - t;
    check(ok && !id_map_find(&m, d.max + 1, &row), "E.layout.dense-rows", "\"label\":\"%s\",\"measured\":true,\"bytes_per_object\":%.2f,\"id_column\":8,\"reverse_table\":%.2f,"
          "\"load\":%.2f,\"build_ms\":%.2f,\"lookup_ns\":%.1f,\"static_block_coded_id_bytes\":%.2f,\"volume_uuid_amortized\":%.5f",
          label, (double)id_map_bytes(&m) / each, (double)m.slots * 4 / each, each / (double)m.slots, built, found * 1e6 / each, (double)id_block_bytes(ids, n) / each, 16 / each);
    id_map_free(&m);
}
