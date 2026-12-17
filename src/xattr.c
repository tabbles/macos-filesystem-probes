// B. Extended attributes: states, limits, serialization of two authors, process exit.
#include "probe.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

// Opaque two-author test value. Not any application's format.
typedef struct { char magic[4]; uint32_t version; uint64_t author[2], sum; } value;
static uint64_t sum_of(const value *v) { return hash_bytes(14695981039346656037ULL, v, offsetof(value, sum)); }
typedef enum { V_OK, V_ABSENT, V_EMPTY, V_MALFORMED, V_OVERSIZE, V_DENIED, V_ERROR } state;
static const char *const state_name[] = { "ok", "absent", "empty", "malformed", "oversize", "denied", "error" };

static state load(int fd, value *v) {
    uint8_t buf[256];                                      // the bound: larger is refused, never cut
    ssize_t n = fgetxattr(fd, TAG_XATTR, buf, sizeof buf, 0, 0);
    if (n < 0) return errno == ENOATTR ? V_ABSENT : errno == ERANGE ? V_OVERSIZE :
                      errno == EACCES || errno == EPERM ? V_DENIED : V_ERROR;
    if (n == 0) return V_EMPTY;
    if (n != sizeof *v) return V_MALFORMED;
    memcpy(v, buf, sizeof *v);
    return !memcmp(v->magic, "PRB1", 4) && v->version == 1 && v->sum == sum_of(v) ? V_OK : V_MALFORMED;
}
static bool store(int fd, uint64_t a, uint64_t b) {
    value v = { .magic = "PRB1", .version = 1, .author = { a, b } }, back;
    v.sum = sum_of(&v);
    return fsetxattr(fd, TAG_XATTR, &v, sizeof v, 0, 0) == 0 && load(fd, &back) == V_OK && !memcmp(&v, &back, sizeof v);
}
static int set(int fd, const void *p, size_t n) { return fsetxattr(fd, TAG_XATTR, p, n, 0, 0) == 0 ? 0 : errno; }
static bool lock_within(int fd, double ms) {
    for (double end = now_ms() + ms; now_ms() < end; usleep(2000)) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return true;
        must(errno == EWOULDBLOCK, "flock");
    }
    return false;
}
static int wait_for(pid_t pid, double ms) {                // exit status, or -1 after killing it
    int status;
    for (double end = now_ms() + ms; now_ms() < end; usleep(2000))
        if (waitpid(pid, &status, WNOHANG) == pid) return status;
    kill(pid, SIGKILL); waitpid(pid, &status, 0);
    return -1;
}
static pid_t child(void) { fflush(stdout); pid_t p = fork(); must(p >= 0, "fork"); return p; }

static void states(int dir) {
    make_file(dir, "st", "body");
    int fd = openat(dir, "st", O_RDWR | O_NOFOLLOW);
    value v; uint8_t big[300] = {0};
    state absent = load(fd, &v);
    must(set(fd, "", 0) == 0, "zero-length"); state empty = load(fd, &v);
    must(set(fd, "garbage", 7) == 0, "garbage"); state bad = load(fd, &v);
    must(set(fd, big, sizeof big) == 0, "oversize"); state over = load(fd, &v);
    bool ok = store(fd, 3, 4) && load(fd, &v) == V_OK && v.author[0] == 3 && v.author[1] == 4;
    check(absent == V_ABSENT && empty == V_EMPTY && bad == V_MALFORMED && over == V_OVERSIZE && ok, "B.xattr.states",
          "\"absent\":\"%s\",\"zero_length\":\"%s\",\"garbage\":\"%s\",\"over_bound\":\"%s\",\"readback_exact\":%s",
          state_name[absent], state_name[empty], state_name[bad], state_name[over], ok ? "true" : "false");

    struct stat a = look(dir, "st"), b;
    usleep(20000);
    must(store(fd, 5, 6), "store"); b = look(dir, "st");
    report("B.xattr.timestamps", "observed", "\"mtime_changed\":%s,\"ctime_changed\":%s,\"birth_changed\":%s",
           memcmp(&a.st_mtimespec, &b.st_mtimespec, sizeof a.st_mtimespec) ? "true" : "false",
           memcmp(&a.st_ctimespec, &b.st_ctimespec, sizeof a.st_ctimespec) ? "true" : "false",
           memcmp(&a.st_birthtimespec, &b.st_birthtimespec, sizeof a.st_birthtimespec) ? "true" : "false");

    uint64_t l, with = 0, without = 0, after = 0;
    make_file(dir, "plain", "");
    must(extended(dir, "st", &l, &with) && extended(dir, "plain", &l, &without), "ext flags");
    int removed = fremovexattr(fd, TAG_XATTR, 0);
    must(removed == 0 && extended(dir, "st", &l, &after), "remove");
    report("B.xattr.no-xattrs-flag", "observed", "\"tagged\":%s,\"never_tagged\":%s,\"after_last_removed\":%s",
           with & 2 ? "true" : "false", without & 2 ? "true" : "false", after & 2 ? "true" : "false");
    close(fd);
}

