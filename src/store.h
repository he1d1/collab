#pragma once
#include "crdt.h"
#include <git2.h>

/* The frontier is the maximal antichain of known commits, in OID order.
 * main is a compatibility ref, not the authoritative merged view. */
typedef struct {
    git_oid *ids;
    size_t count;
    git_oid main;
} Frontier;

typedef struct {
    Id id;
    git_oid fingerprint;
    uint32_t reserved;
    uint64_t first_clock; /* first GR02 record for this writer */
} Version;

typedef struct {
    struct Record *items; /* all operations sorted by ID, including the WAL */
    size_t count, capacity;
    int backing; /* scratch descriptor + 1, zero for the heap */
    bool heap_only;
    Id *tips;
    size_t ntips, tip_cap;
    Version *writers; /* sorted by replica */
    size_t nwriters, writer_cap;
    git_oid legacy;
    bool legacy_dirty;
} OpGraph;

typedef struct {
    git_repository *repo;
    Frontier heads;
    State state;
    OpGraph ops;
    size_t count;   /* published operations */
    Id recent_edit; /* nonzero only when the most recent arrival was a byte edit */
    uint64_t replica;
    struct Journal *wal; /* owns the writer lock while a batch is pending */
    struct Project *project;
    struct Plan *plan;
    size_t cached, compacted;
    struct ArchiveJob *job;
    bool seeding; /* deterministic import of the shared Git base */
    bool indexing, maintenance;
    State *prepared_undo;
    bool loading; /* defer cancellations until a cold batch is indexed */
    bool failed;
    int mount_lock; /* locked directory fd plus one, zero when offline */
} Store;

int store_claim_mount(Store *);
int store_init(const char *path);
int store_open(Store *, const char *path);
int store_history(Store *, const char *, const git_oid *, size_t);
int store_close(Store *);
int store_checkpoint(Store *);
int save(Store *, Event *);
int merge(Store *, const char *rev);
int integrate(Store *, const git_oid *tip);
int view_tree(Store *, git_oid *out);
