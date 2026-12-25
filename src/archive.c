#include "project.h"
#include <unistd.h>

/* Only publish the selected user branch. Collaboration checkpoints,
 * stash, other local refs and the user's index never enter the pack. */
typedef struct {
    uint8_t *data;
    size_t size, capacity;
    int error;
} Pack;
static int append(void *data, size_t n, void *ctx) {
    Pack *p = ctx;
    if (n > PACKET_LIMIT - p->size)
        return p->error = -EFBIG;
    if (p->size + n > p->capacity) {
        size_t cap = 2 * (p->size + n);
        if (cap > PACKET_LIMIT)
            cap = PACKET_LIMIT;
        uint8_t *q = realloc(p->data, cap);
        if (!q)
            return p->error = -ENOMEM;
        p->capacity = cap;
        p->data = q;
    }
    memcpy(p->data + p->size, data, n);
    p->size += n;
    return 0;
}
int project_archive(git_repository *repo, const git_oid *tip, const git_oid *known,
                    uint8_t **bytes, size_t *size) {
    int rc = 0;
    Pack p = {0};
    git_packbuilder *builder = NULL;
    git_revwalk *walk = NULL;
    git_oid id = *tip;
    TRY(append(id.id, 20, &p));
    GIT(git_packbuilder_new(&builder, repo));
    GIT(git_revwalk_new(&walk, repo));
    GIT(git_revwalk_push(walk, tip));
    if (!git_oid_is_zero(known) && git_graph_descendant_of(repo, tip, known) == 1)
        GIT(git_revwalk_hide(walk, known));
    GIT(git_packbuilder_insert_walk(builder, walk));
    if (git_packbuilder_foreach(builder, append, &p) < 0) {
        rc = p.error ? p.error : -EIO;
        goto done;
    }
    *bytes = p.data;
    *size = p.size;
    p.data = NULL;
done:
    free(p.data);
    git_revwalk_free(walk);
    git_packbuilder_free(builder);
    return rc;
}

int project_receive(git_repository *repo, const char *branch, uint64_t peer, const git_oid *tip,
                    const uint8_t *data, size_t n) {
    int rc = 0;
    git_odb *odb = NULL;
    git_indexer *indexer = NULL;
    git_commit *commit = NULL;
    git_reference *ref = NULL;
    char *dir = NULL;
    char name[360];
    snprintf(name, sizeof(name), "refs/remotes/collab-%016" PRIx64 "/%s", peer, branch);
    if (n) {
        git_indexer_options opts;
        git_indexer_progress stats = {0};
        GIT(git_indexer_options_init(&opts, GIT_INDEXER_OPTIONS_VERSION));
        opts.verify = 1;
        GIT(git_repository_odb(&odb, repo));
        if (asprintf(&dir, "%sobjects/pack", git_repository_commondir(repo)) < 0) {
            rc = -ENOMEM;
            goto done;
        }
        if (mkdir(dir, 0777) && errno != EEXIST) {
            rc = -errno;
            goto done;
        }
        GIT(git_indexer_new(&indexer, dir, 0, odb, &opts));
        GIT(git_indexer_append(indexer, data, n, &stats));
        GIT(git_indexer_commit(indexer, &stats));
        GIT(git_odb_refresh(odb));
    }
    if (!git_oid_is_zero(tip))
        GIT(git_commit_lookup(&commit, repo, tip));
    git_oid prior;
    int old = git_reference_name_to_id(&prior, repo, name);
    if (!old && git_oid_equal(&prior, tip))
        goto done;
    if (old && old != GIT_ENOTFOUND) {
        rc = -EIO;
        goto done;
    }
    /* A force push, reset or rebase may discard an old tip. Keep a pin
     * before moving the peer's ref. Never change HEAD or refs/heads. */
    if (!old && (git_oid_is_zero(tip) || git_graph_descendant_of(repo, tip, &prior) != 1)) {
        char pin[112];
        snprintf(pin, sizeof(pin), "refs/collab/history/%016" PRIx64 "/%s", peer,
                 git_oid_tostr_s(&prior));
        GIT(git_reference_create(&ref, repo, pin, &prior, 1, "collab: retain prior tip"));
        git_reference_free(ref);
        ref = NULL;
    }
    if (git_oid_is_zero(tip)) {
        if (!old)
            GIT(git_reference_remove(repo, name));
    } else
        GIT(git_reference_create(&ref, repo, name, tip, 1, "collab: peer tip"));
done:
    git_reference_free(ref);
    git_commit_free(commit);
    git_indexer_free(indexer);
    git_odb_free(odb);
    free(dir);
    return rc;
}
