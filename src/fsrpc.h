#pragma once
#include <stdint.h>

/* One same-UID pipe pair per call. Only the local extension and daemon share
 * this layout. No Git control commands or native pointers on these pipes. */
enum { FS_CHUNK = 4 * 1024 * 1024, FS_PAGE = 64, FS_VERSION = 1 };
enum FsOperation {
    FS_STAT = 1,
    FS_LOOKUP,
    FS_LIST,
    FS_CREATE,
    FS_REMOVE,
    FS_RENAME,
    FS_READ,
    FS_WRITE,
    FS_SET,
    FS_SYNC,
    FS_SPACE,
    FS_MOUNT,
    FS_UNMOUNT
};
enum { FS_SIZE = 1, FS_MODE = 2, FS_MTIME = 4 };
typedef struct {
    uint32_t version, op, mode, mask;
    uint64_t ino, parent, target, replaced, offset, length;
    int64_t mtime;
    char name[256], dest[256];
} FsCall;
typedef struct {
    uint64_t ino, parent, size, cookie;
    int64_t mtime;
    uint32_t mode, links;
    char name[256];
} FsEntry;
typedef struct {
    uint64_t block, total, available, freeBlocks, files, freeFiles;
} FsSpace;
typedef struct {
    int32_t error;
    uint32_t bytes;
    uint64_t revision;
} FsResult;
