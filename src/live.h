#pragma once
#include "vfs.h"

int live_mount(Store *, const char *mountpoint);
int live_loop(Store *, struct fuse_session *);
int live_command(int argc, char **argv);