static void denied(int dir) {
    make_file(dir, "ro", "x");
    int w = openat(dir, "ro", O_RDWR); must(store(w, 1, 1), "store");
    int r = openat(dir, "ro", O_RDONLY);
    int readonly_fd = set(r, "z", 1);
    must(store(w, 1, 1) && fchmod(w, 0444) == 0, "chmod 0444");
    int no_write = set(r, "z", 1);
    must(fchmod(w, 0000) == 0, "chmod 0");
    int no_open = openat(dir, "ro", O_RDONLY) < 0 ? errno : 0;
    value v; state held = load(r, &v);
    must(fchmod(w, 0644) == 0 && store(w, 1, 1) && fchflags(w, UF_IMMUTABLE) == 0, "immutable");
    int immutable = set(w, "z", 1);
    must(fchflags(w, 0) == 0, "clear flags");
    state kept = load(w, &v);
    int device = getxattr("/dev/null", TAG_XATTR, NULL, 0, 0, 0) < 0 ? errno : 0;
    check(no_write == EACCES && no_open == EACCES && immutable == EPERM && kept == V_OK, "B.xattr.denied",
          "\"readonly_fd_on_writable_file_errno\":%d,\"mode_0444_errno\":%d,\"mode_0000_open_errno\":%d,"
          "\"held_fd_after_revoke\":\"%s\",\"immutable_errno\":%d,\"non_apfs_device_errno\":%d",
          readonly_fd, no_write, no_open, state_name[held], immutable, device);
    close(w); close(r);
}

static void travels(const char *path, int dir) {
    make_file(dir, "t", "x");
    int fd = openat(dir, "t", O_RDWR); must(store(fd, 7, 8), "store");
    must(linkat(dir, "t", dir, "t-link", 0) == 0, "link");
    int alias = openat(dir, "t-link", O_RDONLY); value v;
    bool shared = load(alias, &v) == V_OK && v.author[1] == 8;
    must(renameat(dir, "t", dir, "t-moved") == 0, "rename");
    int moved = openat(dir, "t-moved", O_RDONLY);
    check(shared && load(moved, &v) == V_OK && v.author[0] == 7, "B.xattr.hardlink-and-rename",
          "\"visible_through_alias\":true,\"kept_on_rename\":true");
    close(fd); close(alias); close(moved);
    static const char *const tools[][2] = { { "cp", "/bin/cp" }, { "cp -p", "/bin/cp -p" }, { "cp -c", "/bin/cp -c" },
        { "cp -X", "/bin/cp -X" }, { "ditto", "/usr/bin/ditto" }, { "rsync -a", "/usr/bin/rsync -a" }, { "cat", NULL } };
    for (size_t i = 0; i < sizeof tools / sizeof *tools; i++) {
        char cmd[2300], name[32];
        snprintf(name, sizeof name, "copy%zu", i);
        if (tools[i][1]) snprintf(cmd, sizeof cmd, "%s '%s/t-moved' '%s/%s'", tools[i][1], path, path, name);
        else snprintf(cmd, sizeof cmd, "/bin/cat '%s/t-moved' > '%s/%s'", path, path, name);
        int rc = system(cmd), c = openat(dir, name, O_RDONLY);
        report("B.xattr.copy", c < 0 ? "unsupported" : "observed", "\"tool\":\"%s\",\"exit\":%d,\"kept\":%s",
               tools[i][0], WEXITSTATUS(rc), c >= 0 && load(c, &v) == V_OK ? "true" : "false");
        if (c >= 0) close(c);
    }
}

