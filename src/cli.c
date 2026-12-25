#include "am.h"
#include "background.h"
#include "control.h"
#include "project.h"
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <unistd.h>

static const char help[] =
    "Collab for Git®\n\n"
    "usage: git collab [daemon [REPO] [--peer REPO]... [--join REV|empty] [--untracked]]\n"
    "       git collab start [--yes] | git collab join LINK|- [--yes]\n"
    "       git collab [--foreground] [start|join LINK|-] [--yes]\n"
    "       git collab menu|doctor|invite|pause|resume|approve REQUEST|decline REQUEST\n"
    "       git collab init [DIR]\n"
    "       git collab status|op-heads|barrier|view|stop|id [REPO]\n"
    "       git collab undo OP | git collab undo --author NAME|REPLICA\n"
    "       git collab batch [--if-tree TREE] /PATH OFFSET REMOVE FILE [...]\n"
    "       git collab checkpoint|compact [REPO]\n"
    "       git collab git SUBCOMMAND [ARG ...]\n"
    "       git collab with-checkout -- COMMAND [ARG ...]\n"
    "       git collab log [--author NAME|REPLICA] [--limit N] [--before AGE]\n"
    "       git collab travel (OP|REV|snapshot:TREE|--before AGE|--live|--undo) [--cat /PATH]\n"
    "       git collab restore (OP|REV|snapshot:TREE|--before AGE|--undo) [--if-tree TREE]\n"
    "       git collab mount MOUNTPOINT\n"
#ifdef __APPLE__
    "       git collab fskit [MOUNTPOINT]\n"
#endif
    "       git collab read /PATH\n"
    "       git collab splice /PATH OFFSET|end REMOVE [EXPECTED_TREE] < bytes\n"
    "       git collab connect PUBLIC_KEY [WSS_URL [stun:HOST:PORT]]\n";

static int discover(const char *path, char **dir) {
    git_repository *repo = NULL;
    int rc = 0;
    GIT(git_repository_open_ext(&repo, path, 0, NULL));
    *dir = strdup(git_repository_path(repo));
    if (!*dir)
        rc = -ENOMEM;
done:
    git_repository_free(repo);
    return rc;
}

