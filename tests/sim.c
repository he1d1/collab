/* Deterministic scheduler backend. All repositories, Git objects and WAL
 * writes are real. Python supplies the partition and delivery schedule. */
#include "internal.h"
#include "vfs.h"
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_PEERS = 10 };
static Store peer[MAX_PEERS];
static unsigned peers, line;
static size_t total, deliveries, crashes, streams;
static time_t now = 1700000000;
time_t __wrap_time(time_t *out) {
    if (out)
        *out = now;
    return now;
}
int __wrap_git_signature_now(git_signature **out, const char *name, const char *email) {
    return git_signature_new(out, name, email, now, 0);
}
static void fail(const char *reason, int code) {
    fprintf(stderr, "FAIL %s (code %d, line %u)\n", reason, code, line);
    exit(1);
}
#define CHECK(x)                                                                               \
    do {                                                                                       \
        if (!(x))                                                                              \
            fail(#x, 0);                                                                       \
    } while (0)
#define OK(x)                                                                                  \
    do {                                                                                       \
        int result = (x);                                                                      \
        if (result)                                                                            \
            fail(#x, result);                                                                  \
    } while (0)

static void open_peer(unsigned i, bool init) {
    char path[32];
    snprintf(path, sizeof(path), "peer%u.git", i);
    if (init)
        OK(store_init(path));
    OK(store_open(&peer[i], path));
    OK(store_claim_mount(&peer[i]));
    peer[i].replica = 100 + i;
    bind_store(&peer[i]);
}
static void validate(State *s) {
    CHECK(s->count && zero(s->nodes[0]->id) && !s->nodes[0]->parent);
    for (size_t i = 0; i < s->count; i++) {
        Node *n = s->by_id[i];
        CHECK(n->ino && n->ino <= s->count && s->nodes[n->ino - 1] == n);
        if (i)
            CHECK(compare(s->by_id[i - 1]->id, n->id) < 0);
        Node *slow = n, *fast = n;
        while (fast && fast->parent) {
            slow = slow->parent;
            fast = fast->parent->parent;
            CHECK(!fast || slow != fast);
        }
        if (n->parent) {
            CHECK(S_ISDIR(n->parent->mode));
            CHECK(child(s, n->parent, n->visible) == n);
        }
    }
}

static void compare_text(const Rope *a, const Rope *b) {
    size_t n = rope_size(a);
    CHECK(n == rope_size(b));
    for (size_t i = 0; i < n; i++) {
        unsigned char x, y;
        CHECK(rope_read(a, i, &x, 1) == 1 && rope_read(b, i, &y, 1) == 1 && x == y);
        /* The predecessor of i+1 is the stable identity of byte i.
         * Span splits and treap priorities can legitimately differ. */
        Edit p = {0}, q = {0};
        OK(rope_plan(a, i + 1, 0, NULL, 0, &p));
        OK(rope_plan(b, i + 1, 0, NULL, 0, &q));
        CHECK(!compare(p.after, q.after) && p.offset == q.offset);
    }
}
static void equal(Store *a, Store *b, bool archived) {
    CHECK(a->ops.count == total && b->ops.count == total);
    CHECK(a->ops.ntips == b->ops.ntips && a->ops.nwriters == b->ops.nwriters);
    CHECK(!memcmp(a->ops.tips, b->ops.tips, a->ops.ntips * sizeof(Id)));
    CHECK(!memcmp(a->ops.writers, b->ops.writers, a->ops.nwriters * sizeof(Version)));
    if (archived) {
        CHECK(a->count == total && b->count == total);
        CHECK(a->heads.count == b->heads.count);
        CHECK(!memcmp(a->heads.ids, b->heads.ids, a->heads.count * sizeof(git_oid)));
    }
    CHECK(a->state.count == b->state.count);
    CHECK(!compare(a->state.last, b->state.last));
    git_oid x, y;
    OK(view_tree(a, &x));
    OK(view_tree(b, &y));
    CHECK(git_oid_equal(&x, &y));
    for (size_t i = 0; i < a->state.count; i++) {
        Node *p = a->state.by_id[i], *q = b->state.by_id[i];
        CHECK(!compare(p->id, q->id) && p->mode == q->mode);
        CHECK(!compare(p->mode_version, q->mode_version));
        CHECK(!compare(p->modified.version, q->modified.version) &&
              p->modified.value == q->modified.value);
        CHECK(!compare(p->children_changed.version, q->children_changed.version) &&
              p->children_changed.value == q->children_changed.value);
        CHECK(!p->parent == !q->parent);
        if (p->parent) {
            CHECK(!compare(p->parent->id, q->parent->id));
            CHECK(!strcmp(p->name, q->name) && !strcmp(p->visible, q->visible));
        }
        compare_text(&p->content, &q->content);
    }
}

/* A packet identifies immutable commits at send time. Delay, reorder or
 * duplicate reception without reading a newer sender frontier. */
typedef struct {
    unsigned src;
    size_t count;
    git_oid ids[MAX_PEERS];
} Packet;
static Packet capture(unsigned src) {
    Store *db = &peer[src];
    Packet p = {.src = src, .count = db->heads.count};
    if (db->wal) {
        p.count = 1;
        OK(stage_pending(db, p.ids));
    } else {
        CHECK(p.count <= MAX_PEERS);
        memcpy(p.ids, db->heads.ids, p.count * sizeof(git_oid));
    }
    return p;
}
static void receive(unsigned dst, const Packet *p) {
    if (!p->count || dst == p->src)
        return;
    Store *db = &peer[dst];
    OK(copy_objects(db->repo, peer[p->src].repo, p->ids, p->count));
    for (size_t i = 0; i < p->count; i++) {
        OK(integrate(db, &p->ids[i]));
        validate(&db->state);
        deliveries++;
    }
}

/* Both concurrent and checkpointed edits travel as raw operations.
 * An explicitly staged Git batch may be published before accepting a
 * new event. Every other operation-only transfer must leave refs alone. */
static void transfer_ops(Store *dst, Store *src) {
    PacketData p;
    do {
        OK(stream_read(src, dst->ops.writers, dst->ops.nwriters, &p));
        git_oid before = dst->heads.main;
        size_t known = dst->ops.count;
        bool sealed = dst->wal && dst->wal->staged.index;
        p.data[p.size - 1] ^= 1;
        CHECK(stream_apply(dst, p.data, p.size) == -EBADMSG);
        CHECK(dst->ops.count == known);
        p.data[p.size - 1] ^= 1;
        OK(stream_apply(dst, p.data, p.size));
        size_t received = dst->ops.count;
        OK(stream_apply(dst, p.data, p.size));
        CHECK(dst->ops.count == received);
        CHECK(sealed || git_oid_equal(&dst->heads.main, &before));
        validate(&dst->state);
        if (received > known)
            streams++;
        free(p.data);
    } while (p.more);
}

static void initialize(void) {
    for (unsigned i = 0; i < peers; i++)
        open_peer(i, true);
    Store *db = peer;
    bind_store(db);
    OK(operations.mkdir("/a", 0755));
    OK(operations.mkdir("/b", 0755));
    OK(operations.create("/note", 0644, NULL));
    OK(vfs_splice("/note", 0, 0, "abcdef", 6));
    OK(operations.create("/other", 0644, NULL));
    OK(store_checkpoint(db));
    total = db->count;
    Packet base = capture(0);
    for (unsigned i = 1; i < peers; i++)
        receive(i, &base);
}

static void crash(unsigned i) {
    Store *db = &peer[i];
    /* Transfer ownership of the pending batch to a child, have it
     * acknowledge an additional edit and die without a clean shutdown. */
    size_t expected = db->count + (db->wal ? db->wal->count : 0) + 1;
    char name[48];
    snprintf(name, sizeof(name), "crash-%u", line);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        if (create_at(db->state.nodes[0], name, S_IFREG | 0600, NULL))
            _exit(2);
        raise(SIGKILL);
        _exit(3);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGKILL);
    /* Parent has an obsolete in-memory copy. Drop it without flushing. */
    journal_close(db);
    OK(store_close(db));
    open_peer(i, false);
    CHECK(db->count == expected && !db->wal);
    CHECK(child(&db->state, db->state.nodes[0], name));
    total++;
    crashes++;
}

enum Pick { FILE_NODE, DIRECTORY, LINKED };
static Node *pick(State *s, enum Pick kind, unsigned which) {
    for (unsigned pass = 0; pass < 2; pass++) {
        unsigned count = 0;
        for (size_t i = 0; i < s->count; i++) {
            Node *n = s->by_id[i];
            if (kind == FILE_NODE   ? !S_ISREG(n->mode)
                : kind == DIRECTORY ? !S_ISDIR(n->mode) || (i && !n->parent)
                                    : !n->parent)
                continue;
            if (pass && count == which)
                return n;
            count++;
        }
        if (!count)
            return NULL;
        which %= count;
    }
    return NULL;
}
static void mutate(Store *db, const char *op, unsigned a, unsigned b, unsigned c) {
    State *s = &db->state;
    Id previous = s->last;
    char name[32];
    snprintf(name, sizeof(name), "n%u", c % 16);
    Node *dir = pick(s, DIRECTORY, b), *n = pick(s, LINKED, a);
    int rc = 0;
    if (!strcmp(op, "file") || !strcmp(op, "dir")) {
        rc = create_at(dir, name, *op == 'f' ? S_IFREG | 0644 : S_IFDIR | 0755, NULL);
    } else if (!strcmp(op, "move")) {
        if (n)
            rc = rename_at(n, dir, name, 0);
    } else if (!strcmp(op, "remove")) {
        if (n)
            rc = remove_at(n, S_ISDIR(n->mode));
    } else if (!strcmp(op, "cycle")) {
        Node *from = find_id(s, (Id){1 + a % 2, 100});
        Node *to = find_id(s, (Id){2 - a % 2, 100});
        if (from && from->parent && to)
            rc = rename_at(from, to, a % 2 ? "b" : "a", 0);
    } else if (!strcmp(op, "mode")) {
        if (n) {
            VfsFile fi = {.fh = n->ino};
            rc = operations.chmod(NULL, c & 0777, &fi);
        }
    } else if (!strcmp(op, "edit")) {
        /* An open file remains writable after rename or unlink. Bias
         * toward the shared initial rope to exercise concurrent anchors. */
        n = pick(s, FILE_NODE, (a % 3) ? 0 : a / 3);
        CHECK(n);
        size_t len = rope_size(&n->content);
        unsigned char bytes[5] = {c, c >> 8, c >> 16, c >> 24, 0};
        size_t insert = (c >> 3) % 6, del = c % 5;
        if (!insert && !del)
            insert = 1;
        Event e = {.kind = EDIT, .target = n->id};
        OK(rope_plan(&n->content, b % (len + 1), del, bytes, insert, &e.edit));
        if (e.edit.count || e.edit.length)
            OK(save(db, &e));
        event_free(&e);
    } else
        fail("unknown action", 0);
    if (rc && rc != -EEXIST && rc != -EINVAL && rc != -EISDIR && rc != -ENOTDIR &&
        rc != -ENOTEMPTY)
        fail(op, rc);
    if (compare(previous, s->last))
        total++;
    validate(s);
}

static void settle(unsigned order) {
    /* Heal on operation identity alone. Check convergence BEFORE the
     * archival Git exchange can repair missing or incorrectly ordered edits. */
    for (unsigned i = 0; i < peers; i++) {
        for (unsigned j = 0; j < peers; j++) {
            unsigned src = (order + i + j) % peers;
            if (src != i)
                transfer_ops(&peer[i], &peer[src]);
        }
    }
    for (unsigned i = 1; i < peers; i++)
        equal(peer, &peer[i], false);
    Packet final[MAX_PEERS];
    for (unsigned i = 0; i < peers; i++) {
        OK(store_checkpoint(&peer[i]));
        final[i] = capture(i);
    }
    for (unsigned i = 0; i < peers; i++) {
        for (unsigned j = 0; j < peers; j++)
            receive(i, &final[(order + i + j) % peers]);
        validate(&peer[i].state);
    }
    for (unsigned i = 1; i < peers; i++)
        equal(peer, &peer[i], true);
    /* Keep a warm oracle until every other peer has replayed from disk. */
    for (unsigned i = peers; i-- > 0;) {
        OK(store_close(&peer[i]));
        open_peer(i, false);
        validate(&peer[i].state);
        equal(&peer[i], &peer[i ? 0 : 1], true);
    }
}
int main(int argc, char **argv) {
    CHECK(argc == 3);
    peers = strtoul(argv[1], NULL, 10);
    CHECK(peers >= 2 && peers <= MAX_PEERS);
    CHECK(git_libgit2_init() > 0);
    OK(git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, 1));
    initialize();
    char op[20];
    unsigned i, a, b, c;
    Packet *packets = NULL;
    size_t capacity = 0;
    while (scanf("%19s %u %u %u %u", op, &i, &a, &b, &c) == 5) {
        line++;
        now++;
        CHECK(i < peers);
        Store *db = &peer[i];
        bind_store(db);
        if (!strcmp(op, "send") || !strcmp(op, "recv")) {
            CHECK(a < 1000000);
            if (a >= capacity) {
                size_t next = 2 * (size_t)a + 16;
                Packet *v = reallocarray(packets, next, sizeof(Packet));
                CHECK(v);
                memset(v + capacity, 0, (next - capacity) * sizeof(Packet));
                packets = v;
                capacity = next;
            }
            if (*op == 's')
                packets[a] = capture(i);
            else
                receive(i, &packets[a]);
        } else if (!strcmp(op, "stream")) {
            CHECK(a < peers);
            transfer_ops(db, &peer[a]);
        } else if (!strcmp(op, "crash"))
            crash(i);
        else if (!strcmp(op, "flush"))
            OK(store_checkpoint(db));
        else
            mutate(db, op, a, b, c);
    }
    CHECK(feof(stdin));
    free(packets);
    settle(strtoul(argv[2], NULL, 10) % peers);
    git_oid tree;
    OK(view_tree(peer, &tree));
    printf("ok  %u peers, %zu events, %zu deliveries, %zu streams, %zu crashes, %zu heads, "
           "tree %s\n",
           peers, total, deliveries, streams, crashes, peer->heads.count,
           git_oid_tostr_s(&tree));
    for (i = 0; i < peers; i++)
        OK(store_close(&peer[i]));
    git_libgit2_shutdown();
    return 0;
}
