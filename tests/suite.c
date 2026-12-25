#include "live.h"
#include <assert.h>
#ifdef __APPLE__
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE RENAME_EXCL
#endif
#else
#include <fuse_lowlevel.h>
#include <linux/fs.h>
#include <linux/fuse.h>
#endif
#include <stdio.h>
#include <unistd.h>

#define OK(call)                                                                               \
    do {                                                                                       \
        int r_ = (call);                                                                       \
        if (r_) {                                                                              \
            fprintf(stderr, "%s:%d %s -> %d\n", __FILE__, __LINE__, #call, r_);                \
            abort();                                                                           \
        }                                                                                      \
    } while (0)
static VfsFile handle(const char *path) {
    VfsFile fi = {0};
    OK(operations.open(path, &fi));
    return fi;
}
static void create(const char *path, const char *data) {
    VfsFile fi = {0};
    OK(operations.create(path, 0644, &fi));
    int n = strlen(data);
    assert(operations.write(NULL, data, n, 0, &fi) == n);
}
static void expect(const char *path, const char *data, size_t len) {
    char buf[256] = {0};
    assert(operations.read(path, buf, sizeof(buf), 0, NULL) == (int)len);
    assert(!memcmp(data, buf, len));
}

/* Y was inserted after X. Once X has been retired, Y still carries
 * its original depth. A new sibling Z belongs immediately after a. */
static void retired_sibling(void) {
    Rope r = {0};
    const char *bytes[] = {"ab", "X", "Y", "", "Z"};
    size_t positions[] = {0, 1, 2, 1, 1};
    for (size_t i = 0; i < 5; i++) {
        Event e = {.kind = EDIT, .id = {i + 1, 44}};
        OK(rope_plan(&r, positions[i], i == 3, bytes[i], strlen(bytes[i]), &e.edit));
        OK(rope_apply(&r, e.id, &e.edit));
        event_free(&e);
        if (i == 3)
            assert(rope_retire(&r) == 1);
    }
    char text[8];
    assert(rope_read(&r, 0, text, sizeof(text)) == 4 && !memcmp(text, "aZYb", 4));
    rope_free(&r);
}

static void randomized_rope(void) {
    Rope rope = {0};
    uint8_t reference[8192] = {0}, actual[8192], patch[32];
    size_t size = 0;
    for (unsigned i = 1; i <= 5000; i++) {
        size_t start = rand() % (size + 6), remove = rand() % 40, n = rand() % sizeof(patch);
        for (size_t j = 0; j < n; j++)
            patch[j] = rand();
        Event e = {.kind = EDIT, .id = {i, 0}};
        OK(rope_plan(&rope, start, remove, patch, n, &e.edit));
        uint8_t *encoded;
        size_t len;
        OK(encode(&e, &encoded, &len));
        Event copy;
        assert(decode(&copy, encoded, len - 1) == -EINVAL);
        OK(decode(&copy, encoded, len));
        OK(rope_apply(&rope, copy.id, &copy.edit));
        if (i % 97 == 0)
            rope_retire(&rope);
        free(encoded);
        event_free(&copy);
        event_free(&e);
        if (start > size) {
            memset(reference + size, 0, start - size);
            size = start;
        }
        if (remove > size - start)
            remove = size - start;
        size = size - remove + n;
        assert(size < sizeof(reference));
        memmove(reference + start + n, reference + start + remove, size - start - n);
        memcpy(reference + start, patch, n);
        assert(rope_size(&rope) == size);
        assert(rope_read(&rope, 0, actual, sizeof(actual)) == size);
        assert(!memcmp(reference, actual, size));
        size_t off = rand() % (size + 1);
        assert(rope_read(&rope, off, actual, sizeof(actual)) == size - off);
        assert(!memcmp(reference + off, actual, size - off));
    }
    rope_free(&rope);
}

#ifndef __APPLE__
/* Drive the real low-level libfuse dispatcher without a kernel mount. */
static union {
    max_align_t align;
    unsigned char bytes[4096];
} reply;
static ssize_t capture(int fd, struct iovec *iov, int count, void *data) {
    (void)fd;
    (void)data;
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        assert(total + iov[i].iov_len <= sizeof(reply.bytes));
        memcpy(reply.bytes + total, iov[i].iov_base, iov[i].iov_len);
        total += iov[i].iov_len;
    }
    return total;
}
static ssize_t unused_read(int fd, void *buf, size_t len, void *data) {
    (void)fd;
    (void)buf;
    (void)len;
    (void)data;
    return -1;
}
static void *request(struct fuse_session *se, int opcode, uint64_t ino, const void *body,
                     size_t n, const char *tail, size_t extra) {
    static uint64_t unique;
    struct fuse_in_header *h = calloc(1, sizeof(*h) + n + extra);
    assert(h);
    h->len = sizeof(*h) + n + extra;
    h->unique = ++unique;
    h->opcode = opcode;
    h->nodeid = ino;
    h->uid = getuid();
    h->gid = getgid();
    h->pid = getpid();
    if (n)
        memcpy(h + 1, body, n);
    if (extra)
        memcpy((char *)(h + 1) + n, tail, extra);
    struct fuse_buf input = {.size = h->len, .mem = h};
    fuse_session_process_buf(se, &input);
    free(h);
    struct fuse_out_header *out = (void *)reply.bytes;
    assert(out->unique == unique);
    OK(out->error);
    return out + 1;
}
static void protocol(Store *db) {
    char *argv[] = {"test", NULL};
    struct fuse_args args = FUSE_ARGS_INIT(1, argv);
    struct fuse_session *se = fuse_session_new(&args, &inode_ops, sizeof(inode_ops), db);
    assert(se);
    struct fuse_custom_io io = {.read = unused_read, .writev = capture};
    OK(fuse_session_custom_io(se, &io, open("/dev/null", O_RDWR)));
    struct fuse_init_in init = {.major = 7, .minor = 31};
    request(se, FUSE_INIT, 0, &init, sizeof(init), NULL, 0);
    struct fuse_create_in in = {.flags = O_RDWR | O_CREAT, .mode = S_IFREG | 0644};
    struct fuse_entry_out *entry = request(se, FUSE_CREATE, 1, &in, sizeof(in), "wire", 5);
    uint64_t ino = entry->nodeid;
    struct fuse_open_out *opened = (void *)(entry + 1);
    uint64_t fh = opened->fh;
    struct fuse_write_in w = {.fh = fh, .size = 5};
    struct fuse_write_out *result = request(se, FUSE_WRITE, ino, &w, sizeof(w), "a\0bcd", 5);
    assert(result->size == 5);
    struct fuse_read_in r = {.fh = fh, .offset = 1, .size = 4};
    assert(!memcmp(request(se, FUSE_READ, ino, &r, sizeof(r), NULL, 0), "\0bcd", 4));
    request(se, FUSE_UNLINK, 1, NULL, 0, "wire", 5);
    assert(!memcmp(request(se, FUSE_READ, ino, &r, sizeof(r), NULL, 0), "\0bcd", 4));
    struct fuse_release_in rel = {.fh = fh};
    request(se, FUSE_RELEASE, ino, &rel, sizeof(rel), NULL, 0);
    fuse_session_destroy(se);
    fuse_opt_free_args(&args);
}

