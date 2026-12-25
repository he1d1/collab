#pragma once
#ifdef __APPLE__
/* The private stream carries fixed-size records in a strict order. */
#define PAIR_RECV MSG_WAITALL
#else
#define PAIR_RECV MSG_TRUNC
#endif
#include "identity.h"
#include <sys/types.h>
#include <time.h>

/* Private socket pair between daemon and connector. Only the fixed bytes in
 * Invitation cross the direct channel. Never send the seeds over signaling. */
typedef struct {
    char version[4], branch[256];
    unsigned char base[20];
} Invitation;
typedef struct {
    Invitation offer;
    unsigned char host[KEY_BYTES],
        ticket[KEY_BYTES]; /* host seed locally, public key on join */
    time_t expires;
    bool guest, yes;
    int runtime; /* inherited private directory descriptor or -1 */
} Pair;
int identity_seed(Identity *, const unsigned char *);
void identity_hex(char out[65], const unsigned char *);
