#pragma once
#include "vfs.h"
#include <pthread.h>

/* FSKit has no pollable fuse_session_fd. A blocking receiver hands one
 * buffer at a time to the existing single writer and waits for its reply. */
typedef struct {
    struct fuse_session *session;
    pthread_t receiver;
    int channel[2];
    struct fuse_buf input;
} MacMount;

int mac_mount_start(MacMount *, struct fuse_session *, const char *path);
int mac_mount_step(MacMount *);
void mac_mount_stop(MacMount *);
