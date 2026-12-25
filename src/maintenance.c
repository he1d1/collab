#include "internal.h"
#include <pthread.h>
#include <stdatomic.h>

/* Only the daemon may publish refs, collect loose objects, or replace
 * live state. The worker has its own libgit2 repository and an immutable
 * base. New writes make its result stale, never an implicit rollback. */
typedef struct ArchiveJob {
    char *path;
    git_oid base, tip;
    size_t count;
    pthread_t thread;
    Store result;
    atomic_bool finished;
    int error;
} ArchiveJob;

static void *prepare(void *arg) {
    ArchiveJob *job = arg;
    Store source = {0};
    Store *result = &job->result;
    int rc = store_history(&source, job->path, &job->base, 1);
    if (!rc) {
        retire_anchors(&source.state);
        result->repo = source.repo;
        rc = archive_prepare(&source, result, &job->tip);
        if (!rc) {
            result->heads.ids = &job->tip;
            result->heads.count = 1;
            rc = state_archive(result, true);
            result->heads = (Frontier){0};
        }
        result->repo = NULL;
        state_free(&result->state);
        store_close(&source);
    }
    job->error = rc;
    atomic_store(&job->finished, true);
    return NULL;
}

int archive_schedule(Store *db) {
    if (db->job || db->wal || db->heads.count != 1)
        return -EAGAIN;
    ArchiveJob *job = calloc(1, sizeof(*job));
    if (!job)
        return -ENOMEM;
    atomic_init(&job->finished, false);
    job->base = db->heads.main;
    job->count = db->ops.count;
    job->path = strdup(git_repository_path(db->repo));
    int rc = job->path ? pthread_create(&job->thread, NULL, prepare, job) : ENOMEM;
    if (rc) {
        free(job->path);
        free(job);
        return -rc;
    }
    db->job = job;
    return 0;
}

int archive_poll(Store *db, bool block) {
    ArchiveJob *job = db->job;
    if (!block && !atomic_load(&job->finished))
        return 0;
    int err = pthread_join(job->thread, NULL);
    if (err)
        return err == EBUSY ? 0 : -err;
    int rc = job->error;
    db->job = NULL;
    if (!rc && !db->failed && !db->wal && db->ops.count == job->count &&
        git_oid_equal(&db->heads.main, &job->base)) {
        rc = archive_publish(db, &job->result, &job->tip);
        if (!rc) {
            size_t runs = retire_state(&db->state);
            fprintf(stderr,
                    "git-collab: background compacted %zu operations, retired %zu rope runs\n",
                    db->count, runs);
            int gc = prune_archive(db);
            if (gc)
                fprintf(stderr, "git-collab: deferred loose object cleanup: %s\n",
                        strerror(-gc));
        }
    } else if (!rc)
        fprintf(stderr, "git-collab: discarded stale background checkpoint\n");
    op_free(&job->result.ops);
    free(job->path);
    free(job);
    return rc;
}
