#pragma once
#include "internal.h"
#include "invite.h"

typedef struct Project {
    git_repository *git;
    git_oid scope, base, commit, private_key;
    char branch[256], author[128];
    git_oid restoring;
    int root, dir, lock;
    git_index *baseline, *view;
    size_t seen;
#ifdef __APPLE__
    struct MacWatch *mac;
    bool fs_active;
    size_t audit_disk, audit_shared;
    git_oid audit_index;
    bool auditing;
#endif
    int watch, index_watch; /* inotify descriptor plus one, zero when disabled */
    char **watched;
    size_t watch_cap;
    time_t scan_after;
    bool untracked, joining;
    unsigned record_version;
    char **agent;
    pid_t connector;
    void (*started)(void);
} Project;

int session_open(Project *, Store *, const char *, const char *, bool, bool, pid_t *);
void session_close(pid_t);
int project_selected(int dir, const char *name, git_oid *key, git_oid *private_key);
int project_preflight(git_repository *, const Invitation *);
int project_start(Project *, Store *, const char *, const char *, bool, const git_oid *,
                  const Invitation *);
int project_open(Project *, Store *, const char *, const char *, bool);
void project_free(Project *);
int project_sync(Store *);
void project_unwatch(Project *);
#ifdef __APPLE__
void mac_watch_start(Project *);
void mac_watch_stop(Project *);
bool mac_watch_overflow(Project *);
#endif
int project_activate(Store *);
int project_check(Project *);
int project_archive(git_repository *, const git_oid *, const git_oid *, uint8_t **, size_t *);
int project_receive(git_repository *, const char *, uint64_t, const git_oid *, const uint8_t *,
                    size_t);
int project_restore(Store *, const git_oid *, const git_oid *);
int project_check_new(Project *, const char *, bool);
int pin_snapshot(git_repository *, const git_oid *, const char *);
int history_command(int, char **, const char *);
int project_command(int, char **);
int check_restore_paths(Store *, const git_oid *);

int prepare_undo(Store *, const Event *);
int finish_undo(Store *);
