#include "internal.h"
#include "project.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>

typedef struct {
    Record *items;
    size_t count, capacity;
} Records;

static int record_order(const void *a, const void *b) {
    return compare(((const Record *)a)->id, ((const Record *)b)->id);
}

static int reserve(Record **records, size_t n, size_t *cap) {
    if (n < *cap)
        return 0;
    size_t next = *cap ? 2 * (*cap) : 32;
    Record *p = reallocarray(*records, next, sizeof(*p));
    if (!p)
        return -ENOMEM;
    *records = p;
    *cap = next;
    return 0;
}

static int add_record(Records *list, Record item) {
    int rc = reserve(&list->items, list->count, &list->capacity);
    if (!rc)
        list->items[list->count++] = item;
    return rc;
}

/* Reuse a decoded Git blob across sequential operations in the same batch. */
static int read_event(git_repository *repo, Record entry, Event *e, git_blob **cache) {
    if (!*cache || !git_oid_equal(git_blob_id(*cache), &entry.blob)) {
        git_blob_free(*cache);
        *cache = NULL;
        if (git_blob_lookup(cache, repo, &entry.blob) < 0)
            return -EIO;
    }
    size_t n = git_blob_rawsize(*cache);
    if (n <= entry.skip || entry.length > n - entry.skip)
        return -EINVAL;
    const uint8_t *p = git_blob_rawcontent(*cache);
    return decode(e, p + entry.skip, entry.length ? entry.length : n - entry.skip);
}

/* Index immutable, individually framed operation payloads. */
static int index_batch(Records *list, const git_oid *blob, const uint8_t *data, size_t size) {
    size_t offset = DELTA_HEADER + WAL_HEADER;
    while (offset < size) {
        size_t n;
        int rc = frame_size(data + offset, size - offset, &n);
        if (rc)
            return rc;
        offset += FRAME_HEADER;
        Record item = {.blob = *blob, .skip = offset, .length = n};
        if (event_id(data + offset, n, &item.id))
            return -EBADMSG;
        if (git_odb_hash(&item.fingerprint, data + offset, n, GIT_OBJECT_BLOB) < 0)
            return -EIO;
        rc = add_record(list, item);
        if (rc)
            return rc;
        offset += n;
    }
    return 0;
}

/* In v1 a one-parent commit appended its highest event, and a merge
 * committed only the union. Read those deltas without rewriting history. */
static int legacy_record(git_repository *repo, git_commit *c, const git_oid *oid, Record *out) {
    git_tree *log = NULL;
    git_blob *cache = NULL;
    int rc = 0;
    GIT(git_tree_lookup(&log, repo, oid));
    size_t count = git_tree_entrycount(log);
    unsigned parents = git_commit_parentcount(c);
    if (!parents && count == 0)
        goto done;
    if (parents == 2)
        goto done;
    if (parents != 1 || !count) {
        rc = -EINVAL;
        goto done;
    }
    const git_tree_entry *last = git_tree_entry_byindex(log, count - 1);
    out->blob = *git_tree_entry_id(last);
    Event e;
    out->fingerprint = out->blob;
    TRY(read_event(repo, *out, &e, &cache));
    char key[33];
    format_id(key, e.id);
    out->id = e.id;
    event_free(&e);
    if (strcmp(key, git_tree_entry_name(last)))
        rc = -EINVAL;
done:
    git_blob_free(cache);
    git_tree_free(log);
    return rc;
}

/* Parentless archive checkpoints keep a sorted operation list in bounded
 * segments. Each record has just a length and normalized event bytes. */
