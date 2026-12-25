#include "vfs.h"
#include <sys/statvfs.h>
#include <unistd.h>

/* One mount owns one serialized Store. Kernel node IDs are stable slots,
 * never paths or heap addresses. The move log retains unlinked nodes and
 * rope anchors, so a FORGET drops no storage and slots are never reused. */
static Node *node(fuse_req_t req, fuse_ino_t ino) {
    Store *db = fuse_req_userdata(req);
    if (db->failed || !ino || ino > db->state.count)
        return NULL;
    return db->state.nodes[ino - 1];
}
static Node *lookup(fuse_req_t req, fuse_ino_t parent, const char *name) {
    Store *db = fuse_req_userdata(req);
    Node *dir = node(req, parent);
    if (!dir || !S_ISDIR(dir->mode))
        return NULL;
    return child(&db->state, dir, name);
}
static int attributes(fuse_ino_t ino, struct stat *st) {
    VfsFile fi = {.fh = ino};
    return operations.getattr(NULL, st, &fi);
}
static void reply_entry(fuse_req_t req, Node *n, struct fuse_file_info *fi) {
    Store *db = fuse_req_userdata(req);
    if (!n) {
        fuse_reply_err(req, db->failed ? EIO : ENOENT);
        return;
    }
    struct fuse_entry_param e = {.ino = n->ino, .generation = 1}; /* zero cache TTLs */
    int rc = attributes(n->ino, &e.attr);
    if (rc)
        fuse_reply_err(req, -rc);
    else if (fi) {
        fi->fh = n->ino;
        fi->direct_io = 1;
        fuse_reply_create(req, &e, fi);
    } else
        fuse_reply_entry(req, &e);
}
static void ll_lookup(fuse_req_t req, fuse_ino_t parent, const char *name) {
    reply_entry(req, lookup(req, parent, name), NULL);
}
static void ll_forget(fuse_req_t req, fuse_ino_t ino, uint64_t count) {
    (void)ino;
    (void)count;
    fuse_reply_none(req);
}
static void ll_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    (void)fi;
    struct stat st;
    int rc = attributes(ino, &st);
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_attr(req, &st, 0);
}
static void ll_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *st, int mask,
                       struct fuse_file_info *fi) {
    (void)fi;
    VfsFile f = {.fh = ino};
    int rc = 0;
    if (((mask & FUSE_SET_ATTR_UID) && st->st_uid != getuid()) ||
        ((mask & FUSE_SET_ATTR_GID) && st->st_gid != getgid()))
        rc = -EPERM;
    if (!rc && (mask & FUSE_SET_ATTR_SIZE))
        rc = operations.truncate(NULL, st->st_size, &f);
    if (!rc && (mask & FUSE_SET_ATTR_MODE))
        rc = operations.chmod(NULL, st->st_mode, &f);
    if (!rc && (mask & (FUSE_SET_ATTR_MTIME | FUSE_SET_ATTR_MTIME_NOW))) {
#ifdef __APPLE__
        struct timespec ts[2] = {st->st_atimespec, st->st_mtimespec};
#else
        struct timespec ts[2] = {st->st_atim, st->st_mtim};
#endif
        if (mask & FUSE_SET_ATTR_MTIME_NOW)
            ts[1].tv_nsec = UTIME_NOW;
        rc = operations.utimens(NULL, ts, &f);
    }
    if (rc)
        fuse_reply_err(req, -rc);
    else
        ll_getattr(req, ino, NULL);
}
static void make(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
                 struct fuse_file_info *fi) {
    int rc = create_at(node(req, parent), name, mode, NULL);
    if (rc)
        fuse_reply_err(req, -rc);
    else
        reply_entry(req, lookup(req, parent, name), fi);
}
static void ll_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
                      struct fuse_file_info *fi) {
    make(req, parent, name, S_IFREG | (mode & 0777), fi);
}
static void ll_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
                     dev_t dev) {
    (void)dev;
    if (S_ISREG(mode))
        make(req, parent, name, S_IFREG | (mode & 0777), NULL);
    else
        fuse_reply_err(req, EOPNOTSUPP);
}
static void ll_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode) {
    make(req, parent, name, S_IFDIR | (mode & 0777), NULL);
}
static void ll_unlink(fuse_req_t req, fuse_ino_t parent, const char *name) {
    fuse_reply_err(req, -remove_at(lookup(req, parent, name), false));
}
static void ll_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name) {
    fuse_reply_err(req, -remove_at(lookup(req, parent, name), true));
}
static void ll_rename(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t to,
                      const char *dest, unsigned flags) {
    fuse_reply_err(req, -rename_at(lookup(req, parent, name), node(req, to), dest, flags));
}
static void ll_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    Node *n = node(req, ino);
    int rc = !n ? -ESTALE : !S_ISREG(n->mode) ? -EISDIR : 0;
    fi->fh = ino;
    fi->direct_io = 1;
    if (!rc && (fi->flags & O_TRUNC))
        rc = operations.truncate(NULL, 0, &(VfsFile){.fh = ino});
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_open(req, fi);
}
static void ll_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    Node *n = node(req, ino);
    if (!n || !S_ISDIR(n->mode)) {
        fuse_reply_err(req, n ? ENOTDIR : ESTALE);
        return;
    }
    fi->fh = ino;
    fuse_reply_open(req, fi);
}
static void ll_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                       struct fuse_file_info *fi) {
    (void)fi;
    Store *db = fuse_req_userdata(req);
    Node *dir = node(req, ino);
    if (!dir || off < 0) {
        fuse_reply_err(req, dir ? EINVAL : ESTALE);
        return;
    }
    char *buf = malloc(size ? size : 1);
    if (!buf) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    size_t used = 0;
    /* The cursor is the allocation slot, stable across concurrent moves. */
    for (size_t i = off; i < db->state.count + 1; i++) {
        Node *n = i == 0   ? dir
                  : i == 1 ? (dir->parent ? dir->parent : dir)
                           : db->state.nodes[i - 1];
        if (i >= 2 && n->parent != dir)
            continue;
        const char *name = i == 0 ? "." : i == 1 ? ".." : n->visible;
        struct stat st = {.st_ino = n->ino, .st_mode = n->mode};
        size_t len = fuse_add_direntry(req, buf + used, size - used, name, &st, i + 1);
        if (len > size - used)
            break;
        used += len;
    }
    fuse_reply_buf(req, buf, used);
    free(buf);
}
static void ll_read(fuse_req_t req, fuse_ino_t ino, size_t length, off_t off,
                    struct fuse_file_info *fi) {
    if (fi->fh != ino) {
        fuse_reply_err(req, EBADF);
        return;
    }
    char *buf = malloc(length ? length : 1);
    if (!buf) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    int n = operations.read(NULL, buf, length, off, &(VfsFile){.fh = ino});
    if (n < 0)
        fuse_reply_err(req, -n);
    else
        fuse_reply_buf(req, buf, n);
    free(buf);
}
static void ll_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t len, off_t off,
                     struct fuse_file_info *fi) {
    VfsFile f = {.fh = ino, .flags = fi->flags};
    int n = fi->fh == ino ? operations.write(NULL, buf, len, off, &f) : -EBADF;
    if (n < 0)
        fuse_reply_err(req, -n);
    else
        fuse_reply_write(req, n);
}
static void ll_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    (void)ino;
    (void)fi;
    fuse_reply_err(req, -operations.flush(NULL, NULL));
}
static void ll_sync(fuse_req_t req, fuse_ino_t ino, int data_only, struct fuse_file_info *fi) {
    (void)ino;
    (void)fi;
    fuse_reply_err(req, -operations.fsync(NULL, data_only, NULL));
}
static void ll_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    (void)ino;
    (void)fi;
    fuse_reply_err(req, 0);
}
static void ll_statfs(fuse_req_t req, fuse_ino_t ino) {
    (void)ino;
    struct statvfs st;
    int rc = operations.statfs(NULL, &st);
    if (rc)
        fuse_reply_err(req, -rc);
    else
        fuse_reply_statfs(req, &st);
}
const struct fuse_lowlevel_ops inode_ops = {.lookup = ll_lookup,
                                            .forget = ll_forget,
                                            .getattr = ll_getattr,
                                            .setattr = ll_setattr,
                                            .mkdir = ll_mkdir,
                                            .mknod = ll_mknod,
                                            .create = ll_create,
                                            .unlink = ll_unlink,
                                            .rmdir = ll_rmdir,
                                            .rename = ll_rename,
                                            .open = ll_open,
                                            .opendir = ll_opendir,
                                            .readdir = ll_readdir,
                                            .read = ll_read,
                                            .write = ll_write,
                                            .flush = ll_flush,
                                            .fsync = ll_sync,
                                            .fsyncdir = ll_sync,
                                            .release = ll_release,
                                            .releasedir = ll_release,
                                            .statfs = ll_statfs};
