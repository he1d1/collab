#include "project.h"
#include "vfs.h"
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

static int branch(git_repository *repo, char name[256], git_oid *tip) {
    git_reference *head = NULL;
    if (git_reference_lookup(&head, repo, "HEAD") < 0)
        return -EIO;
    const char *ref = git_reference_symbolic_target(head);
    int rc = 0;
    if (!ref || strncmp(ref, "refs/heads/", 11) || strlen(ref + 11) >= 256)
        rc = -ESTALE;
    else {
        strcpy(name, ref + 11);
        int r = git_reference_name_to_id(tip, repo, ref);
        if (r == GIT_ENOTFOUND)
            memset(tip, 0, sizeof(*tip));
        else if (r < 0)
            rc = -EIO;
    }
    git_reference_free(head);
    return rc;
}

/* Never publish the intermediate files of a checkout, rebase or merge.
 * An agent is pinned to its starting branch for its entire lifetime. */
int project_check(Project *p) {
    const char *locks[] = {"index.lock", "HEAD.lock",        "rebase-merge", "rebase-apply",
                           "MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD"};
    for (size_t i = 0; i < sizeof(locks) / sizeof(*locks); i++)
        if (!faccessat(p->dir, locks[i], F_OK, 0))
            return -EAGAIN;
    if (git_repository_state(p->git) != GIT_REPOSITORY_STATE_NONE)
        return -EAGAIN;
    char name[256];
    git_oid tip;
    int rc = branch(p->git, name, &tip);
    if (rc || strcmp(name, p->branch))
        return -ESTALE;
    if (p->joining && !git_oid_equal(&tip, &p->commit))
        return -ESTALE;
    p->commit = tip;
    return 0;
}

/* Traverse Git in tree order. Equal base commits must produce equal operation
 * IDs, byte anchors, modes and fingerprints on independently cloned devices. */
static int seed_file(const char *root, const git_tree_entry *entry, void *payload) {
    Project *p = payload;
    const char *name = git_tree_entry_name(entry);
    if (!valid_name(name))
        return -EINVAL;
    char *path = NULL;
    if (asprintf(&path, "/%s%s", root, name) < 0)
        return -ENOMEM;
    git_filemode_t mode = git_tree_entry_filemode(entry);
    int rc = 0;
    git_blob *blob = NULL;
    if (mode == GIT_FILEMODE_TREE)
        rc = operations.mkdir(path, 0755);
    else if (mode == GIT_FILEMODE_BLOB || mode == GIT_FILEMODE_BLOB_EXECUTABLE) {
        GIT(git_blob_lookup(&blob, p->git, git_tree_entry_id(entry)));
        if (git_blob_rawsize(blob) > MAX_INSERT) {
            rc = -EFBIG;
            goto done;
        }
        TRY(operations.create(path, mode == GIT_FILEMODE_BLOB ? 0644 : 0755, NULL));
        if (git_blob_rawsize(blob))
            rc = vfs_splice(path, 0, 0, git_blob_rawcontent(blob), git_blob_rawsize(blob));
    } else {
        fprintf(stderr, "unsupported Git entry %s (symlink or submodule)\n", path);
        rc = -ENOTSUP;
    }
done:
    git_blob_free(blob);
    free(path);
    return rc;
}

static int seed(Project *p, const char *path) {
    Store db = {0};
    git_tree *tree = NULL;
    git_commit *commit = NULL;
    git_config *config = NULL;
    int rc = store_init(path);
    if (rc)
        return rc;
    TRY(store_open(&db, path));
    bind_store(&db);
    db.seeding = true;
    db.replica = 1; /* reserved import writer, scoped by branch and base */
    if (!git_oid_is_zero(&p->base)) {
        GIT(git_commit_lookup(&commit, p->git, &p->base));
        GIT(git_commit_tree(&tree, commit));
        TRY(git_tree_walk(tree, GIT_TREEWALK_PRE, seed_file, p));
    }
    TRY(store_checkpoint(&db));
    if (db.count >= ASYNC_RECORDS)
        TRY(state_archive(&db, false));
    GIT(git_repository_config(&config, db.repo));
    GIT(git_config_set_string(config, "collab.base", git_oid_tostr_s(&p->base)));
    if (p->joining)
        GIT(git_config_set_string(config, "collab.join", git_oid_tostr_s(&p->commit)));
done:
    git_config_free(config);
    git_tree_free(tree);
    git_commit_free(commit);
    if (db.repo) {
        int e = store_close(&db);
        if (!rc)
            rc = e;
    }
    return rc;
}