static int collect_archive(git_repository *repo, git_tree *tree, Records *out, Store *direct,
                           OpGraph *expected) {
    git_blob *blob = NULL;
    int rc = 0;
    for (size_t i = 0; i < git_tree_entrycount(tree); i++) {
        char name[48];
        snprintf(name, sizeof(name), "archive-%016zx", i);
        const git_tree_entry *ent = git_tree_entry_byindex(tree, i);
        if (strcmp(git_tree_entry_name(ent), name) ||
            git_tree_entry_filemode(ent) != GIT_FILEMODE_BLOB) {
            rc = -EBADMSG;
            goto done;
        }
        GIT(git_blob_lookup(&blob, repo, git_tree_entry_id(ent)));
        const uint8_t *p = git_blob_rawcontent(blob);
        size_t size = git_blob_rawsize(blob);
        if (size <= 4 || memcmp(p, "GA01", 4)) {
            rc = -EBADMSG;
            goto done;
        }
        for (size_t pos = 4; pos < size;) {
            uint32_t length;
            if (size - pos < 4) {
                rc = -EBADMSG;
                goto done;
            }
            memcpy(&length, p + pos, 4);
            pos += 4;
            Record r = {.blob = *git_blob_id(blob),
                        .archived = true,
                        .skip = pos,
                        .length = ntohl(length)};
            if (r.length > size - pos || r.length < PROOF_OFFSET + 20 ||
                event_id(p + pos, r.length, &r.id) ||
                memcmp(p + pos + PROOF_OFFSET, (uint8_t[20]){0}, 20)) {
                rc = -EBADMSG;
                goto done;
            }
            if (direct) {
                OpGraph *g = &direct->ops;
                if (g->count && compare(g->items[g->count - 1].id, r.id) >= 0) {
                    rc = -EBADMSG;
                    goto done;
                }
                size_t index = g->count;
                if (expected) {
                    op_scan(expected, index);
                    if (index >= expected->count || compare(expected->items[index].id, r.id)) {
                        rc = -EBADMSG;
                        goto done;
                    }
                }
                Event e;
                TRY(decode(&e, p + pos, r.length));
                rc = accept_archive(direct, r, &e);
                event_free(&e);
                if (rc)
                    goto done;
                if (g->count != index + 1 ||
                    (expected && !git_oid_equal(&expected->items[index].fingerprint,
                                                &g->items[index].fingerprint))) {
                    rc = -EBADMSG;
                    goto done;
                }
            } else
                TRY(add_record(out, r));
            pos += r.length;
        }
        git_blob_free(blob);
        blob = NULL;
    }
done:
    git_blob_free(blob);
    return rc;
}

int accept_archive(Store *db, Record r, Event *e) {
    if (!e->causal)
        return -EBADMSG;
    const Version *w = op_writer(db->ops.writers, db->ops.nwriters, e->id.replica);
    if (w)
        memcpy(e->previous, w->fingerprint.id, 20);
    uint8_t *data = NULL;
    size_t n;
    int rc = encode(e, &data, &n);
    if (!rc && (n != r.length || git_odb_hash(&r.fingerprint, data, n, GIT_OBJECT_BLOB)))
        rc = -EBADMSG;
    free(data);
    return rc ? rc : op_accept(db, r, e);
}

