#include "project.h"
#include "vfs.h"

/* Tree refs live in the private store. They retain even a multi-tip view
 * for which no single checkpoint has ever existed. */
int pin_snapshot(git_repository *repo, const git_oid *oid, const char *name) {
    char refname[96];
    git_reference *ref = NULL;
    if (!name) {
        snprintf(refname, sizeof(refname), "refs/collab/snapshots/%s", git_oid_tostr_s(oid));
        name = refname;
    }
    int rc = git_reference_create(&ref, repo, name, oid, 1, "collab: retain snapshot");
    git_reference_free(ref);
    return rc < 0 ? -EIO : 0;
}

#define PENDING_UNDO "refs/collab/undo-pending"

/* A prepared receipt is private and inert until the corresponding frame
 * is durable. Bind it to the full operation fingerprint because a torn
 * journal may reuse an uncommitted clock. */
int prepare_undo(Store *db, const Event *e) {
    git_treebuilder *builder = NULL;
    git_oid before, after, pair, proof;
    uint8_t *data = NULL;
    size_t n;
    int rc = 0;
    TRY(view_tree(db, &before));
    memcpy(after.id, e->restore, 20);
    TRY(encode(e, &data, &n));
    GIT(git_odb_hash(&proof, data, n, GIT_OBJECT_BLOB));
    char id[33], key[80];
    format_id(id, e->id);
    snprintf(key, sizeof(key), "op-%s-%s", id, git_oid_tostr_s(&proof));
    GIT(git_treebuilder_new(&builder, db->repo, NULL));
    GIT(git_treebuilder_insert(NULL, builder, "before", &before, GIT_FILEMODE_TREE));
    GIT(git_treebuilder_insert(NULL, builder, "after", &after, GIT_FILEMODE_TREE));
    GIT(git_treebuilder_insert(NULL, builder, key, &after, GIT_FILEMODE_TREE));
    GIT(git_treebuilder_write(&pair, builder));
    TRY(pin_snapshot(db->repo, &pair, PENDING_UNDO));
done:
    free(data);
    git_treebuilder_free(builder);
    return rc;
}

int finish_undo(Store *db) {
    git_oid pair;
    int rc = git_reference_name_to_id(&pair, db->repo, PENDING_UNDO);
    if (rc == GIT_ENOTFOUND)
        return 0;
    if (rc)
        return -EIO;
    git_tree *tree = NULL;
    GIT(git_tree_lookup(&tree, db->repo, &pair));
    for (size_t i = db->ops.count; i--;) {
        Record *r = db->ops.items + i;
        if (r->format != 4)
            continue;
        char id[33], key[80];
        format_id(id, r->id);
        snprintf(key, sizeof(key), "op-%s-%s", id, git_oid_tostr_s(&r->fingerprint));
        if (git_tree_entry_byname(tree, key)) {
            TRY(pin_snapshot(db->repo, &pair, "refs/collab/undo"));
            break;
        }
    }
    GIT(git_reference_remove(db->repo, PENDING_UNDO));
done:
    git_tree_free(tree);
    return rc;
}

static int restore_bytes(Store *db, Node *node, git_blob *blob) {
    size_t n = rope_size(&node->content), len = git_blob_rawsize(blob);
    if (n > MAX_INSERT || len > MAX_INSERT)
        return -EFBIG;
    const uint8_t *bytes = git_blob_rawcontent(blob);
    uint8_t *prior = malloc(n + 1);
    if (!prior)
        return -ENOMEM;
    if (rope_read(&node->content, 0, prior, n) != n) {
        free(prior);
        return -EIO;
    }
    size_t left = 0, right = 0;
    while (left < n && left < len && prior[left] == bytes[left])
        left++;
    while (right < n - left && right < len - left &&
           prior[n - 1 - right] == bytes[len - 1 - right])
        right++;
    free(prior);
    if (left == n && n == len)
        return 0;
    Event e = {.kind = EDIT, .target = node->id};
    int rc = rope_plan(&node->content, left, n - left - right, len ? bytes + left : NULL,
                       len - left - right, &e.edit);
    if (!rc)
        rc = save(db, &e);
    event_free(&e);
    return rc;
}

/* Run a complete dry pass before changing the live CRDT. Reuse same-path
 * nodes (including their open handles). Remove missing subtrees with a move
 * to trash. Never replace the entire State or turn back a writer clock. */
