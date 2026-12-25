#include "project.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include <zlib.h>

/* Exercise publication races without relying on wall-clock sleeps. */
static void append(Store *s, uint8_t byte) {
    Event e = {.kind = EDIT, .target = s->state.nodes[1]->id};
    assert(!rope_plan(&s->state.nodes[1]->content, 0, 1, &byte, 1, &e.edit));
    assert(!save(s, &e));
    event_free(&e);
}

static void open_bare(const char *path, Store *s, Project *p) {
    git_repository *repo = NULL;
    assert(access(path, F_OK) < 0 && errno == ENOENT);
    assert(!git_repository_init(&repo, path, 1));
    git_repository_free(repo);
    assert(!project_open(p, s, path, NULL, false));
}

/* The original GS01 encoder provides an independent one-shot oracle
 * for the streaming digest, zlib framing, and state boundaries. */
static PacketData pack(const uint8_t *raw, size_t size) {
    uLongf len = compressBound(size);
    uint8_t *data = malloc(28 + len);
    assert(data);
    memcpy(data, "GS01", 4);
    uint32_t n = htonl(size);
    memcpy(data + 4, &n, 4);
    git_oid id;
    assert(!git_odb_hash(&id, raw, size, GIT_OBJECT_BLOB));
    memcpy(data + 8, id.id, 20);
    assert(compress2(data + 28, &len, raw, size, 1) == Z_OK);
    return (PacketData){.data = data, .size = 28 + len};
}

static void check_stream(Store *b, const git_oid *expected, SeedImage image) {
    uint32_t word;
    memcpy(&word, image.data + 4, 4);
    uLongf n = ntohl(word);
    uint8_t *raw = malloc(n + 1);
    assert(raw && uncompress(raw, &n, image.data + 28, image.size - 28) == Z_OK &&
           n == ntohl(word));
    git_oid oid;
    assert(!git_odb_hash(&oid, raw, n, GIT_OBJECT_BLOB));
    assert(!memcmp(oid.id, image.data + 8, 20));
    git_oid tip = b->heads.main;
    uint8_t *extra = malloc(2 * image.size);
    assert(extra);
    memcpy(extra, image.data, image.size);
    memcpy(extra + image.size, image.data + 28, image.size - 28);
    assert(take_seed(b, expected, extra, image.size + 1) == -EBADMSG);
    assert(take_seed(b, expected, extra, 2 * image.size - 28) == -EBADMSG);
    uint32_t lengths[] = {n - 1, n + 1, MAX_IMAGE + 1, 0};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(*lengths); i++) {
        uint32_t len = htonl(lengths[i]);
        memcpy(extra + 4, &len, 4);
        assert(take_seed(b, expected, extra, image.size) < 0);
    }
    free(extra);

    /* Valid envelope with a truncated or overlong state must also fail.
     * This exercises the second pass after the segment has been decoded. */
    raw[n] = 42;
    PacketData short_state = pack(raw, n - 1), long_state = pack(raw, n + 1);
    assert(take_seed(b, expected, short_state.data, short_state.size) < 0);
    assert(take_seed(b, expected, long_state.data, long_state.size) < 0);
    free(short_state.data);
    free(long_state.data);
    memset(raw + 40, 255, 4);
    PacketData invalid = pack(raw, n);
    assert(take_seed(b, expected, invalid.data, invalid.size) < 0);
    free(invalid.data);
    free(raw);
    assert(!b->ops.count && git_oid_equal(&b->heads.main, &tip) && !b->failed);
}

int main(int argc, char **argv) {
    assert(argc == 3 && git_libgit2_init() >= 0);
    Store a, b;
    Project pa, pb;
    open_bare(argv[1], &a, &pa);
    open_bare(argv[2], &b, &pb);
    Event create = {.kind = CREATE, .mode = S_IFREG | 0644, .name = "file"};
    assert(!save(&a, &create));
    for (int i = 0; i < 80; i++)
        append(&a, i);
    assert(!store_checkpoint(&a));
    git_oid tip = a.heads.main;
    assert(!archive_schedule(&a));
    append(&a, 123);
    assert(!archive_poll(&a, true));
    assert(git_oid_equal(&a.heads.main, &tip) && a.ops.count == 82);
    assert(!store_checkpoint(&a));
    assert(!archive_schedule(&a));
    assert(!archive_poll(&a, true));
    assert(a.compacted == 82 && a.state.pruned);
    assert(a.ops.nwriters == 1);
    uint8_t vector[20 + PROOF_BYTES];
    memcpy(vector, pa.scope.id, 20);
    version_pack(vector + 20, a.ops.writers);
    git_oid expected, wrong = {0};
    assert(!git_odb_hash(&expected, vector, sizeof(vector), GIT_OBJECT_BLOB));
    SeedImage image = {0};
    assert(!make_seed(&a, &expected, &image));
    check_stream(&b, &expected, image);
    tip = b.heads.main;
    assert(take_seed(&b, &expected, image.data, image.size - 1) < 0);
    image.data[8] ^= 1;
    assert(take_seed(&b, &expected, image.data, image.size) < 0);
    image.data[8] ^= 1;
    assert(take_seed(&b, &wrong, image.data, image.size) < 0);
    pb.scope.id[0] ^= 1;
    assert(take_seed(&b, &expected, image.data, image.size) < 0);
    pb.scope.id[0] ^= 1;
    assert(git_oid_equal(&b.heads.main, &tip) && b.ops.count == 0);
    image_free(&image);
    /* An indivisible record can exceed the normal segment target.
     * Use binary data that expands the compressed buffer several times. */
    size_t len = BATCH_BYTES + 173;
    uint8_t *bytes = malloc(len), *copy = malloc(len);
    assert(bytes && copy);
    unsigned seed = 648;
    for (size_t i = 0; i < len; i++)
        bytes[i] = rand_r(&seed);
    Event e = {.kind = EDIT, .target = a.state.nodes[1]->id};
    assert(!rope_plan(&a.state.nodes[1]->content, 0, 1, bytes, len, &e.edit));
    assert(!save(&a, &e));
    event_free(&e);
    version_pack(vector + 20, a.ops.writers);
    assert(!git_odb_hash(&expected, vector, sizeof(vector), GIT_OBJECT_BLOB));
    assert(!make_seed(&a, &expected, &image) && image.size > BATCH_BYTES);
    assert(!take_seed(&b, &expected, image.data, image.size));
    assert(!a.failed && !b.failed && b.ops.count == 83);
    assert(rope_read(&b.state.nodes[1]->content, 0, copy, len) == len &&
           !memcmp(bytes, copy, len));
    free(copy);
    free(bytes);
    append(&b, 124);
    assert(take_seed(&b, &expected, image.data, image.size) < 0);
    assert(!store_checkpoint(&b));
    assert(take_seed(&b, &expected, image.data, image.size) < 0);
    assert(b.ops.count == 84);
    image_free(&image);
    assert(!store_close(&a) && !store_close(&b));
    project_free(&pa);
    project_free(&pb);
    git_libgit2_shutdown();
    puts("ok  GS01 streaming, legacy digest, strict lengths, large binary record and state");
    puts(
        "ok  stale background result, corrupt, stale, foreign and nonempty checkpoint refusal");
}
