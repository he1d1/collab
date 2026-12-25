#include "vfs.h"
#include "project.h"
#include <limits.h>
#ifdef __APPLE__
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE RENAME_EXCL
#endif
#else
#include <linux/fs.h>
#endif
#include <sys/statvfs.h>
#include <unistd.h>

/* One store per process. Only the event loop accesses the store. */
static Store *db;
void bind_store(Store *store) {
    db = store;
}

static int resolve(const char *path, VfsFile *fi, Node **out) {
    if (db->failed)
        return -EIO;
    State *s = &db->state;
    if (fi && fi->fh) {
        if (fi->fh > s->count)
            return -EBADF;
        *out = s->nodes[fi->fh - 1];
        return 0;
    }
    if (!path || path[0] != '/')
        return -EINVAL;
    Node *n = s->nodes[0];
    while (*++path) {
        if (!S_ISDIR(n->mode))
            return -ENOTDIR;
        size_t len = strcspn(path, "/");
        if (!len)
            return -EINVAL;
        if (len > 255)
            return -ENAMETOOLONG;
        char name[256];
        memcpy(name, path, len);
        name[len] = 0;
        n = child(s, n, name);
        if (!n)
            return -ENOENT;
        path += len;
        if (!*path)
            break;
    }
    *out = n;
    return 0;
}

static int destination(const char *path, Event *e, Node **parent) {
    const char *name = strrchr(path, '/');
    if (!name || *path != '/')
        return -EINVAL;
    if (strlen(name + 1) > 255)
        return -ENAMETOOLONG;
    if (!valid_name(name + 1))
        return -EPERM;
    char *dir = strndup(path, name == path ? 1 : name - path);
    if (!dir)
        return -ENOMEM;
    int rc = resolve(dir, NULL, parent);
    free(dir);
    if (rc)
        return rc;
    if (!S_ISDIR((*parent)->mode))
        return -ENOTDIR;
    strcpy(e->name, name + 1);
    e->parent = (*parent)->id;
    return 0;
}

static int attributes(const char *path, struct stat *st, VfsFile *fi) {
    Node *n;
    int rc = resolve(path, fi, &n);
    if (rc)
        return rc;
    memset(st, 0, sizeof(*st));
    st->st_ino = n->ino;
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_mode = n->mode;
    st->st_nlink = n->parent || zero(n->id) ? 1 : 0;
    if (S_ISDIR(n->mode)) {
        st->st_nlink++;
        for (size_t i = 1; i < db->state.count; i++) {
            Node *sub = db->state.nodes[i];
            if (sub->parent == n && S_ISDIR(sub->mode))
                st->st_nlink++;
        }
    }
    st->st_size = rope_size(&n->content);
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_blksize = 4096;
    st->st_mtime = st->st_ctime = st->st_atime =
        compare(n->modified.version, n->children_changed.version) >= 0
            ? n->modified.value
            : n->children_changed.value;
    return 0;
}

static int create_node(const char *path, mode_t mode, VfsFile *fi) {
    Node *dir;
    Event e = {0};
    int rc = destination(path, &e, &dir);
    return rc ? rc : create_at(dir, e.name, mode, fi);
}

int create_at(Node *dir, const char *name, mode_t mode, VfsFile *fi) {
    if (!dir)
        return -ENOENT;
    if (!S_ISDIR(dir->mode))
        return -ENOTDIR;
    if (!valid_name(name))
        return strlen(name) > 255 ? -ENAMETOOLONG : -EPERM;
    Event e = {.kind = CREATE, .mode = mode, .parent = dir->id};
    strcpy(e.name, name);
    int rc;
    if (child(&db->state, dir, e.name))
        return -EEXIST;
    rc = save(db, &e);
    if (!rc && fi)
        fi->fh = db->state.count;
    return rc;
}
static int make_file(const char *path, mode_t mode, VfsFile *fi) {
    return create_node(path, S_IFREG | (mode & 0777), fi);
}
static int make_dir(const char *path, mode_t mode) {
    return create_node(path, S_IFDIR | (mode & 0777), NULL);
}
static bool populated(Node *dir) {
    for (size_t i = 1; i < db->state.count; i++)
        if (db->state.nodes[i]->parent == dir)
            return true;
    return false;
}
static int remove_node(const char *path, bool directory) {
    Node *n;
    int rc = resolve(path, NULL, &n);
    if (rc)
        return rc;
    return remove_at(n, directory);
}
int remove_at(Node *n, bool directory) {
    if (!n)
        return -ENOENT;
    if (zero(n->id))
        return -EBUSY;
    if (directory && !S_ISDIR(n->mode))
        return -ENOTDIR;
    if (!directory && S_ISDIR(n->mode))
        return -EISDIR;
    if (directory && populated(n))
        return -ENOTEMPTY;
    Event e = {.kind = REMOVE, .target = n->id};
    return save(db, &e);
}
static int remove_file(const char *path) {
    return remove_node(path, false);
}
static int remove_dir(const char *path) {
    return remove_node(path, true);
}

