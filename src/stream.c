#include "internal.h"
#include <arpa/inet.h>
#include <zlib.h>

/* Operation packet. CRC32 | proof count | Version proofs | a sequence
 * of (length, versioned record). Lengths are big endian. The version vector
 * represents contiguous writer histories, even with Lamport clock gaps. */
static void put32(uint8_t *p, uint32_t n) {
    n = htonl(n);
    memcpy(p, &n, 4);
}
static uint32_t get32(const uint8_t *p) {
    uint32_t n;
    memcpy(&n, p, 4);
    return ntohl(n);
}
/* first_clock is a local index hint. Only the writer tip and chain
 * fingerprint belong on the wire. */
void version_pack(uint8_t *p, const Version *v) {
    uint64_t clock = htobe64(v->id.clock), replica = htobe64(v->id.replica);
    memcpy(p, &clock, 8);
    memcpy(p + 8, &replica, 8);
    memcpy(p + 16, v->fingerprint.id, 20);
}

void version_unpack(Version *v, const uint8_t *p) {
    uint64_t clock, replica;
    memcpy(&clock, p, 8);
    memcpy(&replica, p + 8, 8);
    *v = (Version){.id = {be64toh(clock), be64toh(replica)}};
    memcpy(v->fingerprint.id, p + 16, 20);
}
static int match(OpGraph *g, const Version *v) {
    Record *r = op_lookup(g, v->id);
    return r && git_oid_equal(&r->fingerprint, &v->fingerprint) ? 0 : -EEXIST;
}

/* A record is either a slice of the current WAL or a slice of one
 * immutable Git blob. Checkpointing swaps locations without changing IDs. */
int op_payload(Store *db, const Record *r, git_blob **cache, const uint8_t **out) {
    size_t len;
    const uint8_t *data;
    if (git_oid_is_zero(&r->blob)) {
        if (!db->wal)
            return -EIO;
        data = db->wal->bytes;
        len = DELTA_HEADER + db->wal->length;
    } else {
        if (!*cache || !git_oid_equal(git_blob_id(*cache), &r->blob)) {
            git_blob_free(*cache);
            *cache = NULL;
            if (git_blob_lookup(cache, db->repo, &r->blob) < 0)
                return -EIO;
        }
        data = git_blob_rawcontent(*cache);
        len = git_blob_rawsize(*cache);
    }
    if (r->skip > len || r->length > len - r->skip)
        return -EBADMSG;
    *out = data + r->skip;
    return 0;
}

/* The archive stores a zero placeholder for the previous writer proof.
 * Recreate exactly the original bytes at the wire boundary. */
int wire_payload(Store *db, const Record *r, git_blob **cache, uint8_t *out) {
    const uint8_t *data = NULL;
    int rc = op_payload(db, r, cache, &data);
    if (rc)
        return rc;
    memcpy(out, data, r->length);
    if (r->archived && r->prev_clock) {
        Record *prev = op_lookup(&db->ops, (Id){r->prev_clock, r->id.replica});
        if (!prev || r->length < PROOF_OFFSET + 20)
            return -EBADMSG;
        memcpy(out + PROOF_OFFSET, prev->fingerprint.id, 20);
    }
    git_oid actual;
    if (r->archived && (git_odb_hash(&actual, out, r->length, GIT_OBJECT_BLOB) ||
                        !git_oid_equal(&actual, &r->fingerprint)))
        return -EBADMSG;
    return 0;
}

/* Merge the unseen suffixes in increasing Lamport order. Each heap
 * entry is the next missing event from one writer. A one-event update
 * never scans the entire history, including after a checkpoint. */
static void sift(Record **heap, size_t count, size_t i) {
    while (2 * i + 1 < count) {
        size_t k = 2 * i + 1;
        if (k + 1 < count && compare(heap[k + 1]->id, heap[k]->id) < 0)
            k++;
        if (compare(heap[i]->id, heap[k]->id) <= 0)
            return;
        Record *tmp = heap[i];
        heap[i] = heap[k];
        heap[k] = tmp;
        i = k;
    }
}

