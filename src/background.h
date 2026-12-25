#pragma once
#include <stdbool.h>
#include <sys/types.h>

/* Per-checkout user-private runtime state. The owning process holds an
 * exclusive flock on the directory, never a pid file used for signalling. */
extern int background;
int bg_open(const char *gitdir, bool owner);
int bg_put(int dir, const char *name, const char *text);
int bg_get(int dir, const char *name, char *data, size_t size);
int bg_start(const char *gitdir);
void bg_ready(void);
void bg_finish(int rc);
int bg_launch(int argc, char **argv);
int bg_command(const char *gitdir, const char *cmd, const char *token);
int bg_menu(void);