static int clean_checkout(Project *p) {
    git_status_list *list = NULL;
    git_status_options opts;
    int rc = 0;
    GIT(git_status_options_init(&opts, GIT_STATUS_OPTIONS_VERSION));
    opts.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED;
    GIT(git_status_list_new(&list, p->git, &opts));
    if (git_status_list_entrycount(list)) {
        fprintf(stderr, "join requires a clean checkout\n");
        rc = -EBUSY;
    }
done:
    git_status_list_free(list);
    return rc;
}

/* The checkout of a late clone already contains edits from the operation
 * stream. Never author them again. Wait for a live wave before comparing
 * that checkout to the fully received shared tree. */
int project_activate(Store *db) {
    Project *p = db->project;
    if (!p || !p->joining)
        return -EINVAL;
    git_config *cfg = NULL;
    int rc = 0;
    TRY(project_check(p));
    TRY(clean_checkout(p));
    TRY(store_checkpoint(db));
    GIT(git_repository_config(&cfg, db->repo));
    GIT(git_config_delete_entry(cfg, "collab.join"));
    p->joining = false;
    rc = project_sync(db);
done:
    git_config_free(cfg);
    return rc;
}

int project_open(Project *p, Store *db, const char *repo, const char *base, bool untracked) {
    return project_start(p, db, repo, base, untracked, NULL, NULL);
}

/* One active checkout per clone. Keep previous stores intact, and publish
 * the new selector atomically only after the new store opens successfully. */
