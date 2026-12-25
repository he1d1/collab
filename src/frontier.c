#include "internal.h"
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#define EXTRA "refs/heads/gitrope/"

static int order(const void *a, const void *b) {
    return git_oid_cmp(a, b);
}

/* Insert only if not dominated. Drop precisely the ancestors of the new
 * tip. Nothing here infers concurrency from wall clocks or replica IDs. */
static int add_head(git_repository *repo, const Frontier *f, const git_oid *tip,
                    Frontier *out) {
    size_t keep = 0;
    for (size_t i = 0; i < f->count; i++) {
        if (git_oid_equal(tip, &f->ids[i]))
            return 0;
        int older = git_graph_descendant_of(repo, &f->ids[i], tip);
        if (older < 0)
            return -EIO;
        if (older)
            return 0;
    }
    git_oid *p = calloc(f->count + 1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    for (size_t i = 0; i < f->count; i++) {
        int newer = git_graph_descendant_of(repo, tip, &f->ids[i]);
        if (newer < 0) {
            free(p);
            return -EIO;
        }
        if (!newer)
            p[keep++] = f->ids[i];
    }
    p[keep++] = *tip;
    if (f == out)
        free(out->ids);
    out->ids = p;
    out->count = keep;
    qsort(p, keep, sizeof(*p), order);
    return 1;
}

static void refname(char name[96], const git_oid *oid) {
    strcpy(name, EXTRA);
    git_oid_tostr(name + strlen(EXTRA), 41, oid);
}

int read_heads(git_repository *repo, Frontier *out) {
    int rc = 0;
    git_strarray names = {0};
    *out = (Frontier){0};
    GIT(git_reference_name_to_id(&out->main, repo, BRANCH));
    TRY(add_head(repo, out, &out->main, out));
    GIT(git_reference_list(&names, repo));
    for (size_t i = 0; i < names.count; i++) {
        const char *name = names.strings[i];
        if (strncmp(name, EXTRA, strlen(EXTRA)))
            continue;
        git_oid oid;
        char expected[96];
        GIT(git_reference_name_to_id(&oid, repo, name));
        refname(expected, &oid);
        if (strcmp(name, expected)) {
            rc = -EINVAL;
            goto done;
        }
        TRY(add_head(repo, out, &oid, out));
    }
    rc = 0;
done:
    git_strarray_dispose(&names);
    if (rc < 0) {
        free(out->ids);
        *out = (Frontier){0};
    }
    return rc;
}

/* Serialize cooperating writers across the entire frontier, including a
 * concurrent import which would leave main alone. Hold until publication. */
int lock_directory(Store *db) {
    if (db->mount_lock) {
        int copy = fcntl(db->mount_lock - 1, F_DUPFD_CLOEXEC, 0);
        return copy < 0 ? -errno : copy;
    }
    int fd = open(git_repository_path(db->repo), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        int rc = errno == EWOULDBLOCK ? -EBUSY : -errno;
        close(fd);
        return rc;
    }
    return fd;
}

int check_frontier(Store *db) {
    Frontier disk;
    int rc = read_heads(db->repo, &disk);
    if (!rc && (disk.count != db->heads.count || !git_oid_equal(&disk.main, &db->heads.main) ||
                memcmp(disk.ids, db->heads.ids, disk.count * sizeof(git_oid))))
        rc = -ESTALE;
    free(disk.ids);
    return rc;
}

int lock_store(Store *db) {
    int fd = lock_directory(db);
    if (fd < 0)
        return fd;
    /* A previous writer could have died after we opened this store.
     * Only a fresh open may recover a journal. Never append to it blindly. */
    struct stat st;
    int rc = 0;
    if (!fstatat(fd, WAL_FILE, &st, AT_SYMLINK_NOFOLLOW)) {
        if (!S_ISREG(st.st_mode) || st.st_size)
            rc = -ESTALE;
    } else if (errno != ENOENT)
        rc = -errno;
    if (rc) {
        close(fd);
        db->failed = true;
        return rc;
    }
    rc = check_frontier(db);
    if (rc) {
        close(fd);
        db->failed = true;
        return rc;
    }
    return fd;
}

static bool contains(const Frontier *f, const git_oid *id) {
    for (size_t i = 0; i < f->count; i++)
        if (git_oid_equal(&f->ids[i], id))
            return true;
    return false;
}

/* Publish exactly one ref before removing any dominated pins. An interrupted
 * cleanup only leaves redundant ancestors, normalized on the next open. */
int publish_head(Store *db, const git_oid *tip, const char *msg, bool local) {
    Frontier *old = &db->heads, next = {.main = old->main};
    git_reference *ref = NULL;
    int rc = 0;
    if (local) {
        /* Local commits explicitly parent all current heads. */
        next.ids = malloc(sizeof(*next.ids));
        if (!next.ids)
            return -ENOMEM;
        next.ids[0] = *tip;
        next.count = 1;
    } else {
        TRY(add_head(db->repo, old, tip, &next));
        if (!rc)
            goto done;
    }
    char name[96];
    int status;
    if (!old->count || !contains(&next, &old->main)) {
        next.main = *tip;
        status = git_reference_create_matching(&ref, db->repo, BRANCH, tip, old->count != 0,
                                               old->count ? &old->main : NULL, msg);
    } else {
        refname(name, tip);
        status = git_reference_create(&ref, db->repo, name, tip, 0, msg);
    }
    if (status == GIT_EMODIFIED || status == GIT_ELOCKED || status == GIT_EEXISTS) {
        rc = -ESTALE;
        goto done;
    }
    GIT(status);
    for (size_t i = 0; i < old->count; i++) {
        if (git_oid_equal(&old->main, &old->ids[i]) || contains(&next, &old->ids[i]))
            continue;
        refname(name, &old->ids[i]);
        /* This is only cleanup, not part of the commit point. */
        if (git_reference_remove(db->repo, name) < 0)
            fprintf(stderr, "gitrope: redundant pin retained: %s\n", name);
    }
    free(old->ids);
    *old = next;
    next.ids = NULL;
    rc = 0;
done:
    git_reference_free(ref);
    free(next.ids);
    return rc;
}

/* All per-batch locks on a mounted store are duplicates of this lock.
 * A concurrent offline command cannot race a clean, currently idle mount. */
int store_claim_mount(Store *db) {
    if (db->mount_lock)
        return -EBUSY;
    int fd = lock_store(db);
    if (fd < 0)
        return fd;
    db->mount_lock = fd + 1;
    return 0;
}
