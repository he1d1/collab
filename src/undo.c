#include "project.h"

/* Replay without the selected effect. Leave hidden insertion anchors for
 * children from other edits. Any other deletion of the same bytes continues
 * to apply. Missing structural dependencies cause a refusal, not data loss. */
static int muted(Event *e, void *ctx) {
    State *s = ctx;
    if (e->kind != EDIT || !e->edit.length)
        return 0;
    Node *node = find_id(s, e->target);
    if (!node)
        return 0; /* created inside the skipped transaction */
    Edit edit = e->edit;
    edit.count = 0;
    int rc = rope_apply(&node->content, e->id, &edit);
    if (rc)
        return rc;
    Range all = {.run = e->id, .length = edit.length};
    Edit hide = {.deleted = &all, .count = 1};
    return rope_apply(&node->content, e->id, &hide);
}
/* Preserve invisible nodes as well as hidden byte anchors. A concurrent
 * operation can refer to either after a cancellation becomes visible. */
static int hide_step(Event *e, void *ctx) {
    if (e->kind != CREATE)
        return muted(e, ctx);
    int rc = apply(ctx, e);
    Event remove = {.kind = REMOVE, .id = e->id, .target = e->id, .time = e->time};
    if (!rc)
        rc = apply(ctx, &remove);
    return rc;
}

/* A cancellation is an observed ID, never a second insertion. Walk the
 * selected history backwards so two cancellations of one deletion have
 * exactly one effect. Cancelling a cancellation works by the same rule.
 * No cache containing a now-cancelled effect is used for this rebuild. */
int rebuild(Store *db, State *out, size_t end, const bool *use, Id target, bool strict) {
    OpGraph *g = &db->ops;
    Record *r = op_lookup(g, target);
    if (!zero(target) && (!r || r >= g->items + end || (use && !use[r - g->items])))
        return -EBADMSG;
    bool *skip = calloc(end + 1, sizeof(bool));
    if (!skip)
        return -ENOMEM;
    if (r)
        skip[r - g->items] = true;
    git_blob *cache = NULL;
    int rc = state_init(out);
    if (rc)
        goto done;
    for (size_t i = end; i--;) {
        op_reverse_scan(g, i);
        Record *step = g->items + i;
        if ((use && !use[i]) || skip[i] || zero(step->cancels))
            continue;
        Record *to = op_lookup(g, step->cancels);
        if (!to || to >= step || (use && !use[to - g->items])) {
            rc = -EBADMSG;
            goto done;
        }
        skip[to - g->items] = true;
    }
    Id last = {0};
    for (size_t i = 0; i < end; i++) {
        op_scan(g, i);
        Record *step = g->items + i;
        if (!use || use[i])
            last = step->id;
        if ((use && !use[i]) || !zero(step->cancels))
            continue;
        const uint8_t *bytes = NULL;
        TRY(op_payload(db, step, &cache, &bytes));
        Event e;
        TRY(decode(&e, bytes, step->length));
        if (skip[i]) {
            int (*fn)(Event *, void *) = strict && step == r ? muted : hide_step;
            rc = e.kind == TXN ? txn_visit(&e, fn, out) : fn(&e, out);
        } else
            rc = apply(out, &e);
        event_free(&e);
        if (rc) {
            if (strict && rc == -EINVAL)
                rc = -EBUSY;
            goto done;
        }
    }
    op_cool(g);
    out->last = last;
done:
    free(skip);
    git_blob_free(cache);
    return rc;
}

int replay_cancel(Store *db, State *state, size_t end, const bool *use, const Event *e) {
    State next = {0};
    int rc = 0;
    if (db->prepared_undo) {
        next = *db->prepared_undo;
        *db->prepared_undo = (State){0};
    } else
        rc = rebuild(db, &next, end, use, e->target, false);
    if (rc)
        goto done;
    if (state->count != next.count) {
        rc = -EBADMSG;
        goto done;
    }
    for (size_t i = 0; i < state->count; i++) {
        Node *node = find_id(&next, state->nodes[i]->id);
        if (!node) {
            rc = -EBADMSG;
            goto done;
        }
        next.nodes[i] = node;
        node->ino = i + 1;
    }
    next.last = compare(state->last, e->id) > 0 ? state->last : e->id;
    next.batching = state->batching;
    state_free(state);
    *state = next;
    return 0;
done:
    state_free(&next);
    return rc;
}

int selective_undo(Store *db, Id id) {
    if (db->project->record_version < 5)
        return -EPROTONOSUPPORT;
    if (id.replica == 1)
        return -EPERM;
    Record *selected = op_lookup(&db->ops, id);
    if (!selected)
        return -ENOENT;
    Store past = {.repo = db->repo};
    git_blob *cache = NULL;
    int rc = 0;
    for (size_t i = selected - db->ops.items + 1; i < db->ops.count; i++) {
        op_scan(&db->ops, i);
        Record *r = db->ops.items + i;
        if (!compare(r->cancels, id)) {
            rc = -EALREADY;
            goto done;
        }
        if (r->format != 4)
            continue;
        const uint8_t *data;
        TRY(op_payload(db, r, &cache, &data));
        Event e;
        TRY(decode(&e, data, r->length));
        if (!compare(e.target, id))
            rc = -EALREADY;
        event_free(&e);
        if (rc)
            goto done;
    }
    TRY(rebuild(db, &past.state, db->ops.count, NULL, id, true));
    git_oid tree;
    TRY(view_tree(&past, &tree));
    TRY(check_restore_paths(db, &tree));
    TRY(project_check(db->project));
    Event marker = {.kind = CANCEL, .target = id};
    /* The writer is serialized. Reuse the verified projection unless
     * strict dependency checking omitted an entire newly created node. */
    if (past.state.count == db->state.count)
        db->prepared_undo = &past.state;
    rc = save(db, &marker);
    db->prepared_undo = NULL;
done:
    git_blob_free(cache);
    state_free(&past.state);
    return rc;
}

int undo_author(Store *db, const char *author, Id *out) {
    git_blob *cache = NULL;
    int rc = 0;
    bool *skip = calloc(db->ops.count + 1, sizeof(bool));
    if (!skip)
        return -ENOMEM;
    for (size_t i = db->ops.count; i;) {
        op_reverse_scan(&db->ops, --i);
        Record *r = db->ops.items + i;
        if (r->id.replica == 1)
            continue;
        const uint8_t *bytes;
        TRY(op_payload(db, r, &cache, &bytes));
        Event e;
        TRY(decode(&e, bytes, r->length));
        char writer[17];
        snprintf(writer, sizeof(writer), "%016" PRIx64, e.id.replica);
        if ((e.kind == CANCEL || e.kind == TXN) && !zero(e.target)) {
            Record *old = op_lookup(&db->ops, e.target);
            if (old)
                skip[old - db->ops.items] = true;
        } else if (!skip[i] && (!strcmp(e.author, author) || !strcmp(writer, author))) {
            *out = e.id;
            event_free(&e);
            goto done;
        }
        event_free(&e);
    }
    rc = -ENOENT;
done:
    free(skip);
    git_blob_free(cache);
    return rc;
}
