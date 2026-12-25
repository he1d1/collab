#include "background.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int startup = -1;
static const char *fields[] = {"repo","branch","invite","request","pause","cancel","state","route","peer","session",NULL};

static void reset_run(void) {
    for (int i = 0; fields[i]; i++)
        unlinkat(background, fields[i], 0);
}

int bg_start(const char *gitdir) {
    int fd = bg_open(gitdir, true);
    if (fd < 0)
        return fd;
    /* Descriptor 3 is reserved for the connector handshake. */
    background = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    close(fd);
    if (background < 0)
        return -errno;
    reset_run();
    unlinkat(background, "log", 0);
    int log = openat(background, "log", O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0600);
    if (log < 0)
        return -errno;
    startup = fcntl(1, F_DUPFD_CLOEXEC, 10);
    if (startup < 0 || dup2(log, 1) < 0 || dup2(log, 2) < 0) {
        close(log);
        return -errno;
    }
    close(log);
    return bg_put(background, "state", "starting");
}

void bg_ready(void) {
    if (startup < 0)
        return;
    char url[800];
    if (!bg_get(background, "invite", url, sizeof(url)))
        dprintf(startup, "%s\n", url);
    dprintf(startup, "READY\n");
    close(startup);
    startup = -1;
}

void bg_finish(int rc) {
    if (startup >= 0) {
        char msg[4096];
        fflush(stderr);
        if (!bg_get(background, "log", msg, sizeof(msg)))
            dprintf(startup, "%s", msg);
        dprintf(startup, "Startup failed (%s)\n", strerror(rc < 0 ? -rc : EIO));
        close(startup);
    }
    if (background >= 0) {
        reset_run();
        close(background);
    }
}

static int executable(char *path) {
#ifdef __APPLE__
    ssize_t n = executable_path(path, PATH_MAX);
#else
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX);
#endif
    if (n <= 0 || n >= PATH_MAX)
        return -ENOENT;
    path[n] = 0;
    return 0;
}

int bg_menu(void) {
#ifdef __APPLE__
    char path[PATH_MAX];
    if (executable(path))
        return -ENOENT;
    char *end = strstr(path, ".app/Contents/MacOS/git-collab");
    if (end)
        end[4] = 0;
    else if (!getenv("HOME") || snprintf(path, sizeof(path), "%s/Applications/Collab Menu.app",
                                         getenv("HOME")) >= (int)sizeof(path))
        return -ENOENT;
    if (access(path, X_OK))
        return -ENOENT;
    pid_t child = fork();
    if (!child) {
        execl("/usr/bin/open", "open", "-g", path, (char *)NULL);
        _exit(1);
    }
    int status;
    return child > 0 && waitpid(child, &status, 0) == child && !status ? 0 : -EIO;
#else
    return -ENOTSUP;
#endif
}

/* Re-exec before opening libgit2 repositories or starting platform threads.
 * Only the launch handshake crosses the terminal boundary. */