static int move(const char *from, const char *to, unsigned flags) {
    if (flags & ~RENAME_NOREPLACE)
        return -EOPNOTSUPP;
    Node *n, *dir;
    int rc = resolve(from, NULL, &n);
    if (rc)
        return rc;
    if (zero(n->id))
        return -EBUSY;
    Event e = {.kind = MOVE, .target = n->id};
    rc = destination(to, &e, &dir);
    if (rc)
        return rc;
    return rename_at(n, dir, e.name, flags);
}
int rename_at(Node *n, Node *dir, const char *name, unsigned flags) {
    if (!n || !dir)
        return -ENOENT;
    if (!S_ISDIR(dir->mode))
        return -ENOTDIR;
    if (flags & ~RENAME_NOREPLACE)
        return -EOPNOTSUPP;
    if (!valid_name(name))
        return strlen(name) > 255 ? -ENAMETOOLONG : -EPERM;
    Event e = {.kind = MOVE, .target = n->id, .parent = dir->id};
    strcpy(e.name, name);
    if (below(dir, n))
        return -EINVAL;
    Node *old = child(&db->state, dir, e.name);
    if (old) {
        if (flags & RENAME_NOREPLACE)
            return -EEXIST;
        if (old == n)
            return 0;
        if (S_ISDIR(old->mode)) {
            if (!S_ISDIR(n->mode))
                return -EISDIR;
            if (populated(old))
                return -ENOTEMPTY;
        } else if (S_ISDIR(n->mode))
            return -ENOTDIR;
        e.replace = old->id;
    }
    return save(db, &e);
}

static int edit(Node *n, off_t off, size_t remove, const void *buf, size_t len) {
    if (!S_ISREG(n->mode))
        return -EISDIR;
    if (off < 0)
        return -EINVAL;
    Event e = {.kind = EDIT, .target = n->id};
    int rc = rope_plan(&n->content, off, remove, buf, len, &e.edit);
    if (!rc && (e.edit.count || e.edit.length))
        rc = save(db, &e);
    event_free(&e);
    return rc;
}

int vfs_splice(const char *path, off_t off, size_t remove, const void *buf, size_t len) {
    Node *n;
    int rc = resolve(path, NULL, &n);
    return rc ? rc : edit(n, off, remove, buf, len);
}

static int resize(const char *path, off_t size, VfsFile *fi) {
    Node *n;
    int rc = resolve(path, fi, &n);
    return rc ? rc : edit(n, size, SIZE_MAX, NULL, 0);
}
static int open_file(const char *path, VfsFile *fi) {
    Node *n;
    int rc = resolve(path, NULL, &n);
    if (rc)
        return rc;
    if (!S_ISREG(n->mode))
        return -EISDIR;
    fi->fh = n->ino;
    if (fi->flags & O_TRUNC)
        return resize(path, 0, fi);
    return 0;
}
static int read_file(const char *path, char *buf, size_t size, off_t offset,
                     VfsFile *fi) {
    Node *n;
    int rc = resolve(path, fi, &n);
    if (rc)
        return rc;
    if (!S_ISREG(n->mode))
        return -EISDIR;
    if (offset < 0 || size > INT_MAX)
        return -EINVAL;
    return (int)rope_read(&n->content, offset, buf, size);
}
static int write_file(const char *path, const char *buf, size_t size, off_t offset,
                      VfsFile *fi) {
    Node *n;
    int rc = resolve(path, fi, &n);
    if (rc || !size)
        return rc;
    if (fi && (fi->flags & O_APPEND))
        offset = rope_size(&n->content);
    rc = edit(n, offset, size, buf, size);
    return rc ? rc : (int)size;
}
static int permissions(const char *path, mode_t mode, VfsFile *fi) {
    Node *n;
    int rc = resolve(path, fi, &n);
    if (rc)
        return rc;
    if (zero(n->id))
        return -EPERM;
    Event e = {.kind = CHMOD, .target = n->id, .mode = mode & 0777};
    return save(db, &e);
}
static int times_set(const char *path, const struct timespec ts[2], VfsFile *fi) {
    Node *n;
    int rc = resolve(path, fi, &n);
    if (rc)
        return rc;
    if (zero(n->id) || (ts && ts[1].tv_nsec == UTIME_OMIT))
        return 0;
    Event e = {.kind = MTIME,
               .target = n->id,
               .time = !ts || ts[1].tv_nsec == UTIME_NOW ? time(NULL) : ts[1].tv_sec};
    return save(db, &e);
}
static int sync_file(const char *path, int data_only, VfsFile *fi) {
    (void)path;
    (void)data_only;
    (void)fi;
    int rc = project_sync(db);
    return rc ? rc : store_checkpoint(db);
}
static int flush_file(const char *path, VfsFile *fi) {
    (void)path;
    /* FUSE_FLUSH has no open flags on the wire. Flush the shared batch
     * even when fi->flags is zero. Repeated flushes are no-ops. */
    (void)fi;
    int rc = project_sync(db);
    return rc ? rc : store_checkpoint(db);
}
static int space(const char *path, struct statvfs *st) {
    (void)path;
    return statvfs(git_repository_path(db->repo), st) ? -errno : 0;
}
const struct VfsOperations operations = {.getattr = attributes,
                                           .create = make_file,
                                           .mkdir = make_dir,
                                           .unlink = remove_file,
                                           .rmdir = remove_dir,
                                           .rename = move,
                                           .open = open_file,
                                           .read = read_file,
                                           .write = write_file,
                                           .truncate = resize,
                                           .chmod = permissions,
                                           .utimens = times_set,
                                           .flush = flush_file,
                                           .fsync = sync_file,
                                           .fsyncdir = sync_file,
                                           .statfs = space};
