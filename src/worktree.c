#include "project.h"
#include "vfs.h"
#include <dirent.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <limits.h>
#include <sys/attr.h>
#define renameat2 renameatx_np
#define RENAME_NOREPLACE RENAME_EXCL
#define RENAME_EXCHANGE RENAME_SWAP
#define st_ctim st_ctimespec
#else
#include <linux/fs.h>
#include <sys/inotify.h>
#endif
#include <sys/file.h>
#include <unistd.h>

#ifdef TEST_PROJECTION
#include <signal.h>
static void crash_cut(const char *stage) {
    const char *cut = getenv("TEST_PROJECTION_CUT");
    if (cut && !strcmp(cut, stage))
        raise(SIGKILL);
}
#else
#define crash_cut(stage) ((void)0)
#endif

/* The real Git index belongs to Git. A separate, durable index records
 * the last common image of the disk and the collaboration engine. */
typedef struct {
    char **paths;
    size_t count, cap;
} Paths;

static int add(Paths *paths, const char *name) {
    if (paths->count == paths->cap) {
        size_t n = paths->cap ? paths->cap * 2 : 64;
        char **grow = reallocarray(paths->paths, n, sizeof(char *));
        if (!grow)
            return -ENOMEM;
        paths->paths = grow;
        paths->cap = n;
    }
    char *p = strdup(name);
    if (!p)
        return -ENOMEM;
    paths->paths[paths->count++] = p;
    return 0;
}
static int compare_path(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}
static int collect(Project *p, Paths *paths) {
    git_index *idx = NULL;
    git_status_list *list = NULL;
    int rc = 0;
    GIT(git_repository_index(&idx, p->git));
    GIT(git_index_read(idx, 0));
    if (git_index_has_conflicts(idx)) {
        rc = -EAGAIN;
        goto done;
    }
    git_index *sources[] = {idx, p->baseline, p->view};
    for (size_t j = 0; j < 3; j++) {
        for (size_t i = 0; i < git_index_entrycount(sources[j]); i++) {
            const git_index_entry *e = git_index_get_byindex(sources[j], i);
            if (!S_ISREG(e->mode) || (e->flags_extended & GIT_INDEX_ENTRY_SKIP_WORKTREE)) {
                fprintf(stderr, "unsupported index entry %s\n", e->path);
                rc = -ENOTSUP;
                goto done;
            }
            TRY(add(paths, e->path));
        }
    }
    if (p->untracked) {
        git_status_options opts;
        GIT(git_status_options_init(&opts, GIT_STATUS_OPTIONS_VERSION));
        opts.show = GIT_STATUS_SHOW_WORKDIR_ONLY;
        opts.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED | GIT_STATUS_OPT_RECURSE_UNTRACKED_DIRS;
        GIT(git_status_list_new(&list, p->git, &opts));
        for (size_t j = 0; j < git_status_list_entrycount(list); j++) {
            const git_status_entry *e = git_status_byindex(list, j);
            if (e->status & GIT_STATUS_WT_NEW)
                TRY(add(paths, e->index_to_workdir->new_file.path));
        }
    }
    if (paths->count)
        qsort(paths->paths, paths->count, sizeof(char *), compare_path);
done:
    git_status_list_free(list);
    git_index_free(idx);
    return rc;
}

#ifdef __APPLE__
/* A case- or normalization-insensitive lookup may open a different Git
 * name, including a private directory. Fail closed before using that fd. */
static int exact_name(int fd, const char *expected) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_NAME};
    struct {
        uint32_t length;
        attrreference_t name;
        char bytes[1024];
    } result;
    if (fgetattrlist(fd, &list, &result, sizeof(result), 0))
        return -errno;
    const char *actual = (char *)&result.name + result.name.attr_dataoffset;
    if (result.name.attr_length != strlen(expected) + 1 || strcmp(expected, actual)) {
        fprintf(stderr, "checkout name %s aliases %s, refusing to sync\n", expected, actual);
        return -EEXIST;
    }
    return 0;
}
#endif

/* Traverse one component at a time. Neither a received name nor a local
 * symlink can redirect a write into the Git metadata or outside this tree. */