static int collect(git_repository *repo, const git_oid *oid, Records *batch) {
    Record item = {0};
    Frontier parents = {0};
    git_commit *commit = NULL;
    git_tree *root = NULL;
    git_treebuilder *b = NULL;
    git_blob *blob = NULL;
    int rc = 0;
    GIT(git_commit_lookup(&commit, repo, oid));
    GIT(git_commit_tree(&root, commit));
    const git_tree_entry *meta = git_tree_entry_byname(root, LOG_NAME);
    if (!meta) {
        rc = -EINVAL;
        goto done;
    }
    if (git_tree_entry_filemode(meta) == GIT_FILEMODE_TREE) {
        if (!git_commit_parentcount(commit)) {
            git_tree *log = NULL;
            GIT(git_tree_lookup(&log, repo, git_tree_entry_id(meta)));
            bool archive = git_tree_entry_byname(log, "archive-0000000000000000") != NULL;
            if (archive)
                rc = collect_archive(repo, log, batch, NULL, NULL);
            git_tree_free(log);
            if (archive)
                goto done;
        }
        TRY(legacy_record(repo, commit, git_tree_entry_id(meta), &item));
        if (!zero(item.id))
            rc = add_record(batch, item);
        goto done;
    }
    if (git_tree_entry_filemode(meta) != GIT_FILEMODE_BLOB) {
        rc = -EINVAL;
        goto done;
    }
    item.blob = *git_tree_entry_id(meta);
    GIT(git_blob_lookup(&blob, repo, &item.blob));
    const uint8_t *data = git_blob_rawcontent(blob);
    size_t len = git_blob_rawsize(blob);
    if (len < DELTA_HEADER ||
        (memcmp(data, "GD02", 4) && memcmp(data, "GD03", 4) && memcmp(data, "GD04", 4))) {
        rc = -EINVAL;
        goto done;
    }
    git_oid actual;
    GIT(git_treebuilder_new(&b, repo, root));
    GIT(git_treebuilder_remove(b, LOG_NAME));
    GIT(git_treebuilder_write(&actual, b));
    if (memcmp(actual.id, data + 4, 20)) {
        rc = -EINVAL;
        goto done;
    }
    parents.count = git_commit_parentcount(commit);
    if (!parents.count) {
        if (len != DELTA_HEADER || git_tree_entrycount(root) != 1 || memcmp(data, "GD02", 4))
            rc = -EINVAL;
        goto done;
    }
    if (!memcmp(data, "GD02", 4)) {
        item.skip = DELTA_HEADER;
        item.length = len - item.skip;
        TRY(event_id(data + item.skip, item.length, &item.id));
        GIT(git_odb_hash(&item.fingerprint, data + item.skip, item.length, GIT_OBJECT_BLOB));
        TRY(add_record(batch, item));
    } else {
        const uint8_t *wal = data + DELTA_HEADER;
        size_t valid, count;
        if ((!memcmp(data, "GD04", 4)) !=
            (len >= DELTA_HEADER + 4 && !memcmp(wal, "GW02", 4))) {
            rc = -EBADMSG;
            goto done;
        }
        TRY(validate_journal(wal, len - DELTA_HEADER, false, &valid, &count));
        parents.ids = calloc(parents.count, sizeof(*parents.ids));
        if (!parents.ids) {
            rc = -ENOMEM;
            goto done;
        }
        for (size_t i = 0; i < parents.count; i++)
            parents.ids[i] = *git_commit_parent_id(commit, i);
        uint8_t digest[20];
        TRY(journal_base(&parents, digest));
        if (memcmp(wal + 4, digest, 20)) {
            rc = -EBADMSG;
            goto done;
        }
        TRY(index_batch(batch, &item.blob, data, len));
    }
done:
    free(parents.ids);
    git_treebuilder_free(b);
    git_blob_free(blob);
    git_tree_free(root);
    git_commit_free(commit);
    return rc;
}

/* Walk the set difference of two causal histories. On open the excluded
 * frontier is empty. During integration no known delta is decoded again. */
static int load_delta(Store *db, const git_oid *tips, size_t n, const Frontier *exclude) {
    git_revwalk *walk = NULL;
    Records batch = {0};
    git_blob *cache = NULL;
    int rc = 0;
    GIT(git_revwalk_new(&walk, db->repo));
    for (size_t i = 0; i < n; i++)
        GIT(git_revwalk_push(walk, &tips[i]));
    if (exclude)
        for (size_t i = 0; i < exclude->count; i++)
            GIT(git_revwalk_hide(walk, &exclude->ids[i]));
    git_oid oid;
    int status;
    while ((status = git_revwalk_next(&oid, walk)) == 0)
        TRY(collect(db->repo, &oid, &batch));
    if (status != GIT_ITEROVER)
        GIT(status);
    if (batch.count > 1)
        qsort(batch.items, batch.count, sizeof(Record), record_order);
    db->state.batching = true;
    db->loading = db->ops.count == 0;
    bool cancelled = false;
    for (size_t i = 0; i < batch.count; i++) {
        Event e;
        TRY(read_event(db->repo, batch.items[i], &e, &cache));
        cancelled |= e.kind == CANCEL;
        rc = batch.items[i].archived ? accept_archive(db, batch.items[i], &e)
                                     : op_accept(db, batch.items[i], &e);
        event_free(&e);
        if (rc)
            goto done;
    }
    finish_moves(&db->state);
    if (db->loading && cancelled)
        TRY(expand_state(db));
    db->count = db->ops.count;
done:
    db->loading = false;
    git_blob_free(cache);
    free(batch.items);
    git_revwalk_free(walk);
    return rc;
}

