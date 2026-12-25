#include "internal.h"
#include "vfs.h"
#include <assert.h>

#define OK(call) assert((call) == 0)

static void start(Store *db, const char *name, uint64_t writer) {
    OK(store_init(name));
    OK(store_open(db, name));
    db->replica = writer;
}
static PacketData delta(Store *from, Store *to) {
    PacketData p;
    OK(stream_read(from, to->ops.writers, to->ops.nwriters, &p));
    return p;
}
static void send_once(Store *from, Store *to) {
    PacketData p = delta(from, to);
    assert(!p.more);
    OK(stream_apply(to, p.data, p.size));
    free(p.data);
}
static void edit(Store *db, size_t pos, const char *s) {
    bind_store(db);
    OK(vfs_splice("/note", pos, 0, s, strlen(s)));
}
static void equal_ops(Store *a, Store *b) {
    assert(a->ops.count == b->ops.count);
    assert(a->ops.nwriters == b->ops.nwriters);
    assert(!memcmp(a->ops.writers, b->ops.writers, a->ops.nwriters * sizeof(Version)));
    assert(a->ops.ntips == b->ops.ntips);
    assert(!memcmp(a->ops.tips, b->ops.tips, a->ops.ntips * sizeof(Id)));
}
static void concurrency(void) {
    Store a, b, c, forked;
    start(&a, "one", 11);
    start(&b, "two", 22);
    start(&c, "three", 33);
    start(&forked, "forked", 11);
    bind_store(&a);
    OK(operations.create("/note", 0644, NULL));
    send_once(&a, &b);
    send_once(&a, &c);
    send_once(&a, &forked);
    edit(&a, 0, "left");
    edit(&b, 0, "right");
    edit(&forked, 0, "conflict");
    edit(&forked, 0, "different clock");
    PacketData bad;
    assert(stream_read(&forked, a.ops.writers, a.ops.nwriters, &bad) == -EEXIST);
    bad = delta(&a, &forked);
    assert(stream_apply(&forked, bad.data, bad.size) == -EEXIST);
    free(bad.data);

    /* Capture concurrent messages before applying either, deliver twice.
     * No operation knows the other's ID until the next edit. */
    PacketData x = delta(&a, &b), y = delta(&b, &a);
    OK(stream_apply(&a, y.data, y.size));
    OK(stream_apply(&b, x.data, x.size));
    OK(stream_apply(&a, y.data, y.size));
    equal_ops(&a, &b);
    assert(!a.count && !b.count && a.ops.ntips == 2 && a.wal->count == 3);
    assert(a.ops.tips[0].clock == 2 && a.ops.tips[0].replica == 11);
    assert(a.ops.tips[1].clock == 2 && a.ops.tips[1].replica == 22);
    edit(&a, 0, "joined");
    PacketData join = delta(&a, &b);
    assert(a.ops.ntips == 1 && a.ops.tips[0].clock == 3);
    assert(stream_apply(&c, join.data, join.size) == -ENODATA);
    assert(c.ops.count == 1 && c.wal->count == 1 && !c.failed);
    OK(stream_apply(&c, x.data, x.size));
    assert(stream_apply(&c, join.data, join.size) == -ENODATA);
    OK(stream_apply(&c, y.data, y.size));
    OK(stream_apply(&c, join.data, join.size));
    equal_ops(&a, &c);
    free(x.data);
    free(y.data);
    free(join.data);

    /* A checkpoint relocates the same operation. B must be able to ask
     * for only the missing join even though its own WAL is still open. */
    OK(store_checkpoint(&a));
    send_once(&a, &b);
    assert(!b.count && b.wal->count == 4);
    equal_ops(&a, &b);
    edit(&b, 0, "more");
    send_once(&b, &a);
    send_once(&b, &c);
    equal_ops(&a, &b);
    equal_ops(&a, &c);
    OK(store_close(&a));
    OK(store_close(&b));
    OK(store_open(&a, "one"));
    OK(store_open(&b, "two"));
    equal_ops(&a, &b);
    equal_ops(&a, &c);
    assert(a.count == 5 && a.ops.ntips == 1 && a.ops.tips[0].replica == 22);
    OK(store_close(&a));
    OK(store_close(&b));
    OK(store_close(&c));
    OK(store_close(&forked));
    puts("ok  per-writer fork, concurrent tips, missing parents, join, retry and cold replay");
}

static void pages(void) {
    Store a, b;
    start(&a, "large", 55);
    start(&b, "empty", 66);
    bind_store(&a);
    OK(operations.create("/note", 0644, NULL));
    OK(operations.truncate("/note", BATCH_BYTES + 1, NULL));
    edit(&a, 0, "!");
    assert(a.count == 2 && a.wal->count == 1);
    PacketData first = delta(&a, &b);
    assert(first.more && first.size > BATCH_BYTES);
    OK(stream_apply(&b, first.data, first.size));
    free(first.data);
    assert(b.ops.count == 2 && !b.count);
    PacketData last = delta(&a, &b);
    assert(!last.more && last.size < 512);
    OK(stream_apply(&b, last.data, last.size));
    free(last.data);
    equal_ops(&a, &b);
    assert(!b.count && b.wal->count == 3);
    OK(store_close(&a));
    OK(store_close(&b));
    OK(store_open(&b, "empty"));
    bind_store(&b);
    char first_byte;
    assert(operations.read("/note", &first_byte, 1, 0, NULL) == 1 && first_byte == '!');
    OK(store_close(&b));
    puts("ok  paged transfer across checkpoints, oversize operation and small final delta");
}
int main(void) {
    assert(git_libgit2_init() > 0);
    OK(git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, 1));
    concurrency();
    pages();
    git_libgit2_shutdown();
    return 0;
}
