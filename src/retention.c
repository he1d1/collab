#include "project.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

/* Keep exactly one private checkout tree and an immutable list of operations.
 * Bound segments by the normal batch size except for indivisible large items.
 * Git deduplicates identical segments across archive generations. */
int archive_commit(Store *db, git_oid *tip) {
    git_treebuilder *log = NULL;
    git_blob *cache = NULL;
    git_oid view, oid;
    uint8_t *segment = NULL;
    int rc = 0;
    TRY(view_tree(db, &view));
    GIT(git_treebuilder_new(&log, db->repo, NULL));
    size_t index = 0;
    for (size_t i = 0; i < db->ops.count;) {
        size_t start = i, size = 4;
        do {
            Record *r = db->ops.items + i++;
            if (r->legacy || r->length < PROOF_OFFSET + 20 || r->length > UINT32_MAX ||
                size > SIZE_MAX - 4 - r->length) {
                rc = -EBADMSG;
                goto done;
            }
            size += 4 + r->length;
        } while (i < db->ops.count && size < BATCH_BYTES &&
                 db->ops.items[i].length < BATCH_BYTES - size);
        segment = malloc(size);
        if (!segment) {
            rc = -ENOMEM;
            goto done;
        }
        memcpy(segment, "GA01", 4);
        size_t pos = 4;
        for (size_t j = start; j < i; j++) {
            op_scan(&db->ops, j);
            Record *r = db->ops.items + j;
            uint32_t n = htonl(r->length);
            memcpy(segment + pos, &n, 4);
            pos += 4;
            TRY(wire_payload(db, r, &cache, segment + pos));
            /* The chain proof is derived from the preceding operation by
             * the same writer. Zero padding compresses with the header. */
            memset(segment + pos + PROOF_OFFSET, 0, 20);
            pos += r->length;
        }
        GIT(git_blob_create_frombuffer(&oid, db->repo, segment, size));
        free(segment);
        segment = NULL;
        char name[48];
        snprintf(name, sizeof(name), "archive-%016zx", index++);
        GIT(git_treebuilder_insert(NULL, log, name, &oid, GIT_FILEMODE_BLOB));
    }
    rc = archive_finish(db->repo, log, &view, tip);
done:
    free(segment);
    git_treebuilder_free(log);
    git_blob_free(cache);
    return rc;
}

int archive_finish(git_repository *repo, git_treebuilder *log, const git_oid *view,
                   git_oid *tip) {
    int rc = 0;
    git_treebuilder *root = NULL;
    git_tree *visible = NULL, *tree = NULL;
    git_signature *sig = NULL;
    git_oid oid;
    GIT(git_treebuilder_write(&oid, log));
    GIT(git_tree_lookup(&visible, repo, view));
    GIT(git_treebuilder_new(&root, repo, visible));
    GIT(git_treebuilder_insert(NULL, root, LOG_NAME, &oid, GIT_FILEMODE_TREE));
    GIT(git_treebuilder_write(&oid, root));
    GIT(git_tree_lookup(&tree, repo, &oid));
    GIT(git_signature_new(&sig, "git-collab", "collab@localhost", 0, 0));
    GIT(git_commit_create(tip, repo, NULL, sig, sig, NULL, "collab: operation archive", tree, 0,
                          NULL));
done:
    git_signature_free(sig);
    git_tree_free(tree);
    git_tree_free(visible);
    git_treebuilder_free(root);
    return rc;
}

/* Readers take a shared lock before asking the daemon for immutable heads.
 * Never wait here: the reader may itself be waiting for a daemon response.
 * Pruning only concerns loose, unreachable objects of this private store.
 * Exclude environment overrides (especially GIT_OBJECT_DIRECTORY). */
int prune_archive(Store *db) {
    Project *p = db->project;
    const char *path = git_repository_path(db->repo);
    if (!p || !db->mount_lock || !git_repository_is_bare(db->repo))
        return -EINVAL;
    git_oid key = p->private_key;
    if (git_oid_is_zero(&key) &&
        git_odb_hash(&key, p->branch, strlen(p->branch), GIT_OBJECT_BLOB))
        return -EIO;
    char name[48];
    snprintf(name, sizeof(name), "%s.git", git_oid_tostr_s(&key));
    struct stat a, b;
    int fd = db->mount_lock - 1;
    if (fstat(fd, &a) || fstatat(p->lock, name, &b, AT_SYMLINK_NOFOLLOW) ||
        !S_ISDIR(b.st_mode) || a.st_dev != b.st_dev || a.st_ino != b.st_ino ||
        fstatat(fd, "objects", &b, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(b.st_mode))
        return -ESTALE;
    if (flock(p->dir, LOCK_EX | LOCK_NB))
        return -errno;
    int rc = 0;
    char *args[] = {"git", "--git-dir", (char *)path, "prune", "--expire=now", NULL};
    char *env[] = {"PATH=/usr/bin:/bin", "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null",
                   NULL};
    pid_t pid;
    const char *git = access("/usr/bin/git", X_OK) ? "/bin/git" : "/usr/bin/git";
    /* Keep both leases alive if the daemon dies while Git is collecting.
     * The next writer or history reader must wait for this child too. */
    posix_spawn_file_actions_t actions;
    rc = -posix_spawn_file_actions_init(&actions);
    if (!rc) {
        int dst = (fd > p->dir ? fd : p->dir) + 1;
        rc = -posix_spawn_file_actions_adddup2(&actions, fd, dst);
        if (!rc)
            rc = -posix_spawn_file_actions_adddup2(&actions, p->dir, dst + 1);
        if (!rc)
            rc = -posix_spawn(&pid, git, &actions, NULL, args, env);
        posix_spawn_file_actions_destroy(&actions);
    }
    if (!rc) {
        int status;
        pid_t result;
        do
            result = waitpid(pid, &status, 0);
        while (result < 0 && errno == EINTR);
        if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
            rc = -EIO;
    }
    flock(p->dir, LOCK_UN);
    return rc;
}
