#include "control.h"
#include <poll.h>
#include <signal.h>
#ifndef __APPLE__
#include <sys/signalfd.h>
#endif
#include <unistd.h>

static int deliver(const char *dest, const char *source, const Export *x) {
    git_repository *dst = NULL, *src = NULL;
    Export reply = {0};
    int rc = 0;
    GIT(git_repository_open_bare(&src, source));
    GIT(git_repository_open_bare(&dst, dest));
    /* A sealed tip already parents every published head in this capture. */
    const git_oid *tips = x->header.pending ? &x->header.staged : x->heads;
    size_t count = x->header.pending ? 1 : x->header.heads;
    TRY(copy_objects(dst, src, tips, count));
    for (size_t i = 0; i < count; i++)
        TRY(call_mount(dest, INTEGRATE, &tips[i], &reply));
done:
    git_repository_free(src);
    git_repository_free(dst);
    return rc;
}

static bool same_ops(const Export *a, const Export *b) {
    return git_oid_equal(&a->header.legacy, &b->header.legacy) &&
           a->header.size == b->header.size &&
           (!a->header.size || !memcmp(a->bytes, b->bytes, a->header.size));
}
static bool same_git(const Export *a, const Export *b) {
    return a->header.heads == b->header.heads &&
           !memcmp(a->heads, b->heads, a->header.heads * sizeof(git_oid));
}
static bool same(const Export *a, const Export *b) {
    return a->header.pending == b->header.pending && same_ops(a, b) && same_git(a, b);
}

/* The source looks up the receiver's per-writer positions across both
 * committed and pending records. No Git repository access in the driver. */
static int stream(const char *dest, const char *source, const Export *dst) {
    Export refresh = {0}, delta = {0}, reply;
    int rc = 0;
    for (;;) {
        Request req = {.op = READ_OPS, .legacy = dst->header.legacy, .size = dst->header.size};
        TRY(request_mount(source, req, dst->bytes, &delta));
        req.op = APPLY_OPS;
        req.size = delta.header.size;
        TRY(request_mount(dest, req, delta.bytes, &reply));
        if (!delta.header.more)
            break;
        export_free(&delta);
        export_free(&refresh);
        TRY(call_mount(dest, STATUS, NULL, &refresh));
        dst = &refresh;
    }
done:
    export_free(&refresh);
    export_free(&delta);
    return rc;
}

enum Direction { PULL, SYNC, STREAM, EXCHANGE };
static int exchange(const char *a, const char *b, enum Direction mode, Export previous[2]) {
    bool both = mode == SYNC;
    Export x[2] = {0};
    int rc = 0;
    TRY(call_mount(a, STATUS, NULL, &x[0]));
    TRY(call_mount(b, STATUS, NULL, &x[1]));
    if (previous && same(&previous[0], &x[0]) && same(&previous[1], &x[1]))
        goto done;
    bool equal = same_ops(&x[0], &x[1]);
    if (mode == STREAM || mode == EXCHANGE || previous) {
        if (equal) {
            /* Synchronize archived Git heads on an idle pair. Leave
             * pending work open even when checkpoint boundaries differ. */
            if (!previous || x[0].header.pending || x[1].header.pending ||
                same_git(&x[0], &x[1]))
                goto remember;
        } else {
            rc = stream(a, b, &x[0]);
            if (!rc && mode != STREAM)
                rc = stream(b, a, &x[1]);
            if (!rc)
                goto remember;
            if (!previous || (rc != -ESTALE && rc != -EFBIG))
                goto done;
            /* Only a different legacy baseline or oversize frame needs
             * the archival transfer path. Never mask conflicting IDs. */
            rc = 0;
        }
    }
    if (!x[0].header.pending && !x[1].header.pending && same_git(&x[0], &x[1]))
        goto remember;
    /* Capture both batches before integrating either. A concurrent new
     * write changes the observed token and triggers another watch round. */
    for (int i = both ? 0 : 1; i < 2; i++) {
        if (!x[i].header.pending)
            continue;
        export_free(&x[i]);
        TRY(call_mount(i ? b : a, EXPORT, NULL, &x[i]));
    }
    TRY(deliver(a, b, &x[1]));
    if (both)
        TRY(deliver(b, a, &x[0]));
remember:
    if (previous) {
        for (int i = 0; i < 2; i++) {
            export_free(&previous[i]);
            previous[i] = x[i];
            x[i] = (Export){0};
        }
    }
done:
    export_free(&x[0]);
    export_free(&x[1]);
    return rc;
}

int live_command(int argc, char **argv) {
    if ((!strcmp(argv[1], "status") || !strcmp(argv[1], "op-heads")) && argc == 3) {
        Export x;
        int rc = call_mount(argv[2], STATUS, NULL, &x);
        if (rc)
            return rc;
        if (!strcmp(argv[1], "op-heads")) {
            for (size_t i = 0; i < x.header.tips; i++) {
                char id[33];
                format_id(id, x.tips[i]);
                puts(id);
            }
            export_free(&x);
            return 0;
        }
        printf("committed=%" PRIu64 " pending=%" PRIu64 " heads=%u op_heads=%u\n",
               x.header.events, x.header.pending, x.header.heads, x.header.tips);
        for (size_t i = 0; i < x.header.heads; i++)
            puts(git_oid_tostr_s(&x.heads[i]));
        export_free(&x);
        return 0;
    }
    if (argc == 4 && (!strcmp(argv[1], "stream") || !strcmp(argv[1], "exchange"))) {
        int rc =
            exchange(argv[2], argv[3], !strcmp(argv[1], "stream") ? STREAM : EXCHANGE, NULL);
        if (rc == -ESTALE || rc == -EFBIG)
            fprintf(stderr, "Incompatible legacy history or oversize operation. Use pull or "
                            "sync to exchange Git history.\n");
        return rc;
    }
    if (argc == 4 && (!strcmp(argv[1], "pull") || !strcmp(argv[1], "sync")))
        return exchange(argv[2], argv[3], !strcmp(argv[1], "sync") ? SYNC : PULL, NULL);
    if (strcmp(argv[1], "watch") || (argc != 4 && argc != 5))
        return -EINVAL;
    long ms = 100;
    if (argc == 5) {
        char *end;
        ms = strtol(argv[4], &end, 10);
        if (*end || ms < 1 || ms > 60000)
            return -EINVAL;
    }
    /* Finish an in-flight object transfer before stopping. Poll a signal
     * fd so Ctrl-C cannot race the start of a long polling interval. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &signals, NULL))
        return -errno;
#ifdef __APPLE__
    int fd = signal_pipe(&signals);
#else
    int fd = signalfd(-1, &signals, SFD_CLOEXEC);
#endif
    if (fd < 0)
        return -errno;
    struct pollfd stop = {fd, POLLIN, 0};
    Export previous[2] = {0};
    int last = 0, result = 0;
    for (;;) {
        int rc = exchange(argv[2], argv[3], SYNC, previous);
        if (rc && rc != last)
            fprintf(stderr, "watch: %s (retrying)\n", strerror(-rc));
        if (!rc && last)
            fprintf(stderr, "watch: connected\n");
        last = rc;
        int n = poll(&stop, 1, (int)ms);
        if (n > 0)
            break;
        if (n < 0 && errno != EINTR) {
            result = -errno;
            break;
        }
    }
    close(fd);
    export_free(&previous[0]);
    export_free(&previous[1]);
    return result;
}
