#include "am.h"
#include "live.h"
#include "project.h"
#include <stdio.h>

static const char usage[] =
    "usage: gitrope init REPO.git\n"
    "       gitrope mount REPO.git MOUNTPOINT\n"
    "       gitrope antimatter REPO.git [PEER.git ...]\n"
    "       gitrope status REPO.git\n"
    "       gitrope op-heads REPO.git\n"
    "       gitrope exchange A.git B.git\n"
    "       gitrope pull DEST.git SOURCE.git\n"
    "       gitrope stream DEST.git SOURCE.git\n"
    "       gitrope sync A.git B.git\n"
    "       gitrope watch A.git B.git [MILLISECONDS]\n"
    "       gitrope merge REPO.git REV [REV ...]\n"
    "       gitrope heads REPO.git\n"
    "       gitrope tree REPO.git\n"
    "       gitrope check REPO.git\n"
    "       gitrope splice REPO.git /PATH OFFSET DELETE_COUNT < bytes\n";

static int number(const char *str, size_t *out) {
    char *end;
    errno = 0;
    unsigned long long v = strtoull(str, &end, 10);
    if (errno || !*str || *end || *str == '-' || v > INT64_MAX)
        return -EINVAL;
    *out = v;
    return 0;
}
static int splice_stdin(char **argv) {
    size_t pos, remove;
    if (number(argv[4], &pos) || number(argv[5], &remove))
        return -EINVAL;
    char *data = malloc(MAX_INSERT + 1);
    if (!data)
        return -ENOMEM;
    size_t n = fread(data, 1, MAX_INSERT + 1, stdin);
    int rc = ferror(stdin) ? -EIO : vfs_splice(argv[3], pos, remove, data, n);
    free(data);
    return rc;
}
static int run(int argc, char **argv) {
    if (argc < 3) {
        fputs(usage, stderr);
        return -EINVAL;
    }
    if (!strcmp(argv[1], "antimatter"))
        return am_command(argc, argv);
    if (argc == 3 && !strcmp(argv[1], "init"))
        return store_init(argv[2]);
    if (!strcmp(argv[1], "op-heads") || !strcmp(argv[1], "exchange") ||
        !strcmp(argv[1], "stream") || !strcmp(argv[1], "status") || !strcmp(argv[1], "pull") ||
        !strcmp(argv[1], "sync") || !strcmp(argv[1], "watch"))
        return live_command(argc, argv);
    Store db;
    int rc = store_open(&db, argv[2]);
    if (rc)
        return rc;
    bind_store(&db);
    if (argc == 4 && !strcmp(argv[1], "mount")) {
        rc = live_mount(&db, argv[3]);
    } else if (argc >= 4 && !strcmp(argv[1], "merge")) {
        for (int i = 3; i < argc && !rc; i++)
            rc = merge(&db, argv[i]);
    } else if (argc == 3 && !strcmp(argv[1], "heads")) {
        for (size_t i = 0; i < db.heads.count; i++)
            puts(git_oid_tostr_s(&db.heads.ids[i]));
    } else if (argc == 3 && !strcmp(argv[1], "tree")) {
        git_oid oid;
        rc = view_tree(&db, &oid);
        if (!rc)
            puts(git_oid_tostr_s(&oid));
    } else if (argc == 3 && !strcmp(argv[1], "check"))
        printf("verified %zu events, %zu head%s, %zu nodes including trash\n", db.count,
               db.heads.count, db.heads.count == 1 ? "" : "s", db.state.count - 1);
    else if (argc == 6 && !strcmp(argv[1], "splice"))
        rc = splice_stdin(argv);
    else {
        fputs(usage, stderr);
        rc = -EINVAL;
    }
    int result = store_close(&db);
    return rc ? rc : result;
}
int main(int argc, char **argv) {
    if (git_libgit2_init() < 0 || git_libgit2_opts(GIT_OPT_ENABLE_FSYNC_GITDIR, 1) < 0)
        return 1;
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    int rc = !strcmp(name, "gitrope") ? run(argc, argv) : project_command(argc, argv);
    if (rc)
        fprintf(stderr, "%s: %s\n", name, strerror(-rc));
    git_libgit2_shutdown();
    return rc != 0;
}
