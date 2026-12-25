#pragma once
#include "store.h"
#include <stdio.h>
#ifndef __APPLE__
#include <sys/random.h>
#endif
#include <time.h>

#ifdef __APPLE__
typedef int CookieSize;
typedef int CookieResult;
#else
typedef size_t CookieSize;
typedef ssize_t CookieResult;
#endif

#define BRANCH "refs/heads/main"

static inline int git_failure(const char *fn) {
    const git_error *e = git_error_last();
    fprintf(stderr, "%s: %s\n", fn, e ? e->message : "Git error");
    return -EIO;
}
#define GIT(call)                                                                              \
    do {                                                                                       \
        if ((call) < 0) {                                                                      \
            rc = git_failure(#call);                                                           \
            goto done;                                                                         \
        }                                                                                      \
    } while (0)
#define TRY(call)                                                                              \
    do {                                                                                       \
        if ((rc = (call)) < 0)                                                                 \
            goto done;                                                                         \
    } while (0)

int read_heads(git_repository *, Frontier *);
int publish_head(Store *, const git_oid *, const char *, bool);
int lock_directory(Store *);
int lock_store(Store *);
int check_frontier(Store *);

#define WAL_FILE "gitrope.wal"
enum {
    DELTA_HEADER = 24,
    WAL_HEADER = 28,
    FRAME_HEADER = 12,
    BATCH_EVENTS = 64,
    BATCH_BYTES = 1024 * 1024
};
/* A prepared batch owns its unpublished operation index. The index is
 * installed only after all objects, including the commit, exist. */
typedef struct {
    git_oid tip;
    char message[80];
    struct Record *index;
} Batch;

typedef struct Journal {
    int fd, dir;
    Batch staged; /* a non-NULL index seals this journal until publication */
    size_t count, length, capacity;
    uint8_t bytes[]; /* starts with DELTA_HEADER reserved bytes for Git */
} Journal;

int journal_open(Store *, int dir, bool recovery);
int journal_append(Store *, const Event *);
int journal_retire(Store *);
void journal_close(Store *);
int journal_base(const Frontier *, uint8_t out[20]);
int frame_size(const uint8_t *, size_t remaining, size_t *payload);
int validate_journal(const uint8_t *, size_t, bool recover, size_t *valid, size_t *count);

int stage_pending(Store *, git_oid *);

int copy_objects(git_repository *dst, git_repository *src, const git_oid *tips, size_t count);

typedef struct Record {
    Id id;
    git_oid blob, fingerprint; /* zero blob means a live WAL offset */
    size_t skip, length;
    uint64_t next_clock; /* successor in this writer's chain, zero at the tip */
    bool legacy;
    uint8_t format;
    uint32_t parents;
    Id parent;
    int64_t authored;
    uint64_t first, prev_clock;
    Id cancels;
    bool archived;
} Record;
int op_payload(Store *, const Record *, git_blob **, const uint8_t **);
Record *op_lookup(OpGraph *, Id);
const Version *op_writer(const Version *, size_t, uint64_t);
int op_check(OpGraph *, const Event *, const git_oid *);
int op_accept(Store *, Record, const Event *);
void op_free(OpGraph *);
enum { INDEX_BLOCK = 16384 };
int op_reserve(Store *, size_t);
void op_release(OpGraph *);
void op_cool(OpGraph *);
void op_drop_block(OpGraph *, size_t);
/* Give the kernel completed blocks on long traversals. */
static inline void op_reverse_scan(OpGraph *g, size_t i) {
    if (g->backing && (i + 1) % INDEX_BLOCK == 0)
        op_drop_block(g, i + 1);
}
static inline void op_scan(OpGraph *g, size_t i) {
    if (g->backing && i && i % INDEX_BLOCK == 0)
        op_drop_block(g, i - INDEX_BLOCK);
}
int op_relocate(OpGraph *, const Record *, size_t, bool);
int op_prepare(Store *, Event *);
int op_cursor(Store *, git_oid *);
int ensure_journal(Store *);
typedef struct Plan {
    Event outer;
    size_t capacity;
} Plan;
int txn_run(Store *, const char *, Id, int (*)(Store *, void *), void *);
int txn_add(Store *, Event *);
int txn_visit(const Event *, int (*)(Event *, void *), void *);
int txn_apply(State *, const Event *);
int copy_state(State *, const State *);
int expand_state(Store *);
size_t retire_anchors(State *);
int state_archive(Store *, bool);
static inline size_t maintenance_interval(size_t count) {
    return count / 8 > 128 ? count / 8 : 128;
}
int write_state(FILE *, const State *);
int read_state(FILE *, State *, size_t);
int accept_archive(Store *, Record, Event *);

int take_seed(Store *, const git_oid *, const uint8_t *, size_t);
int load_cache(Store *, const git_oid *, size_t, git_oid *);
int history_cache(Store *, State *, const bool *, size_t, size_t *);
int validate_packet(const uint8_t *, size_t, unsigned);
int selective_undo(Store *, Id);
int rebuild(Store *, State *, size_t, const bool *, Id, bool);
int replay_cancel(Store *, State *, size_t, const bool *, const Event *);
int rewrite_archive(Store *);
int prune_archive(Store *);
int archive_commit(Store *, git_oid *);
int wire_payload(Store *, const Record *, git_blob **, uint8_t *);
enum { PROOF_OFFSET = 116 };

enum { PACKET_LIMIT = 2 * MAX_INSERT, VECTOR_LIMIT = 1024 * 1024 };
typedef struct {
    uint8_t *data;
    size_t size;
    bool more;
} PacketData;
enum { MAX_IMAGE = 512U * 1024 * 1024 };
/* Only the compressed seed uses a dedicated, releasable mapping. */
typedef struct {
    uint8_t *data;
    size_t size, capacity;
} SeedImage;
void image_free(SeedImage *);
int image_pack(SeedImage *, size_t, int (*)(FILE *, void *), void *);
int image_open(FILE **, size_t *, const uint8_t *, size_t);
int make_seed(Store *, const git_oid *, SeedImage *);
enum { PROOF_BYTES = 36 };
void version_pack(uint8_t *, const Version *);
void version_unpack(Version *, const uint8_t *);
int stream_read(Store *, const Version *, size_t, PacketData *);
int stream_apply(Store *, const uint8_t *, size_t);
int undo_author(Store *, const char *, Id *);

int archive_finish(git_repository *, git_treebuilder *, const git_oid *, git_oid *);

enum { ASYNC_RECORDS = 4096 };
int archive_prepare(Store *, Store *, git_oid *);
int archive_publish(Store *, Store *, const git_oid *);
int archive_schedule(Store *);
int archive_poll(Store *, bool);
size_t retire_state(State *);
int file_blob(git_oid *, git_odb *, Node *);
