#include "macmount.h"
#include <poll.h>
#include <sys/mount.h>
#include <time.h>

static void *receive_request(void *arg) {
    MacMount *m = arg;
    char token = 1;
    while (!fuse_session_exited(m->session)) {
        int n = fuse_session_receive_buf(m->session, &m->input);
        if (n == -EINTR)
            continue;
        if (n <= 0 || send(m->channel[1], &token, 1, MSG_NOSIGNAL) != 1 ||
            recv(m->channel[1], &token, 1, MSG_WAITALL) != 1)
            break;
    }
    shutdown(m->channel[1], SHUT_RDWR);
    return NULL;
}

int mac_mount_step(MacMount *m) {
    char token;
    if (recv(m->channel[0], &token, 1, MSG_WAITALL) != 1)
        return 0;
    fuse_session_process_buf(m->session, &m->input);
    return send(m->channel[0], &token, 1, MSG_NOSIGNAL) == 1;
}

void mac_mount_stop(MacMount *m) {
    shutdown(m->channel[0], SHUT_RDWR);
    fuse_session_exit(m->session);
    fuse_session_unmount(m->session);
    pthread_join(m->receiver, NULL);
    close(m->channel[0]);
    close(m->channel[1]);
    free(m->input.mem);
    *m = (MacMount){0};
}

/* macFUSE returns from mount before activation finishes. A blocking stat
 * here can deadlock against GETATTR, so inspect the cached mount table. */
static bool visible(const char *path) {
    struct statfs *list = NULL;
    int n = getmntinfo_r_np(&list, MNT_NOWAIT);
    bool found = false;
    for (int i = 0; i < n; i++)
        if (!strcmp(path, list[i].f_mntonname))
            found = true;
    free(list);
    return found;
}

int mac_mount_start(MacMount *m, struct fuse_session *se, const char *path) {
    char canonical[PATH_MAX];
    if (!realpath(path, canonical))
        return -errno;
    if (visible(canonical))
        return -EBUSY;
    m->session = se;
    if (mac_pair(m->channel))
        return -errno;
    int err = EIO;
    if (fuse_session_mount(se, canonical))
        goto failed;
    err = pthread_create(&m->receiver, NULL, receive_request, m);
    if (err) {
        fuse_session_unmount(se);
        goto failed;
    }
    struct pollfd ready = {m->channel[0], POLLIN, 0};
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    do {
        if (visible(canonical))
            return 0;
        int n = poll(&ready, 1, 25);
        if ((n < 0 && errno != EINTR) || (n > 0 && !mac_mount_step(m)))
            break;
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec < 15);
    fprintf(stderr, "macFUSE did not activate %s. Check File System Extensions and macOS compatibility.\n", canonical);
    mac_mount_stop(m);
    return -EIO;
failed:
    close(m->channel[0]);
    close(m->channel[1]);
    return -err;
}