/* Verify a fresh replay before the compare-and-swap. Keep the live state
 * (including open inode numbers) and install the verified archive index. */
int rewrite_archive(Store *db) {
    Store test = {.repo = db->repo};
    git_oid tip;
    int rc = archive_prepare(db, &test, &tip);
    if (!rc)
        rc = archive_publish(db, &test, &tip);
    state_free(&test.state);
    op_free(&test.ops);
    return rc;
}

/* GA01 is already sorted. During verification decode each segment
 * directly into the index, avoiding a second history-sized array. */
static int verify_segments(Store *test, const git_oid *tip, OpGraph *expected) {
    git_commit *commit = NULL;
    git_tree *root = NULL, *log = NULL;
    int rc = 0;
    GIT(git_commit_lookup(&commit, test->repo, tip));
    GIT(git_commit_tree(&root, commit));
    const git_tree_entry *entry = git_tree_entry_byname(root, LOG_NAME);
    if (!entry) {
        rc = -EBADMSG;
        goto done;
    }
    GIT(git_tree_lookup(&log, test->repo, git_tree_entry_id(entry)));
    test->state.batching = test->loading = true;
    TRY(collect_archive(test->repo, log, NULL, test, expected));
    finish_moves(&test->state);
    test->count = test->ops.count;
    for (size_t i = 0; i < test->ops.count; i++) {
        op_scan(&test->ops, i);
        if (!zero(test->ops.items[i].cancels)) {
            /* No open inodes in this private verification pass. Release
             * the unfiltered projection before replaying cancellations. */
            state_free(&test->state);
            TRY(rebuild(test, &test->state, test->ops.count, NULL, (Id){0}, false));
            break;
        }
    }
done:
    test->loading = false;
    git_tree_free(log);
    git_tree_free(root);
    git_commit_free(commit);
    return rc;
}

int archive_prepare(Store *db, Store *test, git_oid *tip) {
    int rc = 0;
    git_oid before, after;
    TRY(archive_commit(db, tip));
    TRY(state_init(&test->state));
    TRY(verify_segments(test, tip, &db->ops));
    TRY(view_tree(db, &before));
    TRY(view_tree(test, &after));
    if (test->ops.count != db->ops.count || !git_oid_equal(&before, &after)) {
        rc = -EBADMSG;
        goto done;
    }
done:
    op_cool(&db->ops);
    op_cool(&test->ops);
    return rc;
}