int bg_launch(int argc, char **argv) {
    bool join = argc > 1 && !strcmp(argv[1], "join");
    if (argc > (join ? 4 : 3) || (join && argc < 3))
        return -EINVAL;
    char path[PATH_MAX], link[704];
    if (executable(path))
        return -ENOENT;
    int input[2] = {-1,-1}, channel[2];
    if (join) {
        if (!strcmp(argv[2], "-")) {
            if (isatty(0))
                fprintf(stderr, "Paste the private invite link and press Enter.\n");
            if (!fgets(link, sizeof(link), stdin))
                return -EINVAL;
            link[strcspn(link, "\r\n")] = 0;
        } else if (snprintf(link, sizeof(link), "%s", argv[2]) >= (int)sizeof(link))
            return -EINVAL;
        if (pipe(input))
            return -errno;
        if (dprintf(input[1], "%s\n", link) < 0)
            return -errno;
        close(input[1]);
    } else
        input[0] = open("/dev/null", O_RDONLY);
    if (input[0] < 0 || pipe(channel))
        return -errno;
    char *args[7] = {path, "--worker"};
    for (int i = 1; i < argc; i++)
        args[i+1] = join && i == 2 ? "-" : argv[i];
    pid_t child = fork();
    if (child < 0)
        return -errno;
    if (!child) {
        close(channel[0]);
        if (setsid() < 0 || dup2(input[0], 0) < 0 || dup2(channel[1], 1) < 0 ||
            dup2(channel[1], 2) < 0)
            _exit(1);
        close(input[0]);
        close(channel[1]);
        execv(path, args);
        _exit(1);
    }
    close(input[0]);
    close(channel[1]);
    FILE *stream = fdopen(channel[0], "r");
    if (!stream)
        return -errno;
    char line[1024];
    bool ready = false, invited = false;
    while (fgets(line, sizeof(line), stream)) {
        if (!strcmp(line, "READY\n")) {
            ready = true;
            break;
        }
        if (!strncmp(line, "http", 4)) {
            invited = true;
            fputs(line, stdout);
            fflush(stdout);
        } else
            fputs(line, stderr);
    }
    fclose(stream);
    if (!ready) {
        waitpid(child, NULL, 0);
        return -EIO;
    }
    fprintf(stderr, "%s in background. Use git collab status or git collab stop.\n",
            join ? "Joining" : "Collab started");
    if (!join && !invited)
        fprintf(stderr, "Local mode. Use git collab start for a hosted invitation after stopping.\n");
    if (invited)
        fprintf(stderr, "Private write invitation. Share only with a trusted collaborator.\n");
    bool menu = isatty(2) && !bg_menu();
    if (!menu && (join || invited))
        fprintf(stderr, "Check git collab status for approval requests.\n");
    return 0;
}

int bg_command(const char *gitdir, const char *cmd, const char *token) {
    int d = bg_open(gitdir, false);
    if (d < 0)
        return d;
    char data[1024];
    int rc = 0;
    if (!strcmp(cmd, "status")) {
        if (!bg_get(d, "state", data, sizeof(data)))
            printf("background=%s paused=%u\n", data, !faccessat(d,"pause",F_OK,0));
        if (!bg_get(d, "route", data, sizeof(data)))
            printf("route=%s\n", data);
        if (!bg_get(d, "request", data, sizeof(data))) {
            printf("request=%s\n", data);
            data[strcspn(data, " ")] = 0;
            printf("Share files and history with write access? git collab approve %s or git collab decline %s\n", data, data);
        }
    } else if (!strcmp(cmd, "invite")) {
        rc = bg_get(d, "invite", data, sizeof(data));
        char *expiry = rc ? NULL : strstr(data, "#c1.");
        if (!expiry || atoll(expiry+4) <= time(NULL))
            rc = -ENOENT;
        else
            puts(data);
    } else if (!strcmp(cmd, "pause") || !strcmp(cmd, "resume")) {
        if (bg_get(d, "route", data, sizeof(data)) && faccessat(d, "pause", F_OK, 0))
            rc = -ENOTCONN;
        else if (*cmd == 'p')
            rc = bg_put(d, "pause", "1");
        else if (unlinkat(d, "pause", 0) && errno != ENOENT)
            rc = -errno;
    } else if (!strcmp(cmd, "stop")) {
        rc = bg_put(d, "cancel", "1");
    } else if (!token || strlen(token) != 32 || strspn(token, "0123456789abcdef") != 32 ||
               bg_get(d, "request", data, sizeof(data)) || strncmp(data,token,32) || data[32] != ' ')
        rc = -ESTALE;
    else {
        int f = openat(d, token, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (f < 0)
            rc = -errno;
        else {
            if (write(f, *cmd == 'a' ? "Y" : "N", 1) != 1)
                rc = -EIO;
            close(f);
        }
    }
    close(d);
    return rc;
}