static int reconcile_tree(Store *db, Node *dir, git_tree *tree, const char *prefix, bool write,
                          unsigned depth) {
    if (depth > 256)
        return -ENAMETOOLONG;
    int rc = 0;
    git_tree *sub = NULL;
    git_blob *blob = NULL;
    char *path = NULL;
    if (dir) {
        for (size_t i = 1; i < db->state.count; i++) {
            Node *n = db->state.nodes[i];
            if (n->parent != dir)
                continue;
            if (!valid_name(n->visible))
                return -ENOTSUP;
            if (write && !git_tree_entry_byname(tree, n->visible)) {
                Event e = {.kind = REMOVE, .target = n->id};
                TRY(save(db, &e));
            }
        }
    }
    for (size_t i = 0; i < git_tree_entrycount(tree); i++) {
        const git_tree_entry *entry = git_tree_entry_byindex(tree, i);
        const char *name = git_tree_entry_name(entry);
        git_filemode_t mode = git_tree_entry_filemode(entry);
        bool folder = mode == GIT_FILEMODE_TREE;
        if (!valid_name(name) ||
            (!folder && mode != GIT_FILEMODE_BLOB && mode != GIT_FILEMODE_BLOB_EXECUTABLE)) {
            rc = -ENOTSUP;
            goto done;
        }
        if (asprintf(&path, "%s%s%s", prefix, *prefix ? "/" : "", name) < 0) {
            path = NULL;
            rc = -ENOMEM;
            goto done;
        }
        if (strlen(path) >= 4095) {
            rc = -ENAMETOOLONG;
            goto done;
        }
        Node *n = dir ? child(&db->state, dir, name) : NULL;
        if (n &&
            (folder != S_ISDIR(n->mode) || (!folder && rope_size(&n->content) > MAX_INSERT))) {
            rc = -ENOTSUP;
            goto done;
        }
        if (!n && !write)
            TRY(project_check_new(db->project, path, folder));
        if (!n && write) {
            TRY(create_at(dir, name, folder ? S_IFDIR | 0755 : (mode_t)mode, NULL));
            n = child(&db->state, dir, name);
            if (!n) {
                rc = -EIO;
                goto done;
            }
        }
        if (folder) {
            GIT(git_tree_lookup(&sub, db->repo, git_tree_entry_id(entry)));
            TRY(reconcile_tree(db, n, sub, path, write, depth + 1));
            git_tree_free(sub);
            sub = NULL;
        } else {
            GIT(git_blob_lookup(&blob, db->repo, git_tree_entry_id(entry)));
            if (git_blob_rawsize(blob) > MAX_INSERT) {
                rc = -EFBIG;
                goto done;
            }
            if (write) {
                TRY(restore_bytes(db, n, blob));
                if (!!(n->mode & 0111) != (mode == GIT_FILEMODE_BLOB_EXECUTABLE)) {
                    Event e = {.kind = CHMOD, .target = n->id, .mode = mode & 0777};
                    TRY(save(db, &e));
                }
            }
            git_blob_free(blob);
            blob = NULL;
        }
        free(path);
        path = NULL;
    }
done:
    free(path);
    git_tree_free(sub);
    git_blob_free(blob);
    return rc;
}

static int plan_restore(Store *db, void *arg) {
    git_tree *tree = arg;
    int rc = reconcile_tree(db, db->state.nodes[0], tree, "", true, 0);
    git_oid actual;
    if (!rc)
        rc = view_tree(db, &actual);
    if (!rc && !git_oid_equal(&actual, git_tree_id(tree)))
        rc = -EIO;
    return rc;
}

int project_restore(Store *db, const git_oid *expected, const git_oid *target) {
    if (db->project->record_version < 4)
        return -EPROTONOSUPPORT;
    git_oid live, actual;
    git_tree *tree = NULL;
    int rc = view_tree(db, &live);
    if (rc)
        return rc;
    if (!git_oid_equal(expected, &live))
        return -ESTALE;
    if (git_oid_equal(&live, target))
        return 0;
    char ref[96];
    snprintf(ref, sizeof(ref), "refs/collab/snapshots/%s", git_oid_tostr_s(target));
    if (git_reference_name_to_id(&actual, db->repo, ref) || !git_oid_equal(&actual, target))
        return -ENOENT;
    GIT(git_tree_lookup(&tree, db->repo, target));
    Node *root = db->state.nodes[0];
    TRY(reconcile_tree(db, root, tree, "", false, 0));
    TRY(project_check(db->project));
    TRY(pin_snapshot(db->repo, &live, NULL));
    db->project->restoring = *target;
    TRY(txn_run(db, "restore", (Id){0}, plan_restore, tree));
    /* Only a committed restore may replace the previous undo receipt.
     * The snapshot itself is already pinned in case of interruption. */
    TRY(finish_undo(db));
    TRY(store_checkpoint(db));
done:
    memset(&db->project->restoring, 0, sizeof(git_oid));
    git_tree_free(tree);
    return rc;
}

int check_restore_paths(Store *db, const git_oid *target) {
    git_tree *tree = NULL;
    int rc = 0;
    GIT(git_tree_lookup(&tree, db->repo, target));
    TRY(reconcile_tree(db, db->state.nodes[0], tree, "", false, 0));
done:
    git_tree_free(tree);
    return rc;
}
