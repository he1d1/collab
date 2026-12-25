#include "internal.h"

/* Events are ordered for lookup and topological transmission, not by the
 * order in which their enclosing checkpoints happened to arrive. */
static size_t position(const OpGraph *g, Id id) {
    size_t lo = 0, hi = g->count;
    if (hi) {
        int order = compare(id, g->items[hi - 1].id);
        if (order >= 0)
            return order ? hi : hi - 1;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (compare(g->items[mid].id, id) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}
Record *op_lookup(OpGraph *g, Id id) {
    size_t i = position(g, id);
    return i < g->count && !compare(g->items[i].id, id) ? &g->items[i] : NULL;
}
static size_t writer_slot(const Version *v, size_t n, uint64_t replica) {
    size_t lo = 0;
    while (lo < n) {
        size_t mid = lo + (n - lo) / 2;
        if (v[mid].id.replica < replica)
            lo = mid + 1;
        else
            n = mid;
    }
    return lo;
}
const Version *op_writer(const Version *v, size_t n, uint64_t replica) {
    size_t i = writer_slot(v, n, replica);
    return i < n && v[i].id.replica == replica ? &v[i] : NULL;
}

void op_free(OpGraph *g) {
    op_release(g);
    free(g->tips);
    free(g->writers);
    *g = (OpGraph){0};
}

/* Newly authored operations observe the complete live frontier. */
int op_prepare(Store *db, Event *e) {
    OpGraph *g = &db->ops;
    if (g->ntips > UINT32_MAX)
        return -EFBIG;
    e->causal = true;
    e->parents = NULL;
    e->parent_count = g->ntips;
    if (g->ntips) {
        e->parents = calloc(g->ntips, sizeof(Id));
        if (!e->parents)
            return -ENOMEM;
        memcpy(e->parents, g->tips, g->ntips * sizeof(Id));
    }
    const Version *v = op_writer(g->writers, g->nwriters, e->id.replica);
    if (v)
        memcpy(e->previous, v->fingerprint.id, 20);
    else
        memset(e->previous, 0, 20);
    return 0;
}

/* Positive means an exact duplicate. A hash includes parent IDs and the
 * preceding fingerprint for this writer, so even a fork at unequal Lamport
 * clocks cannot silently replace an accepted prefix. */
int op_check(OpGraph *g, const Event *e, const git_oid *fingerprint) {
    Record *old = op_lookup(g, e->id);
    if (old)
        return git_oid_equal(&old->fingerprint, fingerprint) ? 1 : -EEXIST;
    if (!e->causal)
        return 0;
    if (!e->id.clock || !e->id.replica)
        return -EBADMSG;
    if (e->kind == CANCEL &&
        (e->target.replica == 1 || e->target.clock >= e->id.clock || !op_lookup(g, e->target)))
        return -EBADMSG;
    uint64_t max = 0;
    for (size_t i = 0; i < e->parent_count; i++) {
        Id p = e->parents[i];
        if (!p.clock || p.clock >= e->id.clock || (i && compare(e->parents[i - 1], p) >= 0))
            return -EBADMSG;
        if (!op_lookup(g, p))
            return -ENODATA;
        max = p.clock;
    }
    if (e->id.clock - max != (e->kind == TXN ? e->mode : 1) || max >= e->id.clock)
        return -EBADMSG;
    const Version *v = op_writer(g->writers, g->nwriters, e->id.replica);
    const uint8_t zero_hash[20] = {0};
    if ((v && (v->id.clock >= e->id.clock || (e->kind == TXN && v->id.clock > max))) ||
        memcmp(e->previous, v ? v->fingerprint.id : zero_hash, 20))
        return -EEXIST;
    return 0;
}

#define GROW(array, n, cap)                                                                    \
    do {                                                                                       \
        if ((n) == (cap)) {                                                                    \
            size_t next = (cap) ? 2 * (cap) : 8;                                               \
            void *grown = reallocarray((array), next, sizeof(*(array)));                       \
            if (!grown)                                                                        \
                return -ENOMEM;                                                                \
            (array) = grown;                                                                   \
            (cap) = next;                                                                      \
        }                                                                                      \
    } while (0)

int op_accept(Store *db, Record r, const Event *e) {
    OpGraph *g = &db->ops;
    int rc = op_check(g, e, &r.fingerprint);
    if (rc)
        return rc > 0 ? 0 : rc;
    rc = op_reserve(db, g->count + 1);
    if (rc)
        return rc;
    op_scan(g, g->count);
    GROW(g->tips, g->ntips, g->tip_cap);
    GROW(g->writers, g->nwriters, g->writer_cap);
    if (!db->indexing && db->state.pruned && (e->kind == EDIT || e->kind == TXN) &&
        (e->parent_count != g->ntips ||
         (e->parent_count && memcmp(e->parents, g->tips, e->parent_count * sizeof(Id))))) {
        rc = expand_state(db);
        if (rc)
            return rc;
    }
    if (!db->indexing && !zero(db->state.floor) && (e->kind <= REMOVE || e->kind == TXN) &&
        (e->id.clock - (e->kind == TXN ? e->mode - 1 : 0)) <= db->state.floor.clock) {
        rc = expand_state(db);
        if (rc)
            return rc;
    }
    if (e->kind == CANCEL) {
        r.cancels = e->target;
        if (!db->loading && !db->indexing)
            rc = replay_cancel(db, &db->state, g->count, NULL, e);
    } else if (!db->indexing)
        rc = apply(&db->state, e);
    if (rc)
        return rc;

    size_t pos = position(g, e->id);
    memmove(g->items + pos + 1, g->items + pos, (g->count - pos) * sizeof(Record));
    r.first = e->id.clock - (e->kind == TXN ? e->mode - 1 : 0);
    r.parents = e->parent_count;
    r.parent = e->parent_count ? e->parents[0] : (Id){0};
    r.authored = e->authored ? e->authored : e->time;
    r.format = e->kind == CANCEL ? 5 : e->kind == TXN ? 4 : e->authored ? 3 : e->causal ? 2 : 1;
    r.legacy = !e->causal;
    if (r.legacy)
        g->legacy_dirty = true;
    db->recent_edit = e->kind == EDIT ? e->target : (Id){0};
    g->items[pos] = r;
    g->count++;

    uint64_t first = e->causal ? e->id.clock : 0;
    size_t w = writer_slot(g->writers, g->nwriters, e->id.replica);
    if (w == g->nwriters || g->writers[w].id.replica != e->id.replica) {
        memmove(g->writers + w + 1, g->writers + w, (g->nwriters - w) * sizeof(Version));
        g->nwriters++;
    } else if (g->writers[w].id.clock > e->id.clock) {
        /* A late GR01 operation is already covered by a newer writer tip. */
        return 0;
    } else if (e->causal) {
        Record *previous = pos && !compare(g->items[pos - 1].id, g->writers[w].id)
                               ? &g->items[pos - 1]
                               : op_lookup(g, g->writers[w].id);
        g->items[pos].prev_clock = previous->id.clock;
        previous->next_clock = e->id.clock;
        if (g->writers[w].first_clock)
            first = g->writers[w].first_clock;
    }
    g->writers[w] = (Version){.id = e->id, .fingerprint = r.fingerprint, .first_clock = first};

    /* Old logs carry no operation parents. Keep one conservative tip per
     * legacy author until a new operation explicitly joins them. */
    size_t keep = 0, parent = 0;
    for (size_t i = 0; i < g->ntips; i++) {
        Id id = g->tips[i];
        while (parent < e->parent_count && compare(e->parents[parent], id) < 0)
            parent++;
        if (parent < e->parent_count && !compare(e->parents[parent], id))
            continue;
        if (!e->causal && id.replica == e->id.replica)
            continue;
        g->tips[keep++] = id;
    }
    size_t i = keep;
    while (i && compare(g->tips[i - 1], e->id) > 0) {
        g->tips[i] = g->tips[i - 1];
        i--;
    }
    g->tips[i] = e->id;
    g->ntips = keep + 1;
    return 0;
}

/* Checkpoint publication changes only payload locations. All allocations
 * and validation must finish before publishing the Git ref. */
int op_relocate(OpGraph *g, const Record *index, size_t count, bool install) {
    for (size_t i = 0; i < count; i++) {
        Record *r = op_lookup(g, index[i].id);
        if (!r || !git_oid_equal(&r->fingerprint, &index[i].fingerprint))
            return -EBADMSG;
        if (install) {
            r->blob = index[i].blob;
            r->skip = index[i].skip;
            r->length = index[i].length;
        }
    }
    return 0;
}

/* Require a shared pre-upgrade baseline before streaming GR02 records. */
int op_cursor(Store *db, git_oid *legacy) {
    OpGraph *g = &db->ops;
    if (g->legacy_dirty) {
        git_oid *ids = calloc(g->count, sizeof(git_oid));
        if (!ids)
            return -ENOMEM;
        size_t n = 0;
        for (size_t i = 0; i < g->count; i++) {
            op_scan(g, i);
            if (g->items[i].legacy)
                ids[n++] = g->items[i].fingerprint;
        }
        op_cool(g);
        int rc = git_odb_hash(&g->legacy, ids, n * sizeof(git_oid), GIT_OBJECT_BLOB);
        free(ids);
        if (rc < 0)
            return -EIO;
        g->legacy_dirty = false;
    }
    *legacy = g->legacy;
    return 0;
}