static int daemon_main(int argc, char **argv, bool worker) {
    const char *repo = ".", *base = NULL;
    bool untracked = false;
    char *peers[AM_LINKS + 4] = {"git-collab", "agent", NULL};
    size_t count = 3;
    Project project = {.root = -1, .lock = -1, .dir = -1};
    Store db = {0};
    int rc = 0;
    pid_t connector = -1;
    bool join = argc > 1 && !strcmp(argv[1], "join");
    bool invite = argc == 1 || join || !strcmp(argv[1], "start");
    bool yes = argc > 2 && !strcmp(argv[argc - 1], "--yes");
    if (invite && argc > 1 && argc != 2 + join + yes)
        return -EINVAL;
    for (int i = 2; !invite && i < argc; i++) {
        if (!strcmp(argv[i], "--peer") && i + 1 < argc && count < 3 + AM_LINKS) {
            TRY(discover(argv[++i], &peers[count]));
            count++;
        } else if (!strcmp(argv[i], "--untracked"))
            untracked = true;
        else if (!strcmp(argv[i], "--join") && i + 1 < argc)
            base = argv[++i];
        else if (i == 2 && argv[i][0] != '-')
            repo = argv[i];
        else {
            rc = -EINVAL;
            goto done;
        }
    }
    TRY(discover(repo, &peers[2]));
    if (worker) {
        TRY(bg_start(peers[2]));
        TRY(bg_put(background, "repo", peers[2]));
    }
    if (invite) {
        rc = session_open(&project, &db, peers[2], join ? argv[2] : NULL, yes, argc == 1,
                          &connector);
        if (rc < 0)
            goto done;
    }
    if (!invite || rc == 1)
        TRY(project_open(&project, &db, peers[2], base, untracked));
    project.agent = peers;
    const char *target;
    git_config *cfg = NULL;
    git_config_iterator *it = NULL;
    GIT(git_repository_config_snapshot(&cfg, project.git));
    int status = !git_oid_is_zero(&project.private_key)
                     ? GIT_ENOTFOUND
                     : git_config_multivar_iterator_new(&it, cfg, "collab.peer", NULL);
    if (!status) {
        git_config_entry *entry;
        while ((status = git_config_next(&entry, it)) == 0) {
            target = entry->value;
            if (!target || target[0] != '/' || count == AM_LINKS + 3) {
                rc = -EINVAL;
                break;
            }
            rc = discover(target, &peers[count]);
            if (rc)
                break;
            count++;
        }
        if (!rc && status != GIT_ITEROVER)
            rc = -EIO;
    } else if (status != GIT_ENOTFOUND)
        rc = -EIO;
    git_config_iterator_free(it);
    git_config_free(cfg);
    if (rc)
        goto done;
    fprintf(stderr, "git-collab: %s on %s, base %s\n",
            project.root < 0 ? "headless" : "working tree", project.branch,
            git_oid_tostr_s(&project.base));
    project.connector = connector;
    if (worker) {
        project.started = bg_ready;
        TRY(bg_put(background, "branch", project.branch));
        TRY(bg_put(background, "state", connector > 0 ? "running" : "local"));
    }
    rc = live_loop(&db, NULL);
    connector = project.connector;
    if (rc == -ESTALE)
        fprintf(stderr, "Branch changed or state became stale. Start a fresh daemon on the "
                        "target branch.\n");
done:
    session_close(connector);
    for (size_t i = 2; i < count; i++)
        free(peers[i]);
    if (db.repo) {
        int e = store_close(&db);
        if (!rc)
            rc = e;
    }
    project_free(&project);
    if (worker)
        bg_finish(rc);
    return rc;
}
static int rtc_command(const char *cmd, char *dir, int argc, char **argv) {
    char path[PATH_MAX];
#ifdef __APPLE__
    ssize_t n = executable_path(path, sizeof(path) - 5);
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 5);
#endif
    if (n < 0 || n >= (ssize_t)sizeof(path) - 5)
        return -ENAMETOOLONG;
    strcpy(path + n, "-rtc");
    bool id = !strcmp(cmd, "id");
    git_repository *git = NULL;
    git_config *cfg = NULL;
    const char *url = NULL, *stun = NULL;
    int rc = 0;
    if (!id) {
        if (argc >= 4) {
            url = argv[3];
            if (argc == 5)
                stun = argv[4];
        } else {
            GIT(git_repository_open(&git, dir));
            GIT(git_repository_config_snapshot(&cfg, git));
            GIT(git_config_get_string(&url, cfg, "collab.signaling"));
            int r = git_config_get_string(&stun, cfg, "collab.stun");
            if (r != GIT_ENOTFOUND && r < 0) {
                rc = -EINVAL;
                goto done;
            }
        }
    }
    char *args[] = {path,        (char *)cmd,  dir, id ? NULL : argv[2],
                    (char *)url, (char *)stun, NULL};
    execv(path, args);
    rc = -errno;
    fprintf(stderr, "Install the optional connector with make rtc-deps && make rtc\n");
