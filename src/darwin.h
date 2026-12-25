#pragma once
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define htobe64 OSSwapHostToBigInt64
#define be64toh OSSwapBigToHostInt64
#ifndef fdatasync
#define fdatasync fsync
#else
int __wrap_fdatasync(int);
#endif

static inline void *reallocarray(void *p, size_t n, size_t width) {
    if (width && n > SIZE_MAX / width) {
        errno = ENOMEM;
        return NULL;
    }
    return realloc(p, n * width);
}
static inline ssize_t getrandom(void *p, size_t n, int flags) {
    (void)flags;
    arc4random_buf(p, n);
    return n;
}
int mac_socket(int nonblock);
int mac_accept(int listener, int nonblock);
int mac_pair(int pair[2]);
int mac_pipe(int pair[2]);
int mac_authorize(int fd);
int mac_address(struct sockaddr_un *, const char *repo, char kind, int server);
ssize_t executable_path(char *, size_t);
int signal_pipe(sigset_t *);
int signal_stopped(int fd);
int watch_parent(void);
