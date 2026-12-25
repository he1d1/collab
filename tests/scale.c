/* Create a repeatable large history without timing a million process
 * launches or fsyncs. Only use a newly initialized disposable bare repo. */
#include "project.h"
#include <sys/resource.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int generate(Store *db, size_t count) {
    uint8_t buf[65536];
    int rc = 0;
    for (size_t i = 0; i < count;) {
        size_t first = i, n = 0;
        while (i < count && n < sizeof(buf) - 512) {
            Event e = {.kind = i ? EDIT : CREATE,
                       .id = {i + 1, 42},
                       .target = {1, 42},
                       .time = 1000,
                       .authored = 1000};
            strcpy(e.author, "Bench");
            Range d = {.run = {i, 42}, .length = 1};
            uint8_t ch = 'a' + i % 26;
            if (!i) {
                e.mode = S_IFREG | 0644;
                strcpy(e.name, "note");
            } else {
                e.edit = (Edit){.deleted = &d, .count = i > 1, .data = &ch, .length = 1};
            }
            TRY(op_prepare(db, &e));
            uint8_t *data = NULL;
            size_t len = 0;
            rc = encode(&e, &data, &len);
            Record r = {.id = e.id, .skip = n, .length = len};
            if (!rc && (len > sizeof(buf) - n ||
                        git_odb_hash(&r.fingerprint, data, len, GIT_OBJECT_BLOB)))
                rc = -EIO;
            if (!rc) {
                memcpy(buf + n, data, len);
                n += len;
                rc = op_accept(db, r, &e);
            }
            free(e.parents);
            free(data);
            if (rc)
                goto done;
            i++;
        }
        git_oid blob;
        GIT(git_blob_create_frombuffer(&blob, db->repo, buf, n));
        for (size_t j = first; j < i; j++)
            db->ops.items[j].blob = blob;
    }
    db->count = count;
done:
    return rc;
}

int main(int argc, char **argv) {
    if (argc != 3 || git_libgit2_init() < 0 ||
        git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, 1) < 0)
        return 2;
    size_t n = strtoull(argv[2], NULL, 10);
    Store db = {0};
    Project project;
    int rc = project_open(&project, &db, argv[1], NULL, false);
    if (rc || project.root >= 0 || db.ops.count || n < 3)
        return 2;
    double start = now();
    TRY(generate(&db, n));
    double indexed = now();
    TRY(state_archive(&db, true));
    double compact = now();
    TRY(selective_undo(&db, (Id){n, 42}));
    double undo = now();
    uint8_t byte;
    if (rope_read(&db.state.nodes[1]->content, 0, &byte, 1) != 1 ||
        byte != 'a' + (n - 2) % 26) {
        rc = -EIO;
        goto done;
    }
    TRY(store_close(&db));
    double reopen = now();
    project_free(&project);
    TRY(project_open(&project, &db, argv[1], NULL, false));
    if (db.ops.count != n + 1 || rope_read(&db.state.nodes[1]->content, 0, &byte, 1) != 1 ||
        byte != 'a' + (n - 2) % 26) {
        rc = -EIO;
        goto done;
    }
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
    usage.ru_maxrss /= 1024;
#endif
    printf("{\"operations\":%zu,\"index_s\":%.4f,\"compact_s\":%.4f,\"undo_s\":%.4f,"
           "\"reopen_s\":%.4f,\"peak_kib\":%ld}\n",
           n, indexed - start, compact - indexed, undo - compact, now() - reopen,
           usage.ru_maxrss);
done:
    if (rc)
        fprintf(stderr, "scale: %s\n", strerror(-rc));
    if (db.repo)
        store_close(&db);
    project_free(&project);
    git_libgit2_shutdown();
    return !!rc;
}