#endif
/* Generate edits independently against three local ropes and then deliver
 * them in random interleavings that respect each site's own predecessors.
 * Compare to globally ordered replay, including positions after tombstones. */
static void shuffled_ropes(void) {
    enum { SITES = 3, N = 60 };
    for (int trial = 0; trial < 20; trial++) {
        Rope local[SITES] = {0}, canonical = {0}, shuffled = {0};
        Event events[N][SITES] = {0};
        for (int i = 0; i < N; i++)
            for (int j = 0; j < SITES; j++) {
                Rope *r = &local[j];
                Event *e = &events[i][j];
                e->id = (Id){i + 1, j + 1};
                size_t len = rope_size(r);
                char bytes[5] = {'A' + j, (char)i, 'x', 'y', 'z'};
                OK(rope_plan(r, rand() % (len + 1), rand() % 5, bytes, 1 + rand() % 5,
                             &e->edit));
                OK(rope_apply(r, e->id, &e->edit));
                OK(rope_apply(&canonical, e->id, &e->edit));
            }
        int cursor[SITES] = {0};
        for (int i = 0; i < N * SITES; i++) {
            int site = rand() % SITES;
            while (cursor[site] == N)
                site = (site + 1) % SITES;
            Event *e = &events[cursor[site]++][site];
            OK(rope_apply(&shuffled, e->id, &e->edit));
            event_free(e);
        }
        char a[SITES * N * 5], b[sizeof(a)];
        size_t len = rope_read(&canonical, 0, a, sizeof(a));
        assert(rope_read(&shuffled, 0, b, sizeof(b)) == len && !memcmp(a, b, len));
        for (int j = 0; j < SITES; j++)
            rope_free(&local[j]);
        rope_free(&canonical);
        rope_free(&shuffled);
    }
}

