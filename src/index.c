#include "internal.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

/* The sorted record table supports both appends and late arrivals. An
 * unlinked file gives each opener its own writable view, even for history
 * readers and the archive worker. Never map a path that another process
 * could truncate, and reserve the blocks before the first store. */
static int scratch(git_repository *repo) {
    if (!repo)
        return -1;
    const char *path = git_repository_path(repo);
    int fd;
#ifdef O_TMPFILE
    fd = open(path, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0)
        return fd;
#endif
    char *name;
    if (asprintf(&name, "%sindex-XXXXXX", path) < 0)
        return -1;
    fd = mkostemp(name, O_CLOEXEC);
    if (fd >= 0 && unlink(name)) {
        close(fd);
        fd = -1;
    }
    free(name);
    return fd;
}

void op_release(OpGraph *g) {
    if (g->backing) {
        munmap(g->items, g->capacity * sizeof(Record));
        close(g->backing - 1);
    } else
        free(g->items);
}

/* Clean and dirty MAP_SHARED pages can be reclaimed without losing
 * modifications. No operation relies on the advice being honored. */
void op_cool(OpGraph *g) {
    if (g->backing)
        madvise(g->items, g->count * sizeof(Record), MADV_DONTNEED);
}

void op_drop_block(OpGraph *g, size_t first) {
    if (g->backing && first < g->capacity)
        madvise(g->items + first, INDEX_BLOCK * sizeof(Record), MADV_DONTNEED);
}

int op_reserve(Store *db, size_t need) {
    OpGraph *g = &db->ops;
    if (need <= g->capacity)
        return 0;
    if (need > PTRDIFF_MAX / sizeof(Record) - INDEX_BLOCK)
        return -EFBIG;
    size_t n = (need + INDEX_BLOCK - 1) / INDEX_BLOCK * INDEX_BLOCK;
    size_t bytes = n * sizeof(Record);
    if (need >= INDEX_BLOCK && !g->heap_only) {
        int fd = g->backing ? g->backing - 1 : scratch(db->repo);
        size_t old = g->backing ? g->capacity * sizeof(Record) : 0;
#ifdef __APPLE__
        fstore_t reserve = {.fst_flags = F_ALLOCATEALL, .fst_posmode = F_PEOFPOSMODE,
                            .fst_length = bytes - old};
#ifdef TEST_RESERVE
        extern bool fail_reserve;
        if (fail_reserve)
            reserve.fst_length = -1;
#endif
        if (fd >= 0 && !fcntl(fd, F_PREALLOCATE, &reserve) && !ftruncate(fd, bytes)) {
            void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p != MAP_FAILED && old)
                munmap(g->items, old);
#else
        if (fd >= 0 && !fallocate(fd, 0, old, bytes - old)) {
            void *p = old ? mremap(g->items, old, bytes, MREMAP_MAYMOVE)
                          : mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
#endif
            if (p != MAP_FAILED) {
                if (!old) {
                    if (g->count)
                        memcpy(p, g->items, g->count * sizeof(Record));
                    free(g->items);
                }
                g->items = p;
                g->capacity = n;
                g->backing = fd + 1;
                return 0;
            }
        }
        if (!old && fd >= 0)
            close(fd);
        g->heap_only = true;
    }
    /* Read-only repositories, unsupported filesystems, or tight disk
     * quotas still work using the original allocation policy. */
    n = g->capacity ? g->capacity : 8;
    if (n <= PTRDIFF_MAX / sizeof(Record) / 2 && n < need)
        n *= 2;
    if (n < need)
        n = need;
    if (need < INDEX_BLOCK && n >= INDEX_BLOCK)
        n = INDEX_BLOCK - 1;
    Record *p = reallocarray(g->backing ? NULL : g->items, n, sizeof(Record));
    if (!p)
        return -ENOMEM;
    if (g->backing) {
        memcpy(p, g->items, g->count * sizeof(Record));
        op_release(g);
        g->backing = 0;
    }
    g->items = p;
    g->capacity = n;
    return 0;
}
