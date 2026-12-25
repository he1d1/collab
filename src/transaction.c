#include "project.h"
#include <arpa/inet.h>

/* GR04 reserves an interval of consecutive clocks. Only the final ID is
 * addressable in the DAG. Interior IDs still name real tree nodes and
 * inserted runs, but cannot be requested as partial replication cursors. */
int txn_visit(const Event *outer, int (*visit)(Event *, void *), void *arg) {
    if (outer->kind != TXN || !outer->mode || outer->mode > outer->id.clock ||
        outer->edit.count || !outer->authored || !outer->causal ||
        (strcmp(outer->name, "restore") && strcmp(outer->name, "undo") &&
         strcmp(outer->name, "batch")))
        return -EBADMSG;
    size_t left = outer->edit.length;
    const uint8_t *p = outer->edit.data;
    for (uint32_t i = 0; i < outer->mode; i++) {
        uint32_t n;
        if (left < 4)
            return -EBADMSG;
        memcpy(&n, p, 4);
        n = ntohl(n);
        p += 4;
        left -= 4;
        if (n > left || n < 4 || memcmp(p, "GR01", 4))
            return -EBADMSG;
        Event step;
        int rc = decode(&step, p, n);
        if (rc)
            return rc;
        if (step.id.replica != outer->id.replica ||
            step.id.clock != outer->id.clock - outer->mode + 1 + i)
            rc = -EBADMSG;
        else
            rc = visit(&step, arg);
        event_free(&step);
        if (rc)
            return rc;
        p += n;
        left -= n;
    }
    return left ? -EBADMSG : 0;
}
static int apply_step(Event *step, void *state) {
    return apply(state, step);
}
int txn_apply(State *state, const Event *e) {
    return txn_visit(e, apply_step, state);
}

int txn_add(Store *db, Event *step) {
    Plan *plan = db->plan;
    Edit *buffer = &plan->outer.edit;
    if (step->kind < CREATE || step->kind > MTIME || step->causal)
        return -EINVAL;
    if (db->state.last.clock == UINT64_MAX)
        return -EOVERFLOW;
    step->id = (Id){db->state.last.clock + 1, db->replica};
    if (step->kind == CREATE)
        step->target = step->id;
    if (step->kind != MTIME)
        step->time = time(NULL);
    uint8_t *bytes = NULL;
    size_t n;
    int rc = encode(step, &bytes, &n);
    if (rc)
        return rc;
    size_t end = buffer->length + 4 + n;
    if (end > TX_LIMIT) {
        rc = -EFBIG;
        goto done;
    }
    if (end > plan->capacity) {
        size_t cap = end > plan->capacity * 2 ? end : plan->capacity * 2;
        if (cap > TX_LIMIT)
            cap = TX_LIMIT;
        uint8_t *tmp = realloc(buffer->data, cap);
        if (!tmp) {
            rc = -ENOMEM;
            goto done;
        }
        buffer->data = tmp;
        plan->capacity = cap;
    }
    uint32_t len = htonl(n);
    memcpy(buffer->data + buffer->length, &len, 4);
    memcpy(buffer->data + buffer->length + 4, bytes, n);
    buffer->length = end;
    plan->outer.mode++;
    rc = apply(&db->state, step);
done:
    free(bytes);
    return rc;
}

/* The single writer only substitutes a private planning state while the
 * callback runs. No staged operation reaches the journal or peer vector.
 * One ordinary checksummed WAL append is the commit point. */
int txn_run(Store *db, const char *label, Id target, int (*fn)(Store *, void *), void *arg) {
    if (!db->project || db->project->record_version < 4)
        return -EPROTONOSUPPORT;
    if (db->plan)
        return -EBUSY;
    int rc = ensure_journal(db);
    if (rc)
        return rc;
    Plan plan = {.outer = {.kind = TXN, .target = target}};
    strcpy(plan.outer.name, label);
    State temp = {0};
    rc = copy_state(&temp, &db->state);
    if (!rc) {
        State original = db->state;
        db->state = temp;
        db->plan = &plan;
        rc = fn(db, arg);
        db->plan = NULL;
        state_free(&db->state);
        db->state = original;
        if (!rc && plan.outer.mode) {
            rc = project_check(db->project);
            if (!rc)
                rc = save(db, &plan.outer);
        }
    }
    event_free(&plan.outer);
    if (db->wal && !db->wal->count)
        journal_close(db);
    return rc;
}