static int by_double(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void sizes(int dir) {
    static const size_t n[] = { 64, 1024, 3804, 3805, 4096, 16384, 65536, 131072, 131073, 1048576, 16777216 };
    uint8_t *w = malloc(16777216), *r = malloc(16777216);
    must(w && r, "buffers"); arc4random_buf(w, 16777216);
    for (size_t i = 0; i < sizeof n / sizeof *n; i++) {
        char name[24]; snprintf(name, sizeof name, "size%zu", i);
        make_file(dir, name, "");
        int fd = openat(dir, name, O_RDWR), e = set(fd, w, n[i]);
        if (e) { report("B.xattr.size", "unsupported", "\"bytes\":%zu,\"errno\":%d", n[i], e); close(fd); continue; }
        enum { REP = 15 };
        double tw[REP], ts[REP], tr[REP];
        bool same = true;
        int reps = n[i] > 1048576 ? 3 : REP;
        for (int k = 0; k < reps; k++) {
            w[0] = (uint8_t)k;
            double t0 = now_ms(); must(set(fd, w, n[i]) == 0, "rewrite");
            double t1 = now_ms(); must(fsync(fd) == 0, "fsync");
            double t2 = now_ms(); ssize_t got = fgetxattr(fd, TAG_XATTR, r, n[i], 0, 0);
            double t3 = now_ms(); same &= got == (ssize_t)n[i] && !memcmp(w, r, n[i]);
            tw[k] = t1 - t0; ts[k] = t2 - t1; tr[k] = t3 - t2;
        }
        qsort(tw, (size_t)reps, sizeof *tw, by_double); qsort(ts, (size_t)reps, sizeof *ts, by_double); qsort(tr, (size_t)reps, sizeof *tr, by_double);
        check(same, "B.xattr.size", "\"bytes\":%zu,\"repeats\":%d,\"write_ms\":%.4f,\"fsync_ms\":%.4f,\"read_ms\":%.4f",
              n[i], reps, tw[reps / 2], ts[reps / 2], tr[reps / 2]);
        close(fd);
    }
    make_file(dir, "flush", "");
    int fd = openat(dir, "flush", O_RDWR); double full[9], barrier[9];
    for (int k = 0; k < 9; k++) {
        must(store(fd, (uint64_t)k, 0), "store"); double t = now_ms(); must(fcntl(fd, F_BARRIERFSYNC) == 0, "barrier"); barrier[k] = now_ms() - t;
        must(store(fd, (uint64_t)k, 1), "store"); t = now_ms(); must(fcntl(fd, F_FULLFSYNC) == 0, "full"); full[k] = now_ms() - t;
    }
    qsort(full, 9, sizeof *full, by_double); qsort(barrier, 9, sizeof *barrier, by_double);
    report("B.xattr.flush", "observed", "\"barrier_ms\":%.3f,\"fullfsync_ms\":%.3f,\"on_disk_image\":true", barrier[4], full[4]);
    close(fd); free(w); free(r);
}

static void authors(int dir) {
    enum { N = 400 };
    make_file(dir, "two", "x");
    int fd = openat(dir, "two", O_RDWR); must(store(fd, 0, 0), "store");
    must(linkat(dir, "two", dir, "two-alias", 0) == 0, "link");
    pid_t pid[2];
    for (int who = 0; who < 2; who++) if ((pid[who] = child()) == 0) {
        int mine = openat(dir, who ? "two-alias" : "two", O_RDWR | O_NOFOLLOW);
        for (int i = 0; i < N; i++) {
            value v;
            if (!lock_within(mine, 10000) || load(mine, &v) != V_OK) _exit(1);
            v.author[who]++;
            if (!store(mine, v.author[0], v.author[1]) || flock(mine, LOCK_UN) != 0) _exit(2);
        }
        _exit(0);
    }
    int s0 = wait_for(pid[0], 60000), s1 = wait_for(pid[1], 60000); value v;
    check(s0 == 0 && s1 == 0 && load(fd, &v) == V_OK && v.author[0] == N && v.author[1] == N, "B.authors.locked-through-aliases",
          "\"updates_each\":%d,\"final\":[%llu,%llu]", N, v.author[0], v.author[1]);

    // Negative control: both read the same state, then both write it back.
    value x, y; must(store(fd, 0, 0) && load(fd, &x) == V_OK && load(fd, &y) == V_OK, "reset");
    must(store(fd, x.author[0] + 1, x.author[1]) && store(fd, y.author[0], y.author[1] + 1) && load(fd, &v) == V_OK, "stale write");
    check(v.author[0] == 0 && v.author[1] == 1, "B.authors.negative-unlocked", "\"first_author_update_lost\":true");
    // The lock follows the object, not the path.
    must(flock(fd, LOCK_EX) == 0, "lock"); make_file(dir, "two-new", "y");
    must(renameat(dir, "two-new", dir, "two") == 0, "replace");
    int other = openat(dir, "two", O_RDWR); struct stat held, named = look(dir, "two");
    must(fstat(fd, &held) == 0, "fstat");
    check(flock(other, LOCK_EX | LOCK_NB) == 0 && !same_file(&held, &named), "B.authors.lock-does-not-cover-replacement",
          "\"replacement_lockable\":true,\"recheck_after_lock_detects\":true");
    close(other); close(fd);
}

static void process_exit(int dir) {
    make_file(dir, "exit", "x");
    int fd = openat(dir, "exit", O_RDWR); must(store(fd, 9, 9), "store");
    for (int hard = 0; hard < 2; hard++) {
        int ready[2]; must(pipe(ready) == 0, "pipe"); pid_t pid = child();
        if (pid == 0) {
            int mine = openat(dir, "exit", O_RDWR);
            if (flock(mine, LOCK_EX) != 0 || write(ready[1], "r", 1) != 1) _exit(1);
            if (hard) pause(); else usleep(100000);
            _exit(0);
        }
        char c; must(read(ready[0], &c, 1) == 1, "child ready");
        bool busy = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        if (hard) kill(pid, SIGKILL);
        double t = now_ms(); bool got = lock_within(fd, 5000); t = now_ms() - t;
        wait_for(pid, 5000); value v;
        check(busy && got && load(fd, &v) == V_OK, hard ? "B.exit.killed-holder" : "B.exit.normal-holder",
              "\"busy_while_held\":true,\"released_ms\":%.1f,\"process_lifetime_only\":true", t);
        flock(fd, LOCK_UN); close(ready[0]); close(ready[1]);
    }
    // Replace a value with another of a different size while reading, then kill the writer.
    enum { A = 3000, B = 60000 };
    static uint8_t a[A], b[B], buf[B + 1]; memset(a, 'A', A); memset(b, 'B', B);
    long reads = 0, mixed = 0, kills_bad = 0, sizes_seen[2] = {0};
    for (int round = 0; round < 25; round++) {
        must(set(fd, a, A) == 0, "seed"); pid_t pid = child();
        if (pid == 0) for (;;) { if (set(fd, b, B) || set(fd, a, A)) _exit(1); }
        for (double end = now_ms() + 20 + round; now_ms() < end; reads++) {
            ssize_t n = fgetxattr(fd, TAG_XATTR, buf, sizeof buf, 0, 0);
            bool is_a = n == A && !memcmp(buf, a, A), is_b = n == B && !memcmp(buf, b, B);
            mixed += !is_a && !is_b; sizes_seen[is_b]++;
        }
        kill(pid, SIGKILL); waitpid(pid, NULL, 0);
        ssize_t n = fgetxattr(fd, TAG_XATTR, buf, sizeof buf, 0, 0);
        kills_bad += !((n == A && !memcmp(buf, a, A)) || (n == B && !memcmp(buf, b, B)));
    }
    check(mixed == 0 && kills_bad == 0 && sizes_seen[0] && sizes_seen[1], "B.exit.single-value-replacement",
          "\"concurrent_reads\":%ld,\"mixed_values\":%ld,\"writer_kills\":25,\"damaged_after_kill\":%ld,\"power_loss_tested\":false",
          reads, mixed, kills_bad);
    close(fd);
}

void run_xattr(const char *root) {
    char path[1024]; snprintf(path, sizeof path, "%s/xattr", root);
    int top = open(root, O_RDONLY | O_DIRECTORY); must(top >= 0, root);
    int dir = open_dir(top, "xattr");
    states(dir); denied(dir); travels(path, dir); sizes(dir); authors(dir); process_exit(dir);
    close(dir); close(top);
}
