#pragma once
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define LOG_NAME ".gitrope"
#define MAX_INSERT (64U * 1024 * 1024)

/* Clock orders causally related events. The replica ID breaks ties.
 * Zero is the root (or the start of a rope). */
typedef struct {
    uint64_t clock, replica;
} Id;
static inline int compare(Id a, Id b) {
    if (a.clock != b.clock)
        return a.clock < b.clock ? -1 : 1;
    return (a.replica > b.replica) - (a.replica < b.replica);
}
static inline bool zero(Id id) {
    return !id.clock && !id.replica;
}
void format_id(char out[33], Id id);

typedef struct {
    Id run;
    uint32_t start, length;
} Range;
typedef struct {
    Id after;
    uint32_t offset; /* one past the anchor byte in the original run */
    uint32_t count, length;
    Range *deleted;
    uint8_t *data;
} Edit;

typedef struct {
    struct Run *entries;
    struct Span *spans;
    uint32_t *runs; /* positions in entries, sorted by insertion ID */
    uint32_t root;
    size_t count, capacity, span_count, span_capacity;
} Rope;

size_t rope_size(const Rope *);
size_t rope_read(const Rope *, size_t, void *, size_t);
int rope_plan(const Rope *, size_t pos, size_t remove, const void *data, size_t len, Edit *);
int rope_apply(Rope *, Id, const Edit *);
void rope_free(Rope *);
size_t rope_retire(Rope *);

enum Kind { CREATE = 1, MOVE, REMOVE, EDIT, CHMOD, MTIME, TXN, CANCEL };
#define TX_LIMIT (96U * 1024 * 1024)
typedef struct {
    enum Kind kind;
    Id id, target, parent, replace;
    int64_t time;
    /* GR03 distinguishes the authored time from a user-specified mtime.
       The label is self-reported. The replica ID is the stable writer. */
    int64_t authored;
    char author[128];
    uint8_t restore[20];
    uint32_t mode;
    char name[256];
    Edit edit;
    /* Observed operation frontier, independent of the directory parent.
     * previous binds this writer's prefix even through a concurrent join. */
    bool causal;
    uint8_t previous[20];
    uint32_t parent_count;
    Id *parents;
} Event;

void event_free(Event *);
int encode(const Event *, uint8_t **, size_t *);
int decode(Event *, const void *, size_t);

typedef struct {
    Id version;
    int64_t value;
} Stamp;

typedef struct Node {
    Id id;
    struct Node *parent; /* NULL for trash and root */
    size_t ino;
    char name[256], visible[256];
    mode_t mode;
    Id mode_version;
    Stamp modified, children_changed;
    Rope content;
    struct BlobCache *cached_blob; /* owned by this node, invalidated on EDIT */
} Node;

typedef struct {
    Node **nodes; /* stable inode allocation order, even for late creates */
    Node **by_id; /* sorted, independent of arrival order */
    size_t count, capacity;
    Id last, floor; /* Moves before floor can be reloaded from the archive. */
    struct Move *moves;
    size_t move_count, move_capacity, applied_moves;
    bool batching, pruned;
    size_t redone, edits; /* integration counters */
} State;

int state_init(State *);
void state_free(State *);
bool valid_name(const char *);
Node *find_id(const State *, Id);
Node *child(const State *, const Node *, const char *);
bool below(Node *, Node *);
int apply(State *, const Event *);
void finish_moves(State *);
int event_id(const void *, size_t, Id *);

/* Pointer-free local checkpoint format. Dead spans retain anchors only. */
#include <stdio.h>
int rope_write_cache(FILE *, const Rope *);
int rope_read_cache(FILE *, Rope *, size_t *);