static void batch_moves(void) {
    State s;
    OK(state_init(&s));
    Event e = {.kind = CREATE,
               .id = {1, 1},
               .target = {1, 1},
               .mode = S_IFREG | 0644,
               .name = "initial"};
    OK(apply(&s, &e));
    e.kind = MOVE;
    strcpy(e.name, "newest");
    for (int i = 50; i < 60; i++) {
        e.id.clock = i;
        OK(apply(&s, &e));
    }
    s.batching = true;
    strcpy(e.name, "earlier");
    for (int i = 2; i < 50; i++) {
        e.id.clock = i;
        OK(apply(&s, &e));
    }
    finish_moves(&s);
    assert(s.redone == 10 && child(&s, s.nodes[0], "newest") == s.nodes[1]);
    state_free(&s);
}

static void third(void) {
    OK(vfs_splice("/note", 3, 0, "!", 1));
    OK(vfs_splice("/tail", 5, 0, "THIRD", 5));
    OK(vfs_splice("/tail", 7, 0, "+", 1));
    OK(operations.chmod("/note", 0755, NULL));
    create("/same", "THIRD");
}

static void permutation(Store *db, const char *path, const char *order) {
    VfsFile note = handle("/note");
    for (size_t i = 0; i < 3; i++) {
        char rev[] = "refs/peers/a";
        rev[sizeof(rev) - 2] = order[i];
        OK(merge(db, rev));
        assert(db->heads.count == i + 1);
    }
    char bytes[16];
    assert(operations.read(NULL, bytes, sizeof(bytes), 0, &note) == 7);
    assert(!memcmp(bytes, "aBc!dEf", 7));
    struct stat st;
    OK(operations.getattr("/renamed", &st, NULL));
    assert((st.st_mode & 0777) == 0755);
    git_oid live, cold;
    OK(view_tree(db, &live));
    OK(store_close(db));
    OK(store_open(db, path));
    OK(view_tree(db, &cold));
    assert(git_oid_equal(&cold, &live));
}

static void local(Store *db, const char *path) {
    randomized_rope();
    retired_sibling();
    shuffled_ropes();
    batch_moves();
#ifndef __APPLE__
    protocol(db);
#elif defined(HAVE_FUSE3)
    extern void mac_callbacks(Store *);
    mac_callbacks(db);
#endif
    assert(operations.mkdir("/.gitrope", 0755) == -EPERM);
    assert(operations.mkdir("/.git", 0755) == -EPERM);
    assert(operations.mkdir("/.gitrope-foo", 0755) == -EPERM);
    OK(operations.mkdir("/dir", 0755));
    OK(operations.mkdir("/dir/sub", 0755));
    assert(operations.rename("/dir", "/dir/sub/foo", 0) == -EINVAL);
    assert(operations.rmdir("/dir") == -ENOTEMPTY);
    assert(operations.unlink("/dir") == -EISDIR);
    create("/dir/old", "OLD");
    create("/dir/new", "abcdefgh");
    VfsFile old = handle("/dir/old"), fi = handle("/dir/new");
    assert(operations.rename("/dir/new", "/dir/old", RENAME_NOREPLACE) == -EEXIST);
    OK(operations.rename("/dir/new", "/dir/old", 0));
    char buf[32];
    assert(operations.read(NULL, buf, sizeof(buf), 0, &old) == 3 && !memcmp(buf, "OLD", 3));
    assert(operations.write(NULL, "X\0", 2, 2, &fi) == 2);
    expect("/dir/old", "abX\0efgh", 8);
    OK(operations.truncate(NULL, 3, &fi));
    OK(operations.truncate(NULL, 5, &fi));
    assert(operations.write(NULL, "z", 1, 7, &fi) == 1);
    fi.flags = O_APPEND;
    assert(operations.write(NULL, "!", 1, 0, &fi) == 1);
    expect("/dir/old", "abX\0\0\0\0z!", 9);
    OK(operations.chmod(NULL, 0751, &fi));
    OK(operations.rmdir("/dir/sub"));
    OK(operations.rename("/dir", "/renamed", 0));
    OK(store_close(db));
    OK(store_open(db, path));
    expect("/renamed/old", "abX\0\0\0\0z!", 9);
    struct stat st;
    OK(operations.getattr("/renamed/old", &st, NULL));
    assert(st.st_mode == (S_IFREG | 0751));
    Store stale;
    OK(store_open(&stale, path));
    create("/winner", "ok");
    bind_store(&stale);
    assert(operations.mkdir("/loser", 0755) == -EBUSY);
    OK(store_checkpoint(db));
    assert(operations.mkdir("/loser", 0755) == -ESTALE);
    assert(operations.getattr("/winner", &st, NULL) == -EIO);
    OK(store_close(&stale));
    bind_store(db);
    expect("/winner", "ok", 2);
}