static int selector(char path[64], const char *name, git_oid *key) {
    if (git_odb_hash(key, name, strlen(name), GIT_OBJECT_BLOB))
        return -EIO;
    snprintf(path, 64, "collab/%s.session", git_oid_tostr_s(key));
    return 0;
}
int project_selected(int dir, const char *name, git_oid *key, git_oid *private_key) {
    char path[64];
    if (selector(path, name, key))
        return -EIO;
    int fd = openat(dir, path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    char id[41];
    ssize_t n = read(fd, id, sizeof(id));
    close(fd);
    if (n != 40 || git_oid_fromstrn(key, id, 40) || git_oid_is_zero(key))
        return -EBADMSG;
    if (private_key)
        *private_key = *key;
    return 0;
}
static int select_session(Project *p) {
    char path[64], tmp[64], id[41];
    git_oid key;
    if (selector(path, p->branch, &key))
        return -EIO;
    git_oid_tostr(id, sizeof(id), &p->private_key);
    snprintf(tmp, sizeof(tmp), "collab/%s.new", id);
    int fd = openat(p->dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    int rc = write(fd, id, 40) != 40 || fsync(fd) ? -EIO : 0;
    if (close(fd) || rc || renameat(p->dir, tmp, p->dir, path) || fsync(p->lock)) {
        unlinkat(p->dir, tmp, 0);
        return -EIO;
    }
    return 0;
}
int project_preflight(git_repository *repo, const Invitation *offer) {
    if (!offer) {
        /* Avoid consuming a link for a checkout that is already busy.
         * project_start acquires the authoritative lock after admission. */
        int dir = open(git_repository_path(repo), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (dir < 0)
            return -errno;
        int lock = openat(dir, "collab", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int err = lock < 0 && errno != ENOENT ? -errno : 0;
        close(dir);
        if (lock >= 0) {
            if (flock(lock, LOCK_SH | LOCK_NB)) {
                err = -errno;
                fprintf(stderr, "stop the existing daemon before joining\n");
            }
            close(lock);
        }
        if (err)
            return err;
    }
    Project p = {.git = repo};
    int rc = branch(repo, p.branch, &p.commit);
    if (rc)
        return rc;
    if (offer && (memcmp(p.branch, offer->branch, sizeof(p.branch)) ||
                  memcmp(p.commit.id, offer->base, 20))) {
        fprintf(stderr,
                "join requires the same branch and starting commit. Use a matching clone.\n");
        return -ESTALE;
    }
    if (!git_repository_workdir(repo) || git_oid_is_zero(&p.commit) ||
        git_repository_state(repo) != GIT_REPOSITORY_STATE_NONE) {
        fprintf(stderr,
                "join requires a checkout with a commit and no Git operation in progress\n");
        return -EINVAL;
    }
    return clean_checkout(&p);
}

int project_start(Project *p, Store *db, const char *repo, const char *base, bool untracked,
                  const git_oid *session, const Invitation *expected) {
    *p = (Project){.root = -1, .lock = -1, .dir = -1, .untracked = untracked};
    git_object *rev = NULL;
    git_config *cfg = NULL;
    git_buf val = GIT_BUF_INIT;
    char *path = NULL, *temp = NULL, *manifest = NULL;
    int rc = 0;
    GIT(git_repository_open(&p->git, repo));
    const char *dir = git_repository_path(p->git), *work = git_repository_workdir(p->git);
    p->dir = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (p->dir < 0) {
        rc = -errno;
        goto done;
    }
    if (work) {
        p->root = open(work, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (p->root < 0) {
            rc = -errno;
            goto done;
        }
    }
    if (mkdirat(p->dir, "collab", 0700) && errno != EEXIST) {
        rc = -errno;
        goto done;
    }
    p->lock = openat(p->dir, "collab", O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (p->lock < 0 || flock(p->lock, LOCK_EX | LOCK_NB)) {
        rc = -errno;
        goto done;
    }
    GIT(git_repository_config_snapshot(&cfg, p->git));
    p->record_version = 5;
    int32_t version;
    int ver_rc = git_config_get_int32(&version, cfg, "collab.recordversion");
    if (!ver_rc && version >= 2 && version <= 5)
        p->record_version = version;
    else if (ver_rc != GIT_ENOTFOUND) {
        rc = -EINVAL;
        goto done;
    }
    const char *author = NULL;
    if (git_config_get_string(&author, cfg, "collab.author") < 0)
        git_config_get_string(&author, cfg, "user.name");
    if (author && strlen(author) < sizeof(p->author))
        strcpy(p->author, author);
    git_config_free(cfg);
    cfg = NULL;
    TRY(branch(p->git, p->branch, &p->commit));
    TRY(project_check(p));
    git_oid key;
    TRY(project_selected(p->dir, p->branch, &key, &p->private_key));
    if (session) {
        char pending[80];
        snprintf(pending, sizeof(pending), "%s.git/projection.pending", git_oid_tostr_s(&key));
        if (!faccessat(p->lock, pending, F_OK, 0) || errno != ENOENT) {
            fprintf(stderr,
                    "run git collab daemon to recover the interrupted checkout first\n");
            rc = -EBUSY;
            goto done;
        }
        if (git_oid_is_zero(&p->commit) || !work) {
            fprintf(stderr, "invites require a checkout with a starting commit\n");
            rc = -EINVAL;
            goto done;
        }
        if (expected) {
            TRY(project_preflight(p->git, expected));
            if (memcmp(expected->base, p->commit.id, 20) ||
                strcmp(expected->branch, p->branch)) {
                rc = -ESTALE;
                goto done;
            }
        }
        git_oid ids[2] = {*session};
        GIT(git_odb_hash(&ids[1], p->branch, strlen(p->branch), GIT_OBJECT_BLOB));
        GIT(git_odb_hash(&key, ids, sizeof(ids), GIT_OBJECT_BLOB));
        p->private_key = key;
    }
    if (asprintf(&path, "%scollab/%s.git", dir, git_oid_tostr_s(&key)) < 0) {
        rc = -ENOMEM;
        goto done;
    }
    p->base = p->commit;
    if (base) {
        if (!strcmp(base, "empty"))
            memset(&p->base, 0, sizeof(p->base));
        else {
            GIT(git_revparse_single(&rev, p->git, base));
            if (git_object_type(rev) != GIT_OBJECT_COMMIT) {
                rc = -EINVAL;
                goto done;
            }
            p->base = *git_object_id(rev);
        }
    }
    if (session && !access(path, F_OK)) {
        rc = -EEXIST;
        goto done;
    }
    if (access(path, F_OK)) {
        if (!session && !git_oid_is_zero(&p->private_key)) {
            fprintf(stderr, "selected session store is missing\n");
            rc = -ESTALE;
            goto done;
        }
        if (errno != ENOENT) {
            rc = -errno;
            goto done;
        }
        p->joining = work && base && !git_oid_equal(&p->base, &p->commit);
        if (p->joining) {
            if (git_oid_is_zero(&p->commit)) {
                rc = -EINVAL;
                goto done;
            }
            TRY(clean_checkout(p));
        }
        if (asprintf(&temp, "%scollab/new-XXXXXX", dir) < 0) {
            rc = -ENOMEM;
            goto done;
        }
        if (!mkdtemp(temp)) {
            rc = -errno;
            goto done;
        }
        TRY(seed(p, temp));
        if (rename(temp, path) || fsync(p->lock)) {
            rc = -errno;
            goto done;
        }
    }
    TRY(store_open(db, path));
    TRY(store_claim_mount(db));
    bind_store(db);
    GIT(git_repository_config_snapshot(&cfg, db->repo));
    GIT(git_config_get_string_buf(&val, cfg, "collab.base"));
    git_oid pinned;
    GIT(git_oid_fromstr(&pinned, val.ptr));
    if (base && !git_oid_equal(&pinned, &p->base)) {
        rc = -ESTALE;
        goto done;
    }
    p->base = pinned;
    const char *joining = NULL;
    int status = git_config_get_string(&joining, cfg, "collab.join");
    if (!status) {
        git_oid original;
        GIT(git_oid_fromstr(&original, joining));
        if (!work || !git_oid_equal(&p->commit, &original)) {
            rc = -ESTALE;
            goto done;
        }
        p->joining = true;
        TRY(clean_checkout(p));
    } else if (status != GIT_ENOTFOUND) {
        rc = -EIO;
        goto done;
    }
    git_oid pair[] = {key, pinned};
    GIT(git_odb_hash(&p->scope, pair, sizeof(pair), GIT_OBJECT_BLOB));
    if (!git_oid_is_zero(&p->private_key)) {
        char status[80];
        snprintf(status, sizeof(status), "collab/%s.git/participants", git_oid_tostr_s(&key));
        unlinkat(p->dir, status, 0);
    }
    db->project = p;
    TRY(finish_undo(db));
    if (db->cached)
        retire_anchors(&db->state);
    if (work) {
        /* We own both the checkout's collab lock and this store's lock.
         * A killed libgit2 writer may leave an unpublished index behind.
         * Never touch Git's index.lock or follow a replacement link. */
        int store = db->mount_lock - 1;
        struct stat st;
        if (!fstatat(store, "projection.lock", &st, AT_SYMLINK_NOFOLLOW)) {
            if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1) {
                rc = -EPERM;
                goto done;
            }
            if (unlinkat(store, "projection.lock", 0) || fsync(store)) {
                rc = -errno;
                goto done;
            }
        } else if (errno != ENOENT) {
            rc = -errno;
            goto done;
        }
        if (asprintf(&manifest, "%s/projection", path) < 0) {
            rc = -ENOMEM;
            goto done;
        }
        GIT(git_index_open(&p->baseline, manifest));
        GIT(git_index_new(&p->view));
        p->seen = SIZE_MAX;
        if (access(manifest, F_OK)) {
            if (errno != ENOENT) {
                rc = -errno;
                goto done;
            }
            git_oid oid;
            git_tree *tree = NULL;
            if (p->joining) {
                git_commit *head = NULL;
                GIT(git_commit_lookup(&head, p->git, &p->commit));
                int err = git_commit_tree(&tree, head);
                git_commit_free(head);
                GIT(err);
            } else {
                TRY(view_tree(db, &oid));
                GIT(git_tree_lookup(&tree, db->repo, &oid));
            }
            rc = git_index_read_tree(p->baseline, tree);
            git_tree_free(tree);
            if (rc < 0) {
                rc = -EIO;
                goto done;
            }
            GIT(git_index_write(p->baseline));
        }
        if (expected)
            TRY(project_preflight(p->git, expected));
        TRY(project_sync(db));
    }
    if (session)
        TRY(select_session(p));
done:
    git_object_free(rev);
    git_config_free(cfg);
    git_buf_dispose(&val);
    free(path);
    free(temp);
    free(manifest);
    return rc;
}

void project_free(Project *p) {
    project_unwatch(p);
    git_index_free(p->baseline);
    git_index_free(p->view);
    git_repository_free(p->git);
    if (p->root >= 0)
        close(p->root);
    if (p->dir >= 0)
        close(p->dir);
    if (p->lock >= 0)
        close(p->lock);
}