int stream_read(Store *db, const Version *have, size_t n, PacketData *out) {
    *out = (PacketData){0};
    if (db->failed)
        return -EIO;
    if (n > VECTOR_LIMIT / sizeof(Version))
        return -EFBIG;
    OpGraph *g = &db->ops;
    git_blob *cache = NULL;
    for (size_t i = 0; i < n; i++)
        if (!have[i].id.clock || !have[i].id.replica || have[i].reserved ||
            (i && have[i - 1].id.replica >= have[i].id.replica))
            return -EBADMSG;

    int rc = 0;
    size_t cap = 8 + n * sizeof(Version), size = 8;
    uint8_t *buf = malloc(cap);
    if (!buf)
        return -ENOMEM;
    Record **heap = calloc(g->nwriters ? g->nwriters : 1, sizeof(*heap));
    if (!heap) {
        free(buf);
        return -ENOMEM;
    }
    size_t active = 0;
    unsigned proofs = 0;
    /* The side with the longer chain must recognize the shorter tip.
     * Comparing only Lamport maxima could silently hide a writer fork. */
    for (size_t i = 0; i < n; i++) {
        const Version *v = op_writer(g->writers, g->nwriters, have[i].id.replica);
        if (!v)
            continue;
        if (v->id.clock >= have[i].id.clock) {
            TRY(match(g, &have[i]));
        } else {
            version_pack(buf + size, v);
            size += PROOF_BYTES;
            proofs++;
        }
    }
    put32(buf + 4, proofs);
    for (size_t i = 0; i < g->nwriters; i++) {
        const Version *w = &g->writers[i];
        const Version *v = op_writer(have, n, w->id.replica);
        if (!w->first_clock || (v && v->id.clock >= w->id.clock))
            continue;
        uint64_t clock = v ? op_lookup(g, v->id)->next_clock : w->first_clock;
        Record *first = op_lookup(g, (Id){clock, w->id.replica});
        if (!first) {
            rc = -EBADMSG;
            goto done;
        }
        heap[active++] = first;
    }
    for (size_t i = active / 2; i > 0; i--)
        sift(heap, active, i - 1);
    bool sent = false;
    while (active) {
        Record *r = heap[0];
        if (sent && (size >= BATCH_BYTES || r->length > PACKET_LIMIT - size - 4)) {
            out->more = true;
            break;
        }
        if (r->length > PACKET_LIMIT - size - 4) {
            rc = -EFBIG;
            goto done;
        }
        size_t end = size + 4 + r->length;
        if (end > cap) {
            cap = end > 2 * cap ? end : 2 * cap;
            uint8_t *grown = realloc(buf, cap);
            if (!grown) {
                rc = -ENOMEM;
                goto done;
            }
            buf = grown;
        }
        put32(buf + size, r->length);
        TRY(wire_payload(db, r, &cache, buf + size + 4));
        size = end;
        sent = true;
        if (r->next_clock) {
            heap[0] = op_lookup(g, (Id){r->next_clock, r->id.replica});
            if (!heap[0]) {
                rc = -EBADMSG;
                goto done;
            }
        } else
            heap[0] = heap[--active];
        sift(heap, active, 0);
    }
    put32(buf, crc32(0, buf + 4, size - 4));
    out->data = buf;
    out->size = size;
    buf = NULL;
done:
    free(heap);
    free(buf);
    git_blob_free(cache);
    return rc;
}