done:
    git_config_free(cfg);
    git_repository_free(git);
    return rc;
}
static void show_session(const char *dir, const Header *h) {
    char path[PATH_MAX];
    const char *id = git_oid_tostr_s(&h->staged);
    printf("session=%s connector=%s ", id, h->more ? "running" : "stopped");
    Participants s;
    int n = snprintf(path, sizeof(path), "%scollab/%s.git/participants", dir, id);
    int fd = n > 0 && (size_t)n < sizeof(path)
                 ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)
                 : -1;
    bool ok = fd >= 0 && read(fd, &s, sizeof(s)) == sizeof(s) && s.count <= AM_LINKS;
    if (fd >= 0)
        close(fd);
    if (!ok) {
        puts("sync=unknown");
        return;
    }
    bool caught = s.acked && s.events == h->events + h->pending;
    printf("self=%016" PRIx64 " links=%u sync=%s peers=", s.self, s.count,
           !s.count ? "offline"
           : caught ? "acked"
                    : "syncing");
    for (unsigned i = 0; i < s.count; i++)
        printf("%s%016" PRIx64, i ? "," : "", s.peers[i]);
    putchar('\n');
}

static int simple(unsigned op, const char *dir) {
    Export x;
    int rc = call_mount(dir, op, NULL, &x);
    if (rc)
        return rc;
    Header *h = &x.header;
    if (op == CHECKPOINT || op == COMPACT)
        printf("cached=%" PRIu64 " moves_released=%" PRIu64 "\n", h->events, h->pending);
    if (op == VIEW)
        puts(git_oid_tostr_s(&h->staged));
    if (op == STATUS) {
        printf("api=6 branch=%s mode=%s mounted=%u busy=%u joining=%u\n", h->branch,
               h->headless ? "headless" : "worktree", h->mounted, h->busy, h->joining);
        printf("head=%s\n", git_oid_tostr_s(&h->commit));
        printf("base=%s\n", git_oid_tostr_s(&h->base));
        printf("operations=%" PRIu64 " pending=%" PRIu64 " tips=%u\n", h->events + h->pending,
               h->pending, h->tips);
        if (!git_oid_is_zero(&h->staged))
            show_session(dir, h);
    }
    export_free(&x);
    return 0;
}
static int number(const char *s, uint64_t *n) {
    char *end;
    errno = 0;
    *n = strtoull(s, &end, 10);
    return *s < '0' || *s > '9' || *end || errno || *n > INT64_MAX ? -EINVAL : 0;
}
static int client(int argc, char **argv, const char *dir) {
    const char *cmd = argv[1];
    Request req = {0};
    Export out = {0};
    uint8_t *data = NULL;
    int rc = 0;
#ifdef __APPLE__
    if (!strcmp(cmd, "fskit") && (argc == 3 || argc == 2)) {
        char point[PATH_MAX], cwd[PATH_MAX];
        if (argc == 3) {
            if (!realpath(argv[2], point) || !getcwd(cwd, sizeof(cwd)))
                return -errno;
            size_t n = strlen(point);
            if (n <= 1 || (!strncmp(cwd, point, n) && (!cwd[n] || cwd[n] == '/')) ||
                (!strncmp(point, dir, strlen(dir))) ||
                (!strncmp(dir, point, n) && dir[n] == '/'))
                return -EINVAL;
            git_repository *repo = NULL;
            if (git_repository_open(&repo, dir))
                return -EIO;
            const char *tree = git_repository_workdir(repo);
            bool overlap = tree && (!strncmp(point, tree, strlen(tree)) ||
                                    (!strncmp(tree, point, n) && tree[n] == '/'));
            git_repository_free(repo);
            if (overlap)
                return -EINVAL;
            DIR *folder = opendir(point);
            if (!folder)
                return -errno;
            errno = 0;
            struct dirent *entry;
            while ((entry = readdir(folder)))
                if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                    break;
            int err = entry ? ENOTEMPTY : errno;
            closedir(folder);
            if (err)
                return -err;
        }
        TRY(call_mount(dir, FS_RESOURCE, NULL, &out));
        if (argc == 2)
            puts(out.header.branch);
        else {
            execl("/sbin/mount", "mount", "-F", "-t", "gitcollab", "-o", "nosuid,nodev",
                  out.header.branch, point, (char *)NULL);
            rc = -errno;
        }
        goto done;
    }
#endif
    if (argc == 3 && !strcmp(cmd, "mount")) {
        req.op = ATTACH;
        data = (uint8_t *)realpath(argv[2], NULL);
        if (!data)
            return -errno;
        req.size = strlen((char *)data) + 1;
    } else if (argc == 3 && !strcmp(cmd, "read")) {
        req.op = READ_FILE;
        data = (uint8_t *)strdup(argv[2]);
        if (!data)
            return -ENOMEM;
        req.size = strlen(argv[2]) + 1;
    } else if ((argc == 5 || argc == 6) && !strcmp(cmd, "splice")) {
        req.op = SPLICE;
        if (!strcmp(argv[3], "end"))
            req.offset = UINT64_MAX;
        else
            TRY(number(argv[3], &req.offset));
        TRY(number(argv[4], &req.remove));
        if (argc == 6 && (strlen(argv[5]) != 40 || git_oid_fromstr(&req.tip, argv[5]) ||
                          git_oid_is_zero(&req.tip)))
            return -EINVAL;
        size_t n = strlen(argv[2]) + 1;
        if (n > 4096)
            return -ENAMETOOLONG;
        data = malloc(n + MAX_INSERT + 1);
        if (!data)
            return -ENOMEM;
        memcpy(data, argv[2], n);
        req.size = n + fread(data + n, 1, MAX_INSERT + 1, stdin);
        if (ferror(stdin) || req.size > n + MAX_INSERT) {
            rc = -EFBIG;
            goto done;
        }
    } else {
        fputs(help, stderr);
        return -EINVAL;
    }
    TRY(request_mount(dir, req, data, &out));
    if (req.op == READ_FILE && out.header.size &&
        fwrite(out.bytes, 1, out.header.size, stdout) != out.header.size)
        rc = -EIO;
done:
    free(data);
    export_free(&out);
    return rc;
}
static int batch_command(int argc, char **argv, const char *dir) {
    Request req = {.op = BATCH};
    Export x = {0};
    int i = 2, rc = 0;
    if (i < argc && !strcmp(argv[i], "--if-tree")) {
        if (++i >= argc || strlen(argv[i]) != 40 || git_oid_fromstr(&req.tip, argv[i++]) ||
            git_oid_is_zero(&req.tip))
            return -EINVAL;
    } else {
        TRY(call_mount(dir, VIEW, NULL, &x));
        req.tip = x.header.staged;
        export_free(&x);
    }
    if (i == argc || (argc - i) % 4)
        return -EINVAL;
    char *data = NULL;
    size_t n = 0;
    FILE *out = open_memstream(&data, &n);
    if (!out)
        return -errno;
    for (; i < argc; i += 4) {
        const char *name = argv[i];
        BatchSplice s = {.path = strlen(name) + 1};
        if (name[0] != '/' || s.path > 4096 || number(argv[i + 1], &s.offset) ||
            number(argv[i + 2], &s.remove)) {
            rc = -EINVAL;
            break;
        }
        FILE *file = fopen(argv[i + 3], "rb");
        if (!file) {
            rc = -errno;
            break;
        }
        struct stat st;
        if (fstat(fileno(file), &st) || !S_ISREG(st.st_mode) || st.st_size > MAX_INSERT ||
            ftell(out) + sizeof(s) + s.path + st.st_size > TX_LIMIT)
            rc = -EFBIG;
        else {
            s.bytes = st.st_size;
            if (!fwrite(&s, sizeof(s), 1, out) || !fwrite(name, s.path, 1, out))
                rc = -EIO;
            uint8_t buf[65536];
            for (size_t left = s.bytes; !rc && left;) {
                size_t k = left < sizeof(buf) ? left : sizeof(buf);
                if (!fread(buf, k, 1, file) || !fwrite(buf, k, 1, out))
                    rc = -EIO;
                left -= k;
            }
        }
        fclose(file);
        if (rc)
            break;
    }
    if (fclose(out))
        rc = -EIO;
    req.size = n;
    if (!rc)
        rc = request_mount(dir, req, (uint8_t *)data, &x);
    free(data);
done:
    export_free(&x);
    return rc;
}

