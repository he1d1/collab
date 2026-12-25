#include "internal.h"
#include "vfs.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

/* These hooks only exist in the test binary. Stop the real writer exactly
 * between publication of main and retirement of the journal. */
#ifdef __APPLE__
#define __real_journal_retire journal_retire
#define __real_fdatasync fsync
#define __real_git_revwalk_new git_revwalk_new
#define __real_view_tree view_tree
#endif
static bool crash_after_publish, fail_sync;
int __real_journal_retire(Store *);
int __wrap_journal_retire(Store *db) {
    if (crash_after_publish)
        raise(SIGKILL);
    return __real_journal_retire(db);
}
int __real_fdatasync(int);
int __wrap_fdatasync(int fd) {
    if (fail_sync) {
        fail_sync = false;
        errno = EIO;
        return -1;
    }
    return __real_fdatasync(fd);
}

/* Count store-level history walks and snapshot builds while the source
 * is warm. Git may perform its own internal ancestry checks. */
static size_t walks, snapshots;
static bool fail_snapshot;
int __real_git_revwalk_new(git_revwalk **, git_repository *);
int __wrap_git_revwalk_new(git_revwalk **out, git_repository *r) {
    walks++;
    return __real_git_revwalk_new(out, r);
}
int __real_view_tree(Store *, git_oid *);
int __wrap_view_tree(Store *db, git_oid *out) {
    snapshots++;
    if (fail_snapshot)
        return -EIO;
    return __real_view_tree(db, out);
}

#define OK(call) assert((call) == 0)
static const char *repo;
static int repo_dir;
static git_oid tip(void) {
    git_repository *r = NULL;
    git_oid oid;
    OK(git_repository_open_bare(&r, repo));
    OK(git_reference_name_to_id(&oid, r, BRANCH));
    git_repository_free(r);
    return oid;
}
static void start(Store *db) {
    OK(store_open(db, repo));
    bind_store(db);
}
static void expect(const char *name, const char *data, size_t len) {
    char buf[256];
    assert(operations.read(name, buf, sizeof(buf), 0, NULL) == (int)len);
    assert(!memcmp(buf, data, len));
}
static size_t journal_size(void) {
    struct stat st;
    OK(fstatat(repo_dir, WAL_FILE, &st, 0));
    return st.st_size;
}
static void expect_tip(git_oid expected) {
    git_oid current = tip();
    assert(git_oid_equal(&current, &expected));
}

enum Fault { AFTER_ACK, AFTER_PUBLISH, FAILED_SYNC };
static void crash_writer(enum Fault fault) {
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        Store db;
        start(&db);
        VfsFile f = {.flags = O_RDWR};
        if (fault == AFTER_ACK) {
            OK(operations.mkdir("/docs", 0755));
            OK(operations.create("/draft", 0644, &f));
            assert(operations.write(NULL, "hello", 5, 0, &f) == 5);
            OK(operations.rename("/draft", "/docs/note", 0));
            assert(operations.write(NULL, "!\0", 2, 5, &f) == 2);
        } else if (fault == AFTER_PUBLISH) {
            OK(operations.open("/docs/note", &f));
            assert(operations.write(NULL, "?", 1, 7, &f) == 1);
            crash_after_publish = true;
            operations.fsync(NULL, 0, &f);
            _exit(42);
        } else {
            OK(operations.mkdir("/ack", 0755));
            fail_sync = true;
            assert(operations.mkdir("/failed", 0755) == -EIO);
            assert(db.failed);
        }
        raise(SIGKILL);
        _exit(43);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(journal_size() > WAL_HEADER);
}

