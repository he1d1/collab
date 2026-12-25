#pragma once
#include "internal.h"
#include "live.h"

enum {
    STATUS = 1,
    EXPORT = 2,
    INTEGRATE = 3,
    READ_OPS,
    APPLY_OPS,
    ATTACH,
    STOP,
    BARRIER,
    VIEW,
    READ_FILE,
    SPLICE,
    ACTIVATE,
    HISTORY,
    RESTORE,
    CHECKPOINT,
    COMPACT,
    ACK_COMPACT,
    UNDO,
    BATCH,
    READ_SEED,
    APPLY_SEED,
    FS_RESOURCE
};
typedef struct {
    char magic[4];
    uint32_t op;
    git_oid tip, legacy;
    uint64_t size, offset, remove;
} Request;
typedef struct {
    int32_t error;
    uint32_t heads;
    /* For STATUS, staged identifies the private session and more reports
     * connector liveness. These slots were unused in earlier API 6 replies. */
    git_oid staged, legacy;
    uint64_t events, pending, size;
    uint32_t more, tips;
    git_oid commit, base;
    char branch[256];
    uint32_t mounted, headless, busy, joining;
} Header;
typedef struct {
    Header header;
    git_oid *heads;
    Id *tips;
    uint8_t *bytes; /* STATUS/EXPORT writer vector or READ_OPS packet */
} Export;
void export_free(Export *);
#ifdef __APPLE__
int fs_dispatch(Store *, const void *, size_t, uint8_t **, uint64_t *);
#endif
int call_mount(const char *path, unsigned op, const git_oid *tip, Export *);
int request_mount(const char *, Request, uint8_t *data, Export *);

typedef struct {
    uint64_t offset, remove;
    uint32_t path, bytes;
} BatchSplice;