static void base(void) {
    OK(operations.mkdir("/a", 0755));
    OK(operations.mkdir("/b", 0755));
    create("/note", "abcdef");
    create("/overlap", "01234");
    create("/anchor", "xyz");
    create("/tail", "start");
    create("/other", "foo");
}
static void branch(bool left) {
    if (left) {
        OK(operations.rename("/a", "/b/a", 0));
        OK(operations.rename("/note", "/renamed", 0));
        OK(vfs_splice("/renamed", 1, 1, "B", 1));
        OK(vfs_splice("/anchor", 0, 2, NULL, 0));
        OK(operations.unlink("/other"));
    } else {
        OK(operations.rename("/b", "/a/b", 0));
        OK(vfs_splice("/note", 4, 1, "E", 1));
        OK(vfs_splice("/anchor", 1, 0, "!", 1));
        OK(vfs_splice("/other", 3, 0, "!", 1));
    }
    const char *tag = left ? "LEFT" : "RIGHT";
    OK(vfs_splice("/overlap", 1, 3, tag, strlen(tag)));
    OK(vfs_splice("/tail", 5, 0, tag, strlen(tag)));
    create("/same", tag);
}

/* Check the live view BEFORE reopening. Cold replay alone would conceal
 * out-of-order integration bugs and changes to existing file handles. */
static void warm(Store *db, const char *path, const char *rev, bool left) {
    VfsFile note = handle(left ? "/renamed" : "/note");
    Node *original = db->state.nodes[note.fh - 1];
    size_t old_edits = db->state.edits;
    Store stale;
    OK(store_open(&stale, path));
    OK(merge(db, rev));
    assert(db->heads.count == 2);
    assert(db->state.nodes[note.fh - 1] == original);
    assert(db->state.edits == old_edits + (left ? 6 : 5));
    char buf[16];
    assert(operations.read(NULL, buf, sizeof(buf), 0, &note) == 6 && !memcmp(buf, "aBcdEf", 6));
    expect("/anchor", "!z", 2);
    size_t count = db->count, redone = db->state.redone, edits = db->state.edits;
    OK(merge(db, rev));
    assert(db->state.redone == redone && db->count == count && db->state.edits == edits);
    git_oid live, cold;
    OK(view_tree(db, &live));
    bind_store(&stale);
    assert(operations.mkdir("/obsolete", 0755) == -ESTALE);
    OK(store_close(&stale));
    bind_store(db);
    OK(store_close(db));
    OK(store_open(db, path));
    OK(view_tree(db, &cold));
    assert(git_oid_equal(&cold, &live));
}
static void reconsider(Store *db) {
    struct stat st;
    OK(operations.getattr("/b/a", &st, NULL));
    size_t before = db->count, edits = db->state.edits, redone = db->state.redone;
    OK(merge(db, "refs/peers/middle"));
    assert(db->count == before + 1 && db->state.edits == edits);
    assert(db->state.redone == redone + 1);
    OK(operations.getattr("/a/b", &st, NULL));
}

int main(int argc, char **argv) {
    assert(argc == 3);
    assert(git_libgit2_init() > 0);
    OK(git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, 1));
    Store db;
    OK(store_open(&db, argv[2]));
    bind_store(&db);
    if (!strncmp(argv[1], "serve", 5)) {
        OK(store_claim_mount(&db));
        if (argv[1][5])
            OK(vfs_splice("/note", argv[1][5] == 'A' ? 0 : 1, 1, argv[1] + 5, 1));
        OK(live_loop(&db, NULL));
    } else if (!strcmp(argv[1], "local"))
        local(&db, argv[2]);
    else if (!strcmp(argv[1], "warm-left"))
        warm(&db, argv[2], "refs/peers/right", true);
    else if (!strcmp(argv[1], "warm-right"))
        warm(&db, argv[2], "refs/peers/left", false);
    else if (!strcmp(argv[1], "reconsider"))
        reconsider(&db);
    else if (!strcmp(argv[1], "third"))
        third();
    else if (!strncmp(argv[1], "order-", 6))
        permutation(&db, argv[2], argv[1] + 6);
    else if (!strcmp(argv[1], "base"))
        base();
    else if (!strcmp(argv[1], "left"))
        branch(true);
    else if (!strcmp(argv[1], "right"))
        branch(false);
    else if (!strcmp(argv[1], "early"))
        OK(operations.rename("/a", "/b/a", 0));
    else if (!strcmp(argv[1], "middle"))
        OK(operations.rename("/b/a", "/a", 0));
    else if (!strcmp(argv[1], "late")) {
        /* Two independent events put this move strictly after "middle". */
        create("/unrelated", "x");
        OK(operations.rename("/b", "/a/b", 0));
    } else
        abort();
    OK(store_close(&db));
    git_libgit2_shutdown();
    return 0;
}