static void recovery(void) {
    git_oid previous = tip();
    crash_writer(AFTER_ACK);
    expect_tip(previous);
    size_t length = journal_size();
    int fd = openat(repo_dir, WAL_FILE, O_RDWR);
    assert(fd >= 0);
    uint8_t *journal = malloc(length);
    assert(journal);
    assert(pread(fd, journal, length, 0) == (ssize_t)length);

    /* A complete bad frame must fail closed without rewriting the log. */
    uint8_t bad = journal[length - 1] ^ 1;
    assert(pwrite(fd, &bad, 1, length - 1) == 1);
    Store db;
    assert(store_open(&db, repo) == -EBADMSG);
    expect_tip(previous);
    assert(journal_size() == length);
    assert(pwrite(fd, journal + length - 1, 1, length - 1) == 1);

    /* A short final payload is the interrupted *next* operation. */
    assert(pwrite(fd, journal + WAL_HEADER, FRAME_HEADER + 2, length) == FRAME_HEADER + 2);
    OK(fdatasync(fd));
    OK(close(fd));
    start(&db);
    assert(db.count == 5 && db.state.last.clock == 5 && !db.wal && !journal_size());
    expect("/docs/note", "hello!\0", 7);
    git_oid recovered = tip();
    assert(!git_oid_equal(&previous, &recovered));
    git_commit *commit = NULL;
    git_tree *tree = NULL;
    git_blob *blob = NULL;
    OK(git_commit_lookup(&commit, db.repo, &recovered));
    OK(git_commit_tree(&tree, commit));
    OK(git_blob_lookup(&blob, db.repo,
                       git_tree_entry_id(git_tree_entry_byname(tree, LOG_NAME))));
    assert(git_blob_rawsize(blob) == length + DELTA_HEADER);
    assert(!memcmp((const char *)git_blob_rawcontent(blob) + DELTA_HEADER, journal, length));
    free(journal);
    git_blob_free(blob);
    git_tree_free(tree);
    git_commit_free(commit);
    OK(store_close(&db));
    start(&db);
    expect_tip(recovered);
    OK(store_close(&db));

    crash_writer(AFTER_PUBLISH);
    git_oid published = tip();
    assert(!git_oid_equal(&published, &recovered));
    start(&db);
    expect_tip(published);
    assert(db.count == 6 && !journal_size());
    expect("/docs/note", "hello!\0?", 8);
    OK(store_close(&db));

    crash_writer(FAILED_SYNC);
    start(&db);
    struct stat st;
    OK(operations.getattr("/ack", &st, NULL));
    assert(operations.getattr("/failed", &st, NULL) == -ENOENT);
    assert(db.count == 7 && !journal_size());
    OK(store_close(&db));
    puts("ok  SIGKILL before and after publication, checksum, torn tail and sync failure");
}