static int undo_command(int argc, char **argv, const char *dir) {
    Request req = {.op = UNDO};
    uint8_t *author = NULL;
    if (argc == 4 && !strcmp(argv[2], "--author") && *argv[3]) {
        req.size = strlen(argv[3]) + 1;
        if (req.size > 128)
            return -EINVAL;
        author = (uint8_t *)argv[3];
    } else if (argc == 3 && strlen(argv[2]) == 32 &&
               strspn(argv[2], "0123456789abcdefABCDEF") == 32) {
        char first[17] = {0};
        memcpy(first, argv[2], 16);
        req.offset = strtoull(first, NULL, 16);
        req.remove = strtoull(argv[2] + 16, NULL, 16);
    } else
        return -EINVAL;
    Export x = {0};
    int rc = request_mount(dir, req, author, &x);
    if (!rc)
        printf("undone=%016" PRIx64 "%016" PRIx64 "\n", x.header.events, x.header.pending);
    export_free(&x);
    return rc;
}

/* A barrier followed by a checkout lock sees either that generation
 * or a newer complete one. Refuse the interval between a crash and recovery.
 * Inherit the lock through exec so signal and exit status pass through. */
static int with_checkout(const char *dir, int argc, char **argv) {
    bool write = !strcmp(argv[1], "git");
    if (write ? (argc < 3 || argv[2][0] == '-') : (argc < 4 || strcmp(argv[2], "--")))
        return -EINVAL;
    git_repository *repo = NULL;
    int fd = -1, rc = 0;
    Export x = {0};
    GIT(git_repository_open(&repo, dir));
    const char *work = git_repository_workdir(repo);
    if (!work) {
        rc = -ENOTSUP;
        goto done;
    }
    TRY(call_mount(dir, BARRIER, NULL, &x));
    if (!x.header.branch[0] || x.header.joining) {
        rc = -EAGAIN;
        goto done;
    }
    fd = open(work, O_DIRECTORY | O_RDONLY);
    if (fd < 0 || flock(fd, write ? LOCK_EX : LOCK_SH)) {
        rc = -errno;
        goto done;
    }
    git_oid key;
    int dirfd = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dirfd < 0) {
        rc = -errno;
        goto done;
    }
    rc = project_selected(dirfd, x.header.branch, &key, NULL);
    close(dirfd);
    if (rc)
        goto done;
    char *path = NULL;
    if (asprintf(&path, "%scollab/%s.git/projection.pending", dir, git_oid_tostr_s(&key)) < 0) {
        rc = -ENOMEM;
        goto done;
    }
    if (!access(path, F_OK) || errno != ENOENT)
        rc = -EAGAIN;
    free(path);
    if (!rc) {
        /* argv[1] is already "git". No shell interpolation. */
        char **args = argv + (write ? 1 : 3);
        execvp(args[0], args);
        rc = -errno;
    }
