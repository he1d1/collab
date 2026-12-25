#pragma once
#include "internal.h"
#ifndef __APPLE__
#include <endian.h>
#endif

enum { AM_LINKS = 32, AM_WAVES = 128 };
/* A local status snapshot. The daemon serves the durable operation count
 * separately so the CLI can spot a peer agent lagging behind the writer. */
typedef struct {
    uint64_t self, events, peers[AM_LINKS];
    uint32_t count, acked;
} Participants;

enum Message {
    HELLO = 1,
    WELCOME,
    FISSURE,
    HAVE,
    GET,
    UPDATE,
    MORE,
    ACKME,
    LOCAL,
    GLOBAL,
    GIT_TIP,
    GIT_WANT,
    GIT_PACK,
    GET_SEED,
    SEED,
    NO_SEED
};

typedef struct {
    uint64_t id;
    uint32_t parent, waiting, children; /* one bit per live connection */
    bool complete;
    int64_t expires;
} Wave;

typedef struct {
    Wave waves[AM_WAVES];
    bool acknowledged;
} Waves;

/* The caller scopes waves to one exact operation and connection snapshot.
 * Drop this entire table whenever either changes. from=0 starts a wave. */
typedef void (*Emit)(void *, uint32_t, enum Message, uint64_t);
void am_receive(Waves *, int64_t now, uint32_t links, uint32_t from, enum Message, uint64_t id,
                Emit, void *ctx);

typedef struct {
    uint64_t nonce, a, b, broken; /* bits 1,2 belong to the dialer and listener */
} Edge;
typedef struct {
    uint64_t self;
    Edge *edges;
    size_t count;
} Ledger;
enum { EDGE_BYTES = 32, LEDGER_LIMIT = 4 * 1024 * 1024 };
int am_load(int dir, Ledger *);
int am_save(int dir, const Ledger *);
int am_join(Ledger *, const uint8_t *, size_t);
void am_encode(uint8_t *, const Ledger *);
void edge_encode(uint8_t *, Edge);
int am_command(int argc, char **argv);

static inline uint64_t read64(const uint8_t *p) {
    uint64_t x;
    memcpy(&x, p, 8);
    return be64toh(x);
}
static inline void write64(uint8_t *p, uint64_t x) {
    x = htobe64(x);
    memcpy(p, &x, 8);
}
