#include "am.h"
#include <assert.h>

typedef struct {
    uint32_t to;
    enum Message type;
    uint64_t id;
} Sent;
static Sent sent[32];
static int count;
static void record(void *ctx, uint32_t to, enum Message type, uint64_t id) {
    (void)ctx;
    assert(count < 32);
    sent[count++] = (Sent){to, type, id};
}

int main(void) {
    Waves w = {0};
    /* A root with three neighbors. Repeated or out-of-wave replies
     * cannot take the place of the slowest branch. */
    am_receive(&w, 1, 7, 0, ACKME, 100, record, NULL);
    assert(count == 1 && sent[0].type == ACKME && sent[0].to == 7);
    am_receive(&w, 2, 7, 1, LOCAL, 100, record, NULL);
    am_receive(&w, 3, 7, 1, LOCAL, 100, record, NULL);
    am_receive(&w, 4, 7, 2, LOCAL, 100, record, NULL);
    am_receive(&w, 5, 7, 4, LOCAL, 99, record, NULL);
    am_receive(&w, 6, 7, 4, GLOBAL, 100, record, NULL);
    assert(!w.acknowledged && count == 1);
    am_receive(&w, 7, 7, 4, LOCAL, 100, record, NULL);
    assert(w.acknowledged && count == 2 && sent[1].type == GLOBAL && sent[1].to == 7);
    w = (Waves){0};
    count = 0;
    /* Parent=1, tree child=4, crossing edge=2. */
    am_receive(&w, 1, 7, 1, ACKME, 4, record, NULL);
    assert(count == 1 && sent[0].to == 6 && sent[0].type == ACKME);
    am_receive(&w, 2, 7, 2, ACKME, 4, record, NULL);
    am_receive(&w, 3, 7, 1, GLOBAL, 4, record, NULL);
    assert(count == 1 && !w.acknowledged);
    am_receive(&w, 4, 7, 4, LOCAL, 4, record, NULL);
    assert(count == 2 && sent[1].to == 1 && sent[1].type == LOCAL);
    am_receive(&w, 5, 7, 2, GLOBAL, 4, record, NULL);
    assert(count == 2 && !w.acknowledged);
    am_receive(&w, 6, 7, 1, GLOBAL, 4, record, NULL);
    assert(count == 3 && w.acknowledged && sent[2].to == 4 && sent[2].type == GLOBAL);
    /* Cancellation and expiry both invalidate outstanding replies. */
    w = (Waves){0};
    am_receive(&w, 7, 3, 1, GLOBAL, 4, record, NULL);
    am_receive(&w, 8, 3, 0, ACKME, 5, record, NULL);
    am_receive(&w, 9, 3, 1, LOCAL, 5, record, NULL);
    am_receive(&w, 30009, 3, 2, LOCAL, 5, record, NULL);
    assert(!w.acknowledged);

    uint8_t edge[EDGE_BYTES];
    Ledger l = {0};
    edge_encode(edge, (Edge){99, 1, 2, 2});
    assert(am_join(&l, edge, sizeof(edge)) == 1);
    edge_encode(edge, (Edge){99, 1, 2, 1});
    assert(am_join(&l, edge, sizeof(edge)) == 1 && l.edges[0].broken == 3);
    edge_encode(edge, (Edge){99, 1, 2, 0});
    assert(!am_join(&l, edge, sizeof(edge)) && l.edges[0].broken == 3);
    edge_encode(edge, (Edge){99, 3, 2, 1});
    assert(am_join(&l, edge, sizeof(edge)) == -EBADMSG && l.edges[0].broken == 3);
    free(l.edges);
    puts("ok  duplicate, premature, crossing and expired ACKs, monotone fissures");
}