done:
    if (fd >= 0)
        close(fd);
    git_repository_free(repo);
    export_free(&x);
    return rc;
}

int project_command(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "menu"))
        return bg_menu();
    bool worker = argc > 1 && !strcmp(argv[1], "--worker");
    bool foreground = argc > 1 && !strcmp(argv[1], "--foreground");
    if (worker || foreground) {
        argc--;
        argv++;
    }
    if (argc == 1 || !strcmp(argv[1], "daemon") || !strcmp(argv[1], "start") ||
        !strcmp(argv[1], "join"))
        return worker || foreground || (argc > 1 && !strcmp(argv[1], "daemon"))
                   ? daemon_main(argc, argv, worker) : bg_launch(argc, argv);
    if (worker || foreground)
        return -EINVAL;
    if (!strcmp(argv[1], "agent") && argc >= 3)
        return am_command(argc, argv);
    const char *cmd = argv[1];
    if (!strcmp(cmd, "--help") || !strcmp(cmd, "help")) {
        fputs(help, stdout);
        return 0;
    }
    if (!strcmp(cmd, "init") && argc <= 3) {
        git_repository *git = NULL;
        int rc = git_repository_init(&git, argc == 3 ? argv[2] : ".", 0);
        git_repository_free(git);
        return rc < 0 ? -EIO : 0;
    }
    bool history = !strcmp(cmd, "log") || !strcmp(cmd, "travel") || !strcmp(cmd, "restore");
    bool guarded = !strcmp(cmd, "with-checkout") || !strcmp(cmd, "git");
    bool answer = !strcmp(cmd, "approve") || !strcmp(cmd, "decline");
    if (answer && argc != 3)
        return -EINVAL;
    bool positional = answer || history || guarded || !strcmp(cmd, "batch") || !strcmp(cmd, "undo") ||
                      !strcmp(cmd, "mount") || !strcmp(cmd, "fskit") || !strcmp(cmd, "read") ||
                      !strcmp(cmd, "splice") || !strcmp(cmd, "connect");
    if (!positional && argc > 3)
        return -EINVAL;
    char *dir = NULL;
    int rc = discover(!positional && argc == 3 ? argv[2] : ".", &dir);
    if (rc)
        return rc;
    if (answer || !strcmp(cmd, "invite") || !strcmp(cmd, "pause") || !strcmp(cmd, "resume"))
        rc = bg_command(dir, cmd, answer ? argv[2] : NULL);
    else if (!strcmp(cmd, "doctor")) {
        git_repository *repo = NULL;
        git_config *cfg = NULL;
        const char *url = NULL;
        bool signal = !git_repository_open(&repo, dir) &&
                      !git_repository_config_snapshot(&cfg, repo) &&
                      !git_config_get_string(&url, cfg, "collab.signaling") && *url;
        printf("Repository %s\nSignaling %s\nTURN %s\n", dir,
               signal ? "configured" : "unset (local mode)", getenv("COLLAB_TURN_FILE") ? "configured" : "unset");
        git_config_free(cfg);
        git_repository_free(repo);
        if (simple(STATUS, dir))
            puts("No active checkout daemon");
        bg_command(dir, "status", NULL);
    } else if (guarded)
        rc = with_checkout(dir, argc, argv);
    else if (!strcmp(cmd, "batch"))
        rc = batch_command(argc, argv, dir);
    else if (!strcmp(cmd, "undo"))
        rc = undo_command(argc, argv, dir);
    else if (history)
        rc = history_command(argc, argv, dir);
    else if (!strcmp(cmd, "id") || (!strcmp(cmd, "connect") && (argc >= 3 && argc <= 5)))
        rc = rtc_command(cmd, dir, argc, argv);
    else if (!strcmp(cmd, "op-heads")) {
        char *args[] = {argv[0], argv[1], dir, NULL};
        rc = live_command(3, args);
    } else if (!strcmp(cmd, "status")) {
        rc = simple(STATUS, dir);
        if (!bg_command(dir, cmd, NULL))
            rc = 0;
    } else if (!strcmp(cmd, "view"))
        rc = simple(VIEW, dir);
    else if (!strcmp(cmd, "checkpoint") || !strcmp(cmd, "compact"))
        rc = simple(!strcmp(cmd, "compact") ? COMPACT : CHECKPOINT, dir);
    else if (!strcmp(cmd, "barrier"))
        rc = simple(BARRIER, dir);
    else if (!strcmp(cmd, "stop")) {
        rc = simple(STOP, dir);
        if ((rc == -ENOENT || rc == -ECONNREFUSED) && !bg_command(dir, cmd, NULL))
            rc = 0;
    }
    else
        rc = client(argc, argv, dir);
    free(dir);
    return rc;
}