int archive_publish(Store *db, Store *test, const git_oid *tip) {
    int rc = 0;
    int dir = lock_store(db);
    if (dir < 0)
        return dir;
    /* A repeated compaction can compute exactly the current root. Avoid
     * creating a redundant extra frontier pin for that same object. */
    if (!git_oid_equal(tip, &db->heads.main))
        TRY(publish_head(db, tip, "collab: compact operation archive", true));
    op_free(&db->ops);
    db->ops = test->ops;
    test->ops = (OpGraph){0};
    db->cached = test->cached;
    db->compacted = db->count;
    int refs = openat(dir, "refs/heads", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (refs < 0 || fsync(refs))
        rc = -errno;
    if (refs >= 0)
        close(refs);
done:
    close(dir);
    return rc;
}

static int resume_history(Store *db, const git_oid *heads, size_t count) {
    git_oid base;
    if (load_cache(db, heads, count, &base)) {
        if (git_oid_equal(heads, &base))
            return 0;
        Frontier older = {.ids = &base, .count = 1};
        return load_delta(db, heads, count, &older);
    }
    int rc = state_init(&db->state);
    return rc ? rc : load_delta(db, heads, count, NULL);
}

int store_history(Store *db, const char *path, const git_oid *heads, size_t count) {
    int rc = 0;
    *db = (Store){0};
    GIT(git_repository_open_bare(&db->repo, path));
    TRY(resume_history(db, heads, count));
done:
    if (rc)
        store_close(db);
    return rc;
}

/* Failed publication is exceptional. Restore from the previous immutable
 * heads, preserving the mapping of open handles to objects by stable ID. */
static void restore(Store *db) {
    Store prior = {.repo = db->repo};
    int rc = state_init(&prior.state);
    if (!rc)
        rc = load_delta(&prior, db->heads.ids, db->heads.count, NULL);
    if (!rc) {
        for (size_t i = 0; i < prior.state.count; i++) {
            Node *n = find_id(&prior.state, db->state.nodes[i]->id);
            if (!n) {
                rc = -EIO;
                break;
            }
            n->ino = i + 1;
            prior.state.nodes[i] = n;
        }
    }
    if (rc) {
        db->failed = true;
        state_free(&prior.state);
        op_free(&prior.ops);
        return;
    }
    state_free(&db->state);
    op_free(&db->ops);
    db->state = prior.state;
    db->ops = prior.ops;
    db->count = prior.count;
}

int integrate(Store *db, const git_oid *tip) {
    if (db->failed)
        return -EIO;
    /* The caller may be passing one of db->heads.ids. */
    git_oid incoming = *tip;
    tip = &incoming;
    int rc = store_checkpoint(db);
    if (rc)
        return rc;
    int fd = lock_store(db);
    if (fd < 0)
        return fd;
    rc = load_delta(db, tip, 1, &db->heads);
    if (!rc)
        rc = publish_head(db, tip, "gitrope: integrate", false);
    if (rc)
        restore(db);
    close(fd);
    return rc;
}

int merge(Store *db, const char *rev) {
    git_object *peer = NULL;
    int rc = 0;
    GIT(git_revparse_single(&peer, db->repo, rev));
    rc = git_object_type(peer) == GIT_OBJECT_COMMIT ? integrate(db, git_object_id(peer))
                                                    : -EINVAL;
done:
    git_object_free(peer);
    return rc;
}

/* Build immutable objects directly from the writer's materialized state.
 * No ref changes, history walks or replay of already applied operations. */
static int build_batch(Store *db, Batch *out) {
    Journal *j = db->wal;
    int rc = 0;
    git_oid view, root, blob;
    git_tree *visible = NULL, *tree = NULL;
    git_treebuilder *b = NULL;
    git_signature *who = NULL;
    git_commit **parents = NULL;
    Records index = {0};
    size_t n = db->heads.count;
    uint8_t genesis[DELTA_HEADER];
    uint8_t *data = j ? j->bytes : genesis;
    size_t len = DELTA_HEADER + (j ? j->length : 0);
    strcpy(out->message, "gitrope: initialize");
    TRY(view_tree(db, &view));
    memcpy(data, j ? (!memcmp(data + DELTA_HEADER, "GW02", 4) ? "GD04" : "GD03") : "GD02", 4);
    memcpy(data + 4, view.id, 20);
    GIT(git_blob_create_frombuffer(&blob, db->repo, data, len));
    if (j) {
        TRY(index_batch(&index, &blob, data, len));
        if (index.count != j->count || !index.count) {
            rc = -EBADMSG;
            goto done;
        }
        TRY(op_relocate(&db->ops, index.items, index.count, false));
        snprintf(out->message, sizeof(out->message), "gitrope: %zu operation%s", index.count,
                 index.count == 1 ? "" : "s");
    }
    GIT(git_tree_lookup(&visible, db->repo, &view));
    GIT(git_treebuilder_new(&b, db->repo, visible));
    GIT(git_treebuilder_insert(NULL, b, LOG_NAME, &blob, GIT_FILEMODE_BLOB));
    GIT(git_treebuilder_write(&root, b));
    GIT(git_tree_lookup(&tree, db->repo, &root));
    if (j) {
        /* A crash loses the cache. Recovery must rebuild the exact tip. */
        Event first;
        TRY(decode(&first, data + index.items[0].skip, index.items[0].length));
        int64_t when = first.time;
        event_free(&first);
        GIT(git_signature_new(&who, "gitrope", "gitrope@localhost", when > 0 ? when : 0, 0));
    } else
        GIT(git_signature_now(&who, "gitrope", "gitrope@localhost"));
    if (n) {
        parents = calloc(n, sizeof(*parents));
        if (!parents) {
            rc = -ENOMEM;
            goto done;
        }
        for (size_t i = 0; i < n; i++)
            GIT(git_commit_lookup(&parents[i], db->repo, &db->heads.ids[i]));
    }
    GIT(git_commit_create(&out->tip, db->repo, NULL, who, who, NULL, out->message, tree, n,
                          (const git_commit **)parents));
    out->index = index.items;
    index.items = NULL;
done:
    if (parents) {
        for (size_t i = 0; i < n; i++)
            git_commit_free(parents[i]);
        free(parents);
    }
    free(index.items);
    git_signature_free(who);
    git_tree_free(tree);
    git_tree_free(visible);
    git_treebuilder_free(b);
    return rc;
}

/* A fresh bare clone gets a new identity on first write. Never copy an
 * already writable Git directory as a substitute for cloning. */
static int replica_id(Store *db) {
    if (db->seeding)
        return 0;
    if (db->replica)
        return 0;
    git_config *cfg = NULL, *local = NULL;
    git_buf value = GIT_BUF_INIT;
    uint64_t id = 0;
    int rc = 0;
    GIT(git_repository_config(&cfg, db->repo));
    GIT(git_config_open_level(&local, cfg, GIT_CONFIG_LEVEL_LOCAL));
    int status = git_config_get_string_buf(&value, local, "gitrope.replica");
    if (status == GIT_ENOTFOUND) {
        if (getrandom(&id, sizeof(id), 0) != sizeof(id) || id <= 1) {
            rc = -EIO;
            goto done;
        }
        char text[17];
        snprintf(text, sizeof(text), "%016" PRIx64, id);
        GIT(git_config_set_string(local, "gitrope.replica", text));
    } else {
        GIT(status);
        char *end;
        id = strtoull(value.ptr, &end, 16);
        if (*end || value.size != 16 || !id) {
            rc = -EINVAL;
            goto done;
        }
    }
    db->replica = id;
done:
    git_buf_dispose(&value);
    git_config_free(local);
    git_config_free(cfg);
    return rc;
}

/* Only the serialized writer calls this. A successful export seals the
 * journal. A retry, fsync or later mutation reuses the same commit and
 * index. Publication still checks the current frontier on every attempt. */
int stage_pending(Store *db, git_oid *out) {
    Journal *j = db->wal;
    if (db->failed)
        return -EIO;
    if (!j || !j->count)
        return -EINVAL;
    int rc = check_frontier(db);
    if (rc) {
        db->failed = true;
        return rc;
    }
    if (!j->staged.index) {
        const uint8_t *data = j->bytes + DELTA_HEADER;
        uint8_t expected[20];
        size_t valid, count;
        TRY(validate_journal(data, j->length, false, &valid, &count));
        TRY(journal_base(&db->heads, expected));
        if (count != j->count || valid != j->length || memcmp(expected, data + 4, 20))
            return -EBADMSG;
        TRY(build_batch(db, &j->staged));
    }
    *out = j->staged.tip;
done:
    return rc;
}

int store_checkpoint(Store *db) {
    if (db->failed)
        return -EIO;
    Journal *j = db->wal;
    if (!j)
        return 0;
    git_oid tip;
    int rc = stage_pending(db, &tip);
    if (rc)
        return rc;
    rc = publish_head(db, &tip, j->staged.message, true);
    if (rc)
        return rc; /* WAL and staged objects remain available for retry. */
    rc = op_relocate(&db->ops, j->staged.index, j->count, true);
    if (rc) {
        db->failed = true;
        return rc;
    }
    db->count = db->ops.count;
    rc = journal_retire(db);
    if (!rc && db->project && db->count < ASYNC_RECORDS && !db->maintenance &&
        db->count >= db->cached + maintenance_interval(db->count) && !db->state.batching &&
        state_archive(db, false))
        fprintf(stderr, "git-collab: checkpoint cache unavailable, archive retained\n");
    if (rc)
        db->failed = true; /* published, do not publish the same bytes twice */
    return rc;
}

int ensure_journal(Store *db) {
    if (db->wal)
        return 0;
    int fd = lock_store(db);
    if (fd < 0)
        return fd;
    int rc = replica_id(db);
    if (!rc)
        rc = journal_open(db, fd, false);
    close(fd);
    return rc;
}

int save(Store *db, Event *e) {
    if (db->failed)
        return -EIO;
    if (db->plan)
        return txn_add(db, e);
    if (e->kind < CREATE || e->kind > CANCEL)
        return -EINVAL;
    uint64_t step = e->kind == TXN ? e->mode : 1;
    if (!step || db->state.last.clock > UINT64_MAX - step)
        return -EOVERFLOW;
    int rc = 0;
    /* Bound a batch before admitting the next operation. A single large
     * write remains indivisible, even if it exceeds the soft byte target. */
    if (db->wal && (db->wal->staged.index || (!db->seeding && db->wal->count >= BATCH_EVENTS) ||
                    db->wal->length >= BATCH_BYTES)) {
        rc = store_checkpoint(db);
        if (rc)
            return rc;
    }
    rc = ensure_journal(db);
    if (rc)
        return rc;
    e->id = (Id){db->state.last.clock + step, db->replica};
    if (e->kind == CREATE)
        e->target = e->id;
    if (e->kind != MTIME)
        e->time = db->seeding ? 1 : time(NULL);
    Event local = *e;
    if (db->project && !db->seeding && db->project->record_version >= 3) {
        local.authored = e->kind == MTIME ? time(NULL) : e->time;
        strcpy(local.author, db->project->author);
        memcpy(local.restore, db->project->restoring.id, 20);
    }
    rc = op_prepare(db, &local);
    if (!rc && db->project && local.kind == TXN && !strcmp(local.name, "restore")) {
        rc = finish_undo(db);
        if (!rc)
            rc = prepare_undo(db, &local);
    }
    if (!rc)
        rc = journal_append(db, &local);
    free(local.parents);
    if (rc && !db->wal->count)
        journal_close(db);
    return rc;
}

static void dispose(Store *db) {
    journal_close(db);
    state_free(&db->state);
    op_free(&db->ops);
    free(db->heads.ids);
    if (db->mount_lock)
        close(db->mount_lock - 1);
    git_repository_free(db->repo);
    *db = (Store){0};
}

int store_close(Store *db) {
    if (db->job)
        archive_poll(db, true);
    int rc = db->wal ? store_checkpoint(db) : 0;
    dispose(db);
    return rc;
}

int store_init(const char *path) {
    Store db = {0};
    int rc = 0;
    git_repository_init_options opts;
    GIT(git_repository_init_options_init(&opts, GIT_REPOSITORY_INIT_OPTIONS_VERSION));
    opts.flags =
        GIT_REPOSITORY_INIT_BARE | GIT_REPOSITORY_INIT_NO_REINIT | GIT_REPOSITORY_INIT_MKPATH;
    opts.initial_head = "main";
    GIT(git_repository_init_ext(&db.repo, path, &opts));
    TRY(state_init(&db.state));
    Batch initial = {0};
    TRY(build_batch(&db, &initial));
    TRY(publish_head(&db, &initial.tip, initial.message, true));
done:
    store_close(&db);
    return rc;
}

static int verify_single(Store *db) {
    git_commit *c = NULL;
    git_tree *tree = NULL;
    git_treebuilder *b = NULL;
    git_oid actual, recorded;
    int rc = 0;
    GIT(git_commit_lookup(&c, db->repo, &db->heads.ids[0]));
    GIT(git_commit_tree(&tree, c));
    GIT(git_treebuilder_new(&b, db->repo, tree));
    GIT(git_treebuilder_remove(b, LOG_NAME));
    GIT(git_treebuilder_write(&recorded, b));
    TRY(view_tree(db, &actual));
    if (!git_oid_equal(&actual, &recorded))
        rc = -EINVAL;
done:
    git_treebuilder_free(b);
    git_tree_free(tree);
    git_commit_free(c);
    return rc;
}

/* If the ref update won the race with a crash, the exact journal is
 * already embedded in that head. Checking every byte (including the base)
 * is stronger than guessing from a timestamp or the last operation ID. */
static int already_published(Store *db, bool *same) {
    int rc = 0;
    git_commit *commit = NULL;
    git_tree *root = NULL;
    git_blob *blob = NULL;
    *same = false;
    if (db->heads.count != 1)
        return 0;
    GIT(git_commit_lookup(&commit, db->repo, &db->heads.main));
    GIT(git_commit_tree(&root, commit));
    const git_tree_entry *meta = git_tree_entry_byname(root, LOG_NAME);
    if (!meta || git_tree_entry_filemode(meta) != GIT_FILEMODE_BLOB)
        goto done;
    GIT(git_blob_lookup(&blob, db->repo, git_tree_entry_id(meta)));
    const uint8_t *data = git_blob_rawcontent(blob);
    *same = git_blob_rawsize(blob) == DELTA_HEADER + db->wal->length &&
            (!memcmp(data, "GD03", 4) || !memcmp(data, "GD04", 4)) &&
            !memcmp(data + DELTA_HEADER, db->wal->bytes + DELTA_HEADER, db->wal->length);
done:
    git_blob_free(blob);
    git_tree_free(root);
    git_commit_free(commit);
    return rc;
}

static int replay_journal(Store *db) {
    int rc = 0;
    Journal *j = db->wal;
    const uint8_t *data = j->bytes + DELTA_HEADER;
    for (size_t pos = WAL_HEADER; pos < j->length;) {
        size_t n;
        TRY(frame_size(data + pos, j->length - pos, &n));
        pos += FRAME_HEADER;
        Event e;
        TRY(decode(&e, data + pos, n));
        Record r = {.id = e.id, .skip = DELTA_HEADER + pos, .length = n};
        if (git_odb_hash(&r.fingerprint, data + pos, n, GIT_OBJECT_BLOB) < 0)
            rc = -EIO;
        else if (op_lookup(&db->ops, e.id) ||
                 (!e.causal && e.id.clock != db->state.last.clock + 1))
            rc = -EBADMSG;
        else
            rc = op_accept(db, r, &e);
        event_free(&e);
        if (rc)
            goto done;
        pos += n;
    }
done:
    return rc;
}

static int recover(Store *db) {
    Journal *j = db->wal;
    if (!j)
        return 0;
    int rc = 0;
    uint8_t base[20];
    TRY(journal_base(&db->heads, base));
    const uint8_t *data = j->bytes + DELTA_HEADER;
    if (memcmp(base, data + 4, 20)) {
        bool same;
        TRY(already_published(db, &same));
        return same ? journal_retire(db) : -ESTALE;
    }
    TRY(replay_journal(db));
    rc = store_checkpoint(db);
done:
    return rc;
}

int store_open(Store *db, const char *path) {
    *db = (Store){0};
    int rc = 0, fd = -1;
    GIT(git_repository_open_bare(&db->repo, path));
    fd = lock_directory(db);
    if (fd < 0) {
        rc = fd;
        goto done;
    }
    TRY(read_heads(db->repo, &db->heads));
    TRY(resume_history(db, db->heads.ids, db->heads.count));
    for (size_t i = 0; i < db->ops.count; i++) {
        op_scan(&db->ops, i);
        db->compacted += db->ops.items[i].archived;
    }
    op_cool(&db->ops);
    if (db->heads.count == 1)
        TRY(verify_single(db));
    TRY(journal_open(db, fd, true));
    TRY(recover(db));
done:
    if (fd >= 0)
        close(fd);
    if (rc)
        dispose(db); /* never publish partial recovery on a failed open */
    return rc;
}
