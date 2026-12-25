#include "internal.h"
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>

/* Simulate running out of scratch space on growth. A filesystem that
 * cannot reserve blocks at all should take the heap path from the start. */
#ifdef __APPLE__
bool fail_reserve;
#define fail fail_reserve
#else
static bool fail;
int __real_fallocate64(int, int, off_t, off_t);
int __wrap_fallocate64(int fd, int mode, off_t start, off_t len) {
    if (fail) {
        errno = ENOSPC;
        return -1;
    }
    return __real_fallocate64(fd, mode, start, len);
}

#endif
int main(int argc, char **argv) {
    assert(argc == 2 && git_libgit2_init() >= 0);
    Store db = {.indexing = true};
    assert(!git_repository_init(&db.repo, argv[1], 1));
    OpGraph *g = &db.ops;
    size_t count = 2 * INDEX_BLOCK + 7;
    for (size_t i = 1; i <= count; i++) {
        Event e = {.kind = EDIT, .id = {i, 42}};
        assert(!op_prepare(&db, &e));
        Record r = {.id = e.id, .length = i};
        assert(!op_accept(&db, r, &e));
        event_free(&e);
    }
    int backing = g->backing;
    if (backing) {
        struct stat st;
        assert(!fstat(backing - 1, &st) && !st.st_nlink);
        assert(fcntl(backing - 1, F_GETFD) & FD_CLOEXEC);
    }
    op_cool(g);
    /* Independent first edit arrives below the archived suffix. */
    Event other = {.kind = EDIT, .id = {1, 77}, .causal = true};
    assert(!op_accept(&db, (Record){.id = other.id}, &other));
    op_cool(g);
    assert(op_lookup(g, other.id) == g->items + 1);
    Record relocated = {.id = {7, 42}, .length = 111, .skip = 123};
    assert(!op_relocate(g, &relocated, 1, true));
    op_cool(g);
    assert(op_lookup(g, relocated.id)->skip == 123);
    fail = true;
    assert(!op_reserve(&db, g->capacity + 1));
    assert(!g->backing);
    if (backing)
        assert(fcntl(backing - 1, F_GETFD) == -1 && errno == EBADF);
    assert(g->count == count + 1 && g->ntips == 2);
    for (size_t i = 1; i <= count; i++) {
        Record *r = op_lookup(g, (Id){i, 42});
        assert(r && r->length == (i == 7 ? 111 : i));
        assert(r->prev_clock == i - 1 && r->next_clock == (i == count ? 0 : i + 1));
    }
    op_free(g);
    git_repository_free(db.repo);
    git_libgit2_shutdown();
    printf("ok  %s index, late insertion, relocation, forced heap fallback\n",
           backing ? "mapped" : "heap");
}
