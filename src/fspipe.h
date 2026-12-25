#pragma once
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* The scoped directory grants file access, not Unix socket connect.
 * One atomic ticket selects two private FIFOs per RPC. */
static inline int fs_pipe_open(int dir, const char *name, int mode) {
    int fd = openat(dir, name, mode | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    struct stat st;
    if (!fstat(fd, &st) && S_ISFIFO(st.st_mode) && st.st_uid == geteuid() &&
        !(st.st_mode & 077) && st.st_nlink == 1)
        return fd;
    close(fd);
    errno = EACCES;
    return -1;
}

static inline int fs_pipe_io(int fd, void *data, size_t len, int writing, int timeout) {
    char *p = data;
    while (len) {
        ssize_t n = writing ? write(fd, p, len) : read(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN) {
            struct pollfd watch = {fd, writing ? POLLOUT : POLLIN, 0};
            int ready = poll(&watch, 1, timeout);
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0)
                return ready ? errno : ETIMEDOUT;
            if (watch.revents & (writing ? POLLOUT : POLLIN))
                continue;
            return EPIPE;
        }
        if (n <= 0)
            return n ? errno : EPIPE;
        p += n;
        len -= n;
    }
    return 0;
}

static inline void fs_pipe_names(uint64_t ticket, char in[24], char out[24]) {
    snprintf(in, 24, "in.%016llx", (unsigned long long)ticket);
    snprintf(out, 24, "out.%016llx", (unsigned long long)ticket);
}