static void barriers(void) {
    Store db;
    start(&db);
    VfsFile f = {.flags = O_RDWR};
    git_oid previous = tip();
    OK(operations.create("/batch", 0644, &f));
    for (int i = 1; i < BATCH_EVENTS; i++)
        assert(operations.write(NULL, "x", 1, i - 1, &f) == 1);
    expect_tip(previous);
    assert(db.wal && db.wal->count == BATCH_EVENTS);
    assert(operations.write(NULL, "z", 1, BATCH_EVENTS - 1, &f) == 1);
    assert(db.wal->count == 1);
    git_oid first = tip();
    assert(!git_oid_equal(&first, &previous));
    Store other;
    assert(store_open(&other, repo) == -EBUSY);
    OK(operations.fsync(NULL, 1, &f));
    assert(!journal_size());
    git_oid second = tip();
    assert(!git_oid_equal(&first, &second));
    OK(operations.flush(NULL, &f));
    OK(operations.fsync(NULL, 0, &f));
    expect_tip(second);

    OK(operations.mkdir("/directory", 0755));
    OK(operations.fsyncdir("/", 0, NULL));
    git_oid dir = tip();
    assert(!git_oid_equal(&dir, &second));

    /* A ref lock prevents publication. Keep the whole durable batch and
     * surface the error, then allow an idempotent retry. */
    int lock = openat(repo_dir, "refs/heads/main.lock", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(lock >= 0);
    assert(operations.write(NULL, "y", 1, 0, &f) == 1);
    assert(operations.fsync(NULL, 0, &f) < 0);
    assert(journal_size() > WAL_HEADER);
    expect_tip(dir);
    OK(close(lock));
    OK(unlinkat(repo_dir, "refs/heads/main.lock", 0));
    VfsFile no_flags = {0};
    OK(operations.flush(NULL, &no_flags));
    assert(!journal_size());
    OK(store_close(&db));
    start(&db);
    char expected[BATCH_EVENTS];
    memset(expected, 'x', sizeof(expected));
    expected[0] = 'y';
    expected[BATCH_EVENTS - 1] = 'z';
    expect("/batch", expected, sizeof(expected));
    OK(operations.truncate("/batch", BATCH_BYTES + 128, NULL));
    assert(db.wal && db.wal->length >= BATCH_BYTES);
    previous = tip();
    OK(operations.truncate("/batch", 3, NULL));
    git_oid padded = tip();
    assert(!git_oid_equal(&previous, &padded));
    assert(db.wal->count == 1);
    /* Integrating an already known tip must first publish pending work.
     * Use an aliased pointer to check the lifetime of the old frontier. */
    OK(integrate(&db, db.heads.ids));
    assert(!db.wal && db.heads.count == 1);
    OK(store_close(&db));
    start(&db);
    expect("/batch", "yxx", 3);
    OK(store_close(&db));
    puts("ok  bounded commits, file and directory barriers, concurrent open and retry");
}
static void warm_export(void) {
    Store db;
    start(&db);
    for (size_t i = 0; i < 32; i++) {
        OK(vfs_splice("/batch", 0, 1, &i, 1));
        OK(store_checkpoint(&db));
    }
    git_oid base = tip(), staged, retry;
    size_t committed = db.count;
    OK(vfs_splice("/batch", 0, 1, "A", 1));
    walks = snapshots = 0;
    fail_snapshot = true;
    assert(stage_pending(&db, &staged) == -EIO);
    assert(!db.wal->staged.index && !db.failed);
    expect_tip(base);
    fail_snapshot = false;

    /* No peer could have observed the failed attempt. A second edit
     * can join the same journal before the first successful export. */
    OK(vfs_splice("/batch", 1, 1, "B", 1));
    assert(db.wal->count == 2);
    size_t length = journal_size();
    snapshots = 0;
    OK(stage_pending(&db, &staged));
    assert(!git_oid_equal(&base, &staged));
    assert(snapshots == 1 && !walks);
    expect_tip(base);
    assert(db.count == committed && journal_size() == length);
    git_commit *c = NULL;
    OK(git_commit_lookup(&c, db.repo, &staged));
    assert(git_commit_parentcount(c) == 1 && git_oid_equal(git_commit_parent_id(c, 0), &base));
    git_commit_free(c);

    /* A blocked ref update cannot discard, rebuild or extend a sealed batch. */
    int lock = openat(repo_dir, "refs/heads/main.lock", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(lock >= 0);
    assert(vfs_splice("/batch", 2, 1, "C", 1) < 0);
    expect_tip(base);
    expect("/batch", "ABx", 3);
    assert(db.count == committed && journal_size() == length);
    OK(stage_pending(&db, &retry));
    assert(git_oid_equal(&retry, &staged));
    OK(close(lock));
    OK(unlinkat(repo_dir, "refs/heads/main.lock", 0));
    OK(store_checkpoint(&db));
    expect_tip(staged);
    assert(db.count == committed + 2 && !db.wal && !journal_size());
    assert(snapshots == 1 && !walks);
    OK(store_close(&db));
    start(&db);
    expect("/batch", "ABx", 3);
    assert(db.count == committed + 2);
    OK(store_close(&db));
    puts("ok  warm export and publication retry, one snapshot and zero history walks");
}

int main(int argc, char **argv) {
    assert(argc == 2);
    repo = argv[1];
    assert(git_libgit2_init() > 0);
    OK(git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, 1));
    OK(store_init(repo));
    repo_dir = open(repo, O_DIRECTORY | O_RDONLY);
    assert(repo_dir >= 0);
    recovery();
    barriers();
    warm_export();
    OK(close(repo_dir));
    git_libgit2_shutdown();
    return 0;
}
