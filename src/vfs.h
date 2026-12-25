#pragma once
#define FUSE_USE_VERSION 31
#include "store.h"
#include <fcntl.h>
#include <sys/statvfs.h>
struct fuse_session;
#ifdef HAVE_FUSE3
#include <fuse.h>
#include <fuse_lowlevel.h>
extern const struct fuse_lowlevel_ops inode_ops;
#endif

/* Engine handles do not depend on the installed mount library's ABI. */
typedef struct {
    uint64_t fh;
    int flags;
} VfsFile;

extern const struct VfsOperations {
    int (*getattr)(const char *, struct stat *, VfsFile *);
    int (*create)(const char *, mode_t, VfsFile *);
    int (*mkdir)(const char *, mode_t);
    int (*unlink)(const char *);
    int (*rmdir)(const char *);
    int (*rename)(const char *, const char *, unsigned);
    int (*open)(const char *, VfsFile *);
    int (*read)(const char *, char *, size_t, off_t, VfsFile *);
    int (*write)(const char *, const char *, size_t, off_t, VfsFile *);
    int (*truncate)(const char *, off_t, VfsFile *);
    int (*chmod)(const char *, mode_t, VfsFile *);
    int (*utimens)(const char *, const struct timespec *, VfsFile *);
    int (*flush)(const char *, VfsFile *);
    int (*fsync)(const char *, int, VfsFile *);
    int (*fsyncdir)(const char *, int, VfsFile *);
    int (*statfs)(const char *, struct statvfs *);
} operations;
void bind_store(Store *);
int vfs_splice(const char *path, off_t offset, size_t remove, const void *data, size_t len);

int create_at(Node *parent, const char *name, mode_t mode, VfsFile *fi);
int remove_at(Node *, bool directory);
int rename_at(Node *, Node *parent, const char *name, unsigned flags);