static int parent_fd(int root, const char *path, bool create) {
    int dir = fcntl(root, F_DUPFD_CLOEXEC, 0);
    if (dir < 0)
        return -errno;
    for (;;) {
        size_t len = strcspn(path, "/");
        if (!len || len > 255) {
            close(dir);
            return -EINVAL;
        }
        char part[256];
        memcpy(part, path, len);
        part[len] = 0;
        if (!valid_name(part)) {
            close(dir);
            return -EPERM;
        }
        if (!path[len])
            return dir;
        if (create && mkdirat(dir, part, 0755) && errno != EEXIST) {
            int err = -errno;
            close(dir);
            return err;
        }
        int fd = openat(dir, part, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        int err = -errno;
        close(dir);
        if (fd < 0)
            return err;
#ifdef __APPLE__
        err = exact_name(fd, part);
        if (err) {
            close(fd);
            return err;
        }
#endif
        dir = fd;
        path += len + 1;
    }
}

typedef struct {
    uint8_t *data;
    size_t size;
    git_index_entry entry;
    struct stat stat;
} File;
static int read_disk(int dir, const char *name, File *out) {
    if (dir == -ENOENT)
        return 0;
    if (dir < 0)
        return dir;
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    struct stat *s = &out->stat, after;
    int rc = 0;
    if (fstat(fd, s)) {
        rc = -errno;
        goto done;
    }
    /* Atomic-save editors can unlink the opened inode at any point.
     * Retry from the directory rather than rejecting the new file. */
    if (!s->st_nlink) {
        rc = -EAGAIN;
        goto done;
    }
#ifdef __APPLE__
    rc = exact_name(fd, name);
    if (rc) {
        if (rc == -ENOENT || (!fstat(fd, &after) && !after.st_nlink))
            rc = -EAGAIN;
        goto done;
    }
#endif
    if (!S_ISREG(s->st_mode) || s->st_nlink != 1) {
        rc = -ENOTSUP;
        goto done;
    }
    if (s->st_size > MAX_INSERT) {
        rc = -EFBIG;
        goto done;
    }
    out->size = s->st_size;
    out->data = malloc(out->size + 1);
    if (!out->data) {
        rc = -ENOMEM;
        goto done;
    }
    for (size_t pos = 0; pos < out->size;) {
        ssize_t n = read(fd, out->data + pos, out->size - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            rc = n < 0 ? -errno : -EAGAIN;
            goto done;
        }
        pos += n;
    }
    if (fstatat(dir, name, &after, AT_SYMLINK_NOFOLLOW) < 0) {
        rc = errno == ENOENT ? -EAGAIN : -errno;
        goto done;
    }
    if (s->st_dev != after.st_dev || s->st_ino != after.st_ino ||
        after.st_nlink != 1 || s->st_size != after.st_size ||
        s->st_ctim.tv_sec != after.st_ctim.tv_sec ||
        s->st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
        rc = -EAGAIN;
        goto done;
    }
    out->entry.mode = (s->st_mode & 0111) ? GIT_FILEMODE_BLOB_EXECUTABLE : GIT_FILEMODE_BLOB;
    GIT(git_odb_hash(&out->entry.id, out->data, out->size, GIT_OBJECT_BLOB));
done:
    close(fd);
    return rc;
}
static bool same(const git_index_entry *a, const git_index_entry *b) {
    return (!a || !b) ? a == b : a->mode == b->mode && git_oid_equal(&a->id, &b->id);
}

static int capture(const char *name, const git_index_entry *shared, File *local) {
    char *path = NULL;
    if (asprintf(&path, "/%s", name) < 0)
        return -ENOMEM;
    int rc = 0;
    uint8_t *old = NULL;
    if (!local->data) {
        rc = operations.unlink(path);
        goto done;
    }
    if (!shared) {
        for (char *s = path + 1; (s = strchr(s, '/')); s++) {
            *s = 0;
            rc = operations.mkdir(path, 0755);
            *s = '/';
            if (rc && rc != -EEXIST)
                goto done;
        }
        TRY(operations.create(path, local->entry.mode & 0777, NULL));
    }
    if (!shared || !git_oid_equal(&shared->id, &local->entry.id)) {
        struct stat st;
        TRY(operations.getattr(path, &st, NULL));
        size_t n = st.st_size;
        if (n > MAX_INSERT) {
            rc = -EFBIG;
            goto done;
        }
        old = malloc(n + 1);
        if (!old) {
            rc = -ENOMEM;
            goto done;
        }
        if (n && operations.read(path, (char *)old, n, 0, NULL) != (int)n) {
            rc = -EIO;
            goto done;
        }
        size_t start = 0, end = 0, len = local->size;
        while (start < n && start < len && old[start] == local->data[start])
            start++;
        while (end < n - start && end < len - start &&
               old[n - end - 1] == local->data[len - end - 1])
            end++;
        TRY(vfs_splice(path, start, n - start - end, local->data + start, len - start - end));
    }
    if (shared && shared->mode != local->entry.mode)
        rc = operations.chmod(path, local->entry.mode & 0777, NULL);
done:
    free(old);
    free(path);
    return rc;
}

static int install(Store *db, int dir, const char *name, const git_index_entry *shared,
                   File *disk) {
    Project *p = db->project;
    git_blob *blob = NULL;
    int rc = 0, fd = -1;
    char tmp[64];
    uint64_t id;
    if (getrandom(&id, sizeof(id), 0) != sizeof(id))
        return -EIO;
    snprintf(tmp, sizeof(tmp), "edit-%016" PRIx64, id);
    if (shared) {
        GIT(git_blob_lookup(&blob, db->repo, &shared->id));
        size_t n = git_blob_rawsize(blob);
        if (n > MAX_INSERT) {
            rc = -EFBIG;
            goto done;
        }
        fd = openat(p->lock, tmp, O_CREAT | O_EXCL | O_CLOEXEC | O_WRONLY, 0600);
        if (fd < 0) {
            rc = -errno;
            goto done;
        }
        const uint8_t *bytes = git_blob_rawcontent(blob);
        while (n) {
            ssize_t k = write(fd, bytes, n);
            if (k < 0 && errno == EINTR)
                continue;
            if (k <= 0) {
                rc = -EIO;
                goto done;
            }
            n -= k;
            bytes += k;
        }
        mode_t mode = disk->data ? (disk->stat.st_mode & 0777) : 0644;
        mode = shared->mode & 0111 ? mode | ((mode & 0444) >> 2) : mode & ~0111;
        if (fchmod(fd, mode) || fsync(fd)) {
            rc = -errno;
            goto done;
        }
    }
    crash_cut("prepared");
    TRY(project_check(p));
    if (!disk->data) {
        if (renameat2(p->lock, tmp, dir, name, RENAME_NOREPLACE))
            rc = -errno;
        else if (fsync(dir))
            rc = -errno;
        goto done;
    }
    /* Keep the displaced inode until its contents have been verified.
     * If an editor raced the exchange, preserve both versions. */
    int moved = shared ? renameat2(p->lock, tmp, dir, name, RENAME_EXCHANGE)
                       : renameat2(dir, name, p->lock, tmp, RENAME_NOREPLACE);
    if (moved) {
        rc = -errno;
        goto done;
    }
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
    crash_cut("exchanged");
    File prior = {0};
    rc = read_disk(p->lock, tmp, &prior);
    if (rc || !prior.data || prior.stat.st_ino != disk->stat.st_ino ||
        !same(&disk->entry, &prior.entry)) {
        fprintf(stderr, "concurrent edit retained in %scollab/%s\n",
                git_repository_path(p->git), tmp);
        rc = -ESTALE;
    } else if (fsync(dir) || unlinkat(p->lock, tmp, 0))
        rc = -errno;
    free(prior.data);
done:
    if (fd >= 0) {
        close(fd);
        unlinkat(p->lock, tmp, 0);
    }
    git_blob_free(blob);
    return rc;
}

/* A durable dirty bit covers all exchanges until the common image is
 * durable. Recovery compares disk with both the old and desired image
 * before rolling forward. A third value is always a conflict. */
static int mark_projection(Store *db) {
    int dir = db->mount_lock - 1;
    int fd = openat(dir, "projection.pending",
                    O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_EXCL, 0600);
    if (fd < 0)
        return errno == EEXIST ? 0 : -errno;
    int rc = fsync(fd) || fsync(dir) ? -errno : 0;
    close(fd);
    return rc;
}

static int reconcile(Store *db, const char *path, bool *changed, bool check_only,
                     bool *marked) {
    Project *p = db->project;
    const git_index_entry *before = git_index_get_bypath(p->baseline, path, 0);
    const git_index_entry *shared = git_index_get_bypath(p->view, path, 0);
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    File disk = {0};
    int dir = parent_fd(p->root, path, false);
    int rc = read_disk(dir, name, &disk);
    if (rc)
        goto done;
    git_index_entry *local = disk.data ? &disk.entry : NULL;
    if (same(local, shared)) {
        if (!same(before, shared))
            *changed = true;
        goto done;
    }
    TRY(project_check(p));
    if (same(before, shared)) {
        if (!check_only)
            TRY(capture(path, shared, &disk));
    } else if (same(before, local)) {
        if (check_only)
            goto done;
        if (!*marked) {
            TRY(mark_projection(db));
            *marked = true;
            crash_cut("marked");
        }
        if (dir == -ENOENT)
            dir = parent_fd(p->root, path, true);
        if (dir < 0) {
            rc = dir;
            goto done;
        }
        TRY(install(db, dir, name, shared, &disk));
    } else {
        fprintf(stderr, "both disk and collaboration changed %s, refusing to overwrite\n",
                path);
        rc = -EEXIST;
        goto done;
    }
    *changed = true;
done:
    if (dir >= 0)
        close(dir);
    free(disk.data);
    if (rc && rc != -EAGAIN)
        fprintf(stderr, "working tree %s: %s\n", path, strerror(-rc));
    return rc;
}

static int refresh_view(Store *db, git_oid *oid) {
    Project *p = db->project;
    git_tree *tree = NULL;
    int rc = view_tree(db, oid);
    if (rc)
        return rc;
    GIT(git_tree_lookup(&tree, db->repo, oid));
    GIT(git_index_read_tree(p->view, tree));
    p->seen = db->ops.count;
done:
    git_tree_free(tree);
    return rc;
}
/* Directory notifications are hints only. The initial scan, periodic
 * audits and barriers use the full three-way comparison. Watch descriptors
 * are never reused after an overflow or a directory move. */
void project_unwatch(Project *p) {
#ifdef __APPLE__
    mac_watch_stop(p);
#endif
    if (p->watch)
        close(p->watch - 1);
    for (size_t i = 0; i < p->watch_cap; i++)
        free(p->watched[i]);
    free(p->watched);
    p->watched = NULL;
    p->watch_cap = p->watch = 0;
}

#ifdef __APPLE__
/* Only routine audits can yield. The Git index covers newly staged files
 * and the projection covers shared paths, including local unstaged ones.
 * Re-read the live indexes on each pass, never retain borrowed entries. */
static int audit_slice(Project *p, Paths *paths) {
    git_index *idx = NULL;
    int rc = 0;
    GIT(git_repository_index(&idx, p->git));
    GIT(git_index_read(idx, 0));
    if (git_index_has_conflicts(idx)) {
        rc = -EAGAIN;
        goto done;
    }
    const git_oid *checksum = git_index_checksum(idx);
    if (!checksum) {
        rc = -EIO;
        goto done;
    }
    if (!p->auditing || !git_oid_equal(checksum, &p->audit_index)) {
        p->audit_disk = p->audit_shared = 0;
        p->audit_index = *checksum;
    }
    p->auditing = true;
    for (int n = 0; n < 128; n++) {
        const git_index_entry *a = git_index_get_byindex(idx, p->audit_disk);
        const git_index_entry *b = git_index_get_byindex(p->baseline, p->audit_shared);
        if (!a && !b) {
            p->auditing = false;
            break;
        }
        if (a && (!S_ISREG(a->mode) || (a->flags_extended & GIT_INDEX_ENTRY_SKIP_WORKTREE))) {
            rc = -ENOTSUP;
            goto done;
        }
        int order = !a ? 1 : !b ? -1 : strcmp(a->path, b->path);
        TRY(add(paths, order <= 0 ? a->path : b->path));
        p->audit_disk += order <= 0;
        p->audit_shared += order >= 0;
    }
done:
    git_index_free(idx);
    return rc;
}

/* The stream covers the whole tree and persists across full audits. */
static bool notifications(Project *p, Paths *paths) {
    bool precise = !mac_watch_overflow(p);
    for (int i = 0; i < 1024; i++) {
        char path[PIPE_BUF];
        ssize_t n = read(p->watch - 1, path, sizeof(path));
        if (n < 0)
            return precise && errno == EAGAIN;
        if (n != sizeof(path))
            return false;
#ifdef TEST_PROJECTION
        if (getenv("TEST_MISSED_HINTS"))
            continue;
#endif
        if (!precise)
            continue;
        if (!path[0]) {
            precise = false;
            continue;
        }
        if (!git_index_get_bypath(p->baseline, path, 0) &&
            !git_index_get_bypath(p->view, path, 0)) {
            /* A sibling used for an atomic save has often disappeared by
             * delivery. There is nothing to import at an absent, unknown
             * path. Preserve the audit for aliases and possible additions. */
            int dir = parent_fd(p->root, path, false);
            if (dir >= 0) {
                const char *name = strrchr(path, '/');
                struct stat st;
                bool gone = fstatat(dir, name ? name + 1 : path, &st,
                                    AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT;
                close(dir);
                if (gone)
                    continue;
            }
            precise = false;
        } else if (add(paths, path))
            precise = false;
    }
    return false;
}
#else
static int watch_fd(Project *p, int fd) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    return inotify_add_watch(p->watch - 1, path,
                             IN_ONLYDIR | IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE |
                                 IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB | IN_DELETE_SELF |
                                 IN_MOVE_SELF);
}

static bool watch_dir(Project *p, int fd, const char *name, size_t len) {
    int wd = watch_fd(p, fd);
    if (wd < 0 || wd == p->index_watch)
        return false;
    if ((size_t)wd >= p->watch_cap) {
        size_t cap = (size_t)wd * 2 + 8;
        char **v = reallocarray(p->watched, cap, sizeof(*v));
        if (!v)
            return false;
        memset(v + p->watch_cap, 0, (cap - p->watch_cap) * sizeof(*v));
        p->watched = v;
        p->watch_cap = cap;
    }
    if (!p->watched[wd])
        p->watched[wd] = strndup(name, len);
    return p->watched[wd] && strlen(p->watched[wd]) == len &&
           !memcmp(name, p->watched[wd], len);
}

static void watch_start(Project *p) {
    project_unwatch(p);
    if (p->untracked)
        return;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return;
    p->watch = fd + 1;
    p->index_watch = watch_fd(p, p->dir);
    if (p->index_watch < 0 || !watch_dir(p, p->root, "", 0))
        project_unwatch(p);
}

static void watch_paths(Project *p, const Paths *paths) {
    const char *prior = NULL;
    for (size_t i = 0; p->watch && i < paths->count; i++) {
        const char *path = paths->paths[i];
        for (const char *slash = path; (slash = strchr(slash, '/')); slash++) {
            size_t len = slash + 1 - path;
            if (prior && !strncmp(prior, path, len))
                continue;
            char *probe = NULL;
            if (asprintf(&probe, "%.*sx", (int)len, path) < 0) {
                project_unwatch(p);
                return;
            }
            int dir = parent_fd(p->root, probe, false);
            free(probe);
            if (dir == -ENOENT)
                break;
            if (dir < 0 || !watch_dir(p, dir, path, len))
                project_unwatch(p);
            if (dir >= 0)
                close(dir);
            if (!p->watch)
                return;
        }
        prior = path;
    }
}

/* Discard the hints and rescan if membership of either index may have
 * changed. Always reopen beneath root with O_NOFOLLOW during reconcile. */
static bool notifications(Project *p, Paths *paths) {
    union {
        struct inotify_event event;
        char buf[16384];
    } block;
    for (int batch = 0; batch < 16; batch++) {
        ssize_t n = read(p->watch - 1, block.buf, sizeof(block.buf));
        if (n < 0)
            return errno == EAGAIN;
        for (size_t i = 0; i < (size_t)n;) {
            const struct inotify_event *e = (const void *)(block.buf + i);
            i += sizeof(*e) + e->len;
            if (!e->len || e->wd < 0 || (e->mask & (IN_ISDIR | IN_IGNORED | IN_Q_OVERFLOW)))
                return false;
            if (e->wd == p->index_watch) {
                if (!strcmp(e->name, "index"))
                    return false;
                continue;
            }
            if ((size_t)e->wd >= p->watch_cap || !p->watched[e->wd])
                return false;
            char *path = NULL;
            if (asprintf(&path, "%s%s", p->watched[e->wd], e->name) < 0)
                return false;
            bool tracked = git_index_get_bypath(p->baseline, path, 0) ||
                           git_index_get_bypath(p->view, path, 0);
            int rc = tracked ? add(paths, path) : -EAGAIN;
            free(path);
            if (rc)
                return false;
        }
    }
    return false;
}

#endif
static int delta_paths(Project *p, Paths *paths) {
    size_t a = 0, b = 0;
    while (a < git_index_entrycount(p->baseline) || b < git_index_entrycount(p->view)) {
        const git_index_entry *x = git_index_get_byindex(p->baseline, a);
        const git_index_entry *y = git_index_get_byindex(p->view, b);
        int c = !x ? 1 : !y ? -1 : strcmp(x->path, y->path);
        if (c || !same(x, y)) {
            int rc = add(paths, c <= 0 ? x->path : y->path);
            if (rc)
                return rc;
            if (c > 0)
                p->scan_after = 0; /* include newly created directories */
        }
        if (c <= 0)
            a++;
        if (c >= 0)
            b++;
    }
    return 0;
}

/* A single byte edit cannot change aliases or directory membership.
 * Update only that index entry. Transactions and structural edits still
 * take the complete view path. The disk comparison is unchanged. */
static int one_edit(Store *db, Paths *paths, const char **single) {
    Project *p = db->project;
    Node *file = find_id(&db->state, db->recent_edit);
    if (!file || !S_ISREG(file->mode))
        return 0;
    char path[4096];
    size_t left = sizeof(path) - 1;
    path[left] = 0;
    for (Node *cur = file; cur != db->state.nodes[0]; cur = cur->parent) {
        size_t len = strlen(cur->visible);
        if (!cur->parent || left < len + 1)
            return 0;
        left -= len;
        memcpy(path + left, cur->visible, len);
        path[--left] = '/';
    }
    const char *name = path + left + 1;
    const git_index_entry *before = git_index_get_bypath(p->baseline, name, 0);
    if (!before || !same(before, git_index_get_bypath(p->view, name, 0)))
        return 0;
    git_index_entry entry = {.mode = before->mode, .path = name};
    git_odb *odb = NULL;
    int rc = 0;
    GIT(git_repository_odb(&odb, db->repo));
    TRY(file_blob(&entry.id, odb, file));
    TRY(add(paths, name));
    GIT(git_index_add(p->view, &entry));
    /* add() owns a stable string even when collect() sorts the array. */
    *single = paths->paths[paths->count - 1];
    p->seen = db->ops.count;
done:
    git_odb_free(odb);
    return rc;
}

int project_sync(Store *db) {
    Project *p = db->project;
    if (!p)
        return 0;
    if (p->root < 0 || p->joining)
        return project_check(p);
    /* Guard the HEAD check too. A guarded rebase can temporarily detach
     * HEAD. Never wait here for a child that might call the daemon. */
    if (flock(p->root, LOCK_EX | LOCK_NB)) {
        p->scan_after = 0;
        return -errno;
    }
    int rc = project_check(p);
    if (rc) {
        p->scan_after = 0;
        flock(p->root, LOCK_UN);
        return rc;
    }
    Paths paths = {0};
    git_oid tree = {0};
    bool changed = false;
    int dir = db->mount_lock - 1;
    bool marked = !faccessat(dir, "projection.pending", F_OK, 0);
    bool preflight = marked || p->seen != db->ops.count;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    bool due = now.tv_sec >= p->scan_after;
#ifdef __APPLE__
    bool full = marked || !p->watch || !p->scan_after || !notifications(p, &paths);
    bool sliced = !full && due && !preflight;
    if (full)
        p->auditing = false;
    if (sliced)
        TRY(audit_slice(p, &paths));
#else
    bool full = marked || !p->watch || due || !notifications(p, &paths);
#endif
    const char *single = NULL;
    if (!marked && !zero(db->recent_edit) && p->seen != SIZE_MAX &&
        p->seen + 1 == db->ops.count)
        TRY(one_edit(db, &paths, &single));
    if (p->seen != db->ops.count)
        TRY(refresh_view(db, &tree));
    if (full) {
#ifndef __APPLE__
        watch_start(p);
#endif
        TRY(collect(p, &paths));
#ifndef __APPLE__
        watch_paths(p, &paths);
#endif
    } else {
        if (preflight && !single)
            TRY(delta_paths(p, &paths));
        if (paths.count > 1)
            qsort(paths.paths, paths.count, sizeof(char *), compare_path);
    }
    for (int check = preflight; check >= 0; check--) {
        for (size_t i = 0; i < paths.count; i++) {
            if (i && !strcmp(paths.paths[i], paths.paths[i - 1]))
                continue;
            TRY(reconcile(db, paths.paths[i], &changed, check, &marked));
        }
    }
    if (changed) {
        /* Count actual edits, not watcher hints. A single native edit can
         * share a batch with harmless notifications from prior writes. */
        if (!preflight && !zero(db->recent_edit) && p->seen + 1 == db->ops.count)
            TRY(one_edit(db, &paths, &single));
        if (single && p->seen == db->ops.count) {
            const git_index_entry *e = git_index_get_bypath(p->view, single, 0);
            rc = e ? git_index_add(p->baseline, e) : -EIO;
        } else {
            if (p->seen != db->ops.count || git_oid_is_zero(&tree))
                TRY(refresh_view(db, &tree));
            git_tree *t = NULL;
            GIT(git_tree_lookup(&t, db->repo, &tree));
            rc = git_index_read_tree(p->baseline, t);
            git_tree_free(t);
        }
        crash_cut("before-index");
        if (rc < 0 || git_index_write(p->baseline) < 0) {
            db->failed = true;
            rc = -EIO;
        }
    }
    if (!rc && marked) {
        crash_cut("after-index");
        int fd = openat(dir, "projection", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 || fsync(fd) || fsync(dir) || unlinkat(dir, "projection.pending", 0) ||
            fsync(dir))
            rc = -errno;
        if (fd >= 0)
            close(fd);
    }
#ifdef __APPLE__
    if (changed && !single)
        p->auditing = false; /* structural change can shift index positions */
    if (sliced && !p->auditing && !changed)
        full = true; /* entire periodic sweep completed */
#endif
    if (full) {
        /* Give the watcher a turn even if an audit took several seconds. */
        clock_gettime(CLOCK_MONOTONIC, &now);
        p->scan_after = now.tv_sec + 3;
    }
done:
    if (rc) {
        p->seen = SIZE_MAX;
        p->scan_after = 0;
    }
    flock(p->root, LOCK_UN);
    for (size_t i = 0; i < paths.count; i++)
        free(paths.paths[i]);
    free(paths.paths);
    return rc;
}

/* A restore must not turn a private/ignored path into a tracked file or
 * silently displace a symlink. Check every addition before the first edit. */
int project_check_new(Project *p, const char *path, bool directory) {
    if (p->root < 0)
        return 0;
    int dir = parent_fd(p->root, path, false);
    if (dir == -ENOENT)
        return 0;
    if (dir < 0)
        return dir;
    const char *name = strrchr(path, '/');
    struct stat s;
    int rc = 0;
    if (!fstatat(dir, name ? name + 1 : path, &s, AT_SYMLINK_NOFOLLOW)) {
        if (!directory || !S_ISDIR(s.st_mode))
            rc = -EEXIST;
    } else if (errno != ENOENT)
        rc = -errno;
    close(dir);
    return rc;
}
