#include "darwin.h"
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/event.h>

static int configure(int fd, int nonblock) {
    if (fd >= 0 && (fcntl(fd, F_SETFD, FD_CLOEXEC) ||
                    (nonblock && fcntl(fd, F_SETFL, O_NONBLOCK)))) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}
int mac_socket(int nonblock) {
    return configure(socket(AF_UNIX, SOCK_STREAM, 0), nonblock);
}
int mac_accept(int listener, int nonblock) {
    return configure(accept(listener, NULL, NULL), nonblock);
}
static int configure_pair(int pair[2], int nonblock) {
    for (int i = 0; i < 2; i++)
        if (configure(pair[i], nonblock) < 0) {
            close(pair[1-i]);
            return -1;
        }
    return 0;
}
int mac_pair(int pair[2]) {
    return socketpair(AF_UNIX, SOCK_STREAM, 0, pair) ? -1 : configure_pair(pair, 0);
}
int mac_pipe(int pair[2]) {
    return pipe(pair) ? -1 : configure_pair(pair, 1);
}
int mac_authorize(int fd) {
    uid_t uid;
    gid_t gid;
    if (getpeereid(fd, &uid, &gid))
        return -errno;
    return uid == geteuid() ? 0 : -EACCES;
}

/* Both listeners hold their own repository lock before replacing a stale
 * socket. Keep paths short, independent of checkout depth and aliases. */
int mac_address(struct sockaddr_un *addr, const char *repo, char kind, int server) {
    struct stat st;
    if (stat(repo, &st))
        return -errno;
    char dir[64];
    snprintf(dir, sizeof(dir), "/private/tmp/git-collab-%u", geteuid());
    if (server && mkdir(dir, 0700) && errno != EEXIST)
        return -errno;
    int n = snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/%c6-%x-%llx", dir,
                     kind, (unsigned)st.st_dev, (unsigned long long)st.st_ino);
    if (n < 0 || (size_t)n >= sizeof(addr->sun_path))
        return -ENAMETOOLONG;
    if (lstat(dir, &st))
        return -errno;
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
        return -EACCES;
    if (server) {
        if (lstat(addr->sun_path, &st))
            return errno == ENOENT ? 0 : -errno;
        if (!S_ISSOCK(st.st_mode))
            return -EEXIST;
        if (unlink(addr->sun_path))
            return -errno;
    }
    return 0;
}
ssize_t executable_path(char *path, size_t capacity) {
    char raw[PATH_MAX], resolved[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) || !realpath(raw, resolved))
        return -1;
    return strlcpy(path, resolved, capacity);
}

/* One signal consumer per process. Keep termination sticky even if edits
 * have already filled the nonblocking wake pipe. */
static int writer;
static volatile sig_atomic_t stopping;
static void wake_signal(int sig) {
    int saved = errno;
    if (sig != SIGUSR1)
        stopping = 1;
    (void)write(writer, "!", 1);
    errno = saved;
}
int signal_pipe(sigset_t *mask) {
    int pair[2];
    if (mac_pipe(pair))
        return -1;
    writer = pair[1];
    signal(SIGINT, wake_signal);
    signal(SIGTERM, wake_signal);
    if (sigismember(mask, SIGUSR1))
        signal(SIGUSR1, wake_signal);
    if (sigprocmask(SIG_UNBLOCK, mask, NULL))
        return -1;
    return pair[0];
}
int signal_stopped(int fd) {
    char buf[256];
    (void)read(fd, buf, sizeof(buf));
    return stopping;
}

/* Arm the parent-exit event before the helper opens repository locks.
 * A parent lost before registration leaves an orphan with parent PID 1. */
static void *monitor(void *arg) {
    int queue = (int)(intptr_t)arg;
    struct kevent event;
    while (kevent(queue, NULL, 0, &event, 1, NULL) < 0 && errno == EINTR) {
    }
    _exit(1);
}
int watch_parent(void) {
    pid_t parent = getppid();
    if (parent == 1)
        return -ECHILD;
    int queue = configure(kqueue(), 0);
    if (queue < 0)
        return -errno;
    struct kevent event;
    EV_SET(&event, parent, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(queue, &event, 1, NULL, 0, NULL) || getppid() != parent) {
        close(queue);
        return -ECHILD;
    }
    pthread_t thread;
    int err = pthread_create(&thread, NULL, monitor, (void *)(intptr_t)queue);
    if (!err)
        pthread_detach(thread);
    else
        close(queue);
    return -err;
}