static int accept_payload(Store *db, const uint8_t *p, size_t n) {
    if (n < 4 || (memcmp(p, "GR02", 4) && memcmp(p, "GR03", 4) && memcmp(p, "GR04", 4) &&
                  memcmp(p, "GR05", 4)))
        return -EBADMSG;
    git_oid oid;
    if (git_odb_hash(&oid, p, n, GIT_OBJECT_BLOB) < 0)
        return -EIO;
    Event e;
    int rc = decode(&e, p, n);
    if (rc)
        return rc;
    rc = op_check(&db->ops, &e, &oid);
    if (rc) {
        if (rc > 0)
            rc = 0;
        goto done;
    }
    /* A writer that has not seen our complete frontier can insert below a
     * retired anchor or beside one of its descendants. Rebuild before
     * validating the operation, including a late first step of a batch. */
    if (db->state.pruned && (e.kind == EDIT || e.kind == TXN) &&
        (e.parent_count != db->ops.ntips ||
         (e.parent_count && memcmp(e.parents, db->ops.tips, e.parent_count * sizeof(Id))))) {
        finish_moves(&db->state);
        TRY(expand_state(db));
    }
    /* A malformed compound operation must never poison the durable writer.
     * Validate against a disposable copy before the frame can hit the WAL.
     * Restore the move stack first for late concurrent transactions. */
    if (e.kind == TXN) {
        finish_moves(&db->state);
        if (!zero(db->state.floor) && e.id.clock - e.mode + 1 <= db->state.floor.clock)
            TRY(expand_state(db));
        State scratch = {0};
        TRY(copy_state(&scratch, &db->state));
        rc = txn_apply(&scratch, &e);
        state_free(&scratch);
        if (rc)
            goto done;
    }
    /* Explicit Git export can already have exposed an immutable batch.
     * A normal stream, including concurrent writers, never seals it. */
    if (db->wal && db->wal->staged.index)
        TRY(store_checkpoint(db));
    TRY(ensure_journal(db));
    rc = journal_append(db, &e);
    if (rc && !db->wal->count)
        journal_close(db);
done:
    event_free(&e);
    return rc;
}

/* Check the entire page before any durable side effects. Unknown record
 * versions cannot be skipped or rewritten without breaking fingerprints. */
int validate_packet(const uint8_t *data, size_t n, unsigned version) {
    if (!data || n < 8 || n > PACKET_LIMIT || get32(data) != crc32(0, data + 4, n - 4))
        return -EBADMSG;
    size_t proofs = get32(data + 4);
    if (proofs > (n - 8) / PROOF_BYTES)
        return -EBADMSG;
    size_t pos = 8 + proofs * PROOF_BYTES;
    while (pos < n) {
        if (n - pos < 4)
            return -EBADMSG;
        size_t len = get32(data + pos);
        pos += 4;
        if (len > n - pos || len < 4)
            return -EBADMSG;
        if (memcmp(data + pos, "GR0", 3) || data[pos + 3] < '2' ||
            data[pos + 3] > '0' + version)
            return -EPROTONOSUPPORT;
        pos += len;
    }
    return 0;
}

int stream_apply(Store *db, const uint8_t *data, size_t n) {
    if (db->failed)
        return -EIO;
    int check = validate_packet(data, n, 5);
    if (check)
        return check;
    size_t proofs = get32(data + 4), pos = 8;
    if (proofs > (n - pos) / PROOF_BYTES)
        return -EBADMSG;
    for (size_t i = 0; i < proofs; i++) {
        Version v;
        version_unpack(&v, data + pos);
        int rc = match(&db->ops, &v);
        if (rc)
            return rc;
        pos += PROOF_BYTES;
    }
    /* A failed transfer can leave a durable causal prefix. An unchanged
     * retry skips exact duplicates and resumes at its first missing ID. */
    int rc = 0;
    db->state.batching = true;
    while (pos < n) {
        if (n - pos < 4) {
            rc = -EBADMSG;
            break;
        }
        size_t len = get32(data + pos);
        pos += 4;
        if (len > n - pos) {
            rc = -EBADMSG;
            break;
        }
        rc = accept_payload(db, data + pos, len);
        if (rc)
            break;
        pos += len;
    }
    finish_moves(&db->state);
    return rc;
}
