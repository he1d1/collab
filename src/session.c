#include "project.h"
#include "background.h"
#include <fcntl.h>
#include <limits.h>
#include <openssl/rand.h>
#include <signal.h>
#ifndef __APPLE__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* Keep signaling configuration outside the capability. Only the URL fragment
 * carries the ephemeral host public key and single-use guest credential. */
static bool endpoint(const char *s) {
    bool tls = !strncmp(s, "wss://", 6);
    if (!tls && strncmp(s, "ws://", 5))
        return false;
    const char *host = s + (tls ? 6 : 5);
    size_t n = strcspn(host, ":/");
    if (!n ||
        n != strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") ||
        (!tls && strncmp(host, "127.0.0.1:", 10) && strncmp(host, "localhost:", 10)))
        return false;
    s = host + n;
    if (*s == ':') {
        size_t digits = strspn(++s, "0123456789");
        if (!digits || digits > 5 || !atoi(s) || atoi(s) > 65535)
            return false;
        s += digits;
    }
    return !*s ||
           (*s == '/' &&
            !s[strspn(s, "/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")]);
}
static int parse_url(char url[512], Pair *pair, const char *link) {
    const char *suffix = strstr(link, "/join#c1.");
    bool tls = !strncmp(link, "https://", 8);
    if ((!tls && strncmp(link, "http://", 7)) || !suffix || suffix - link < 8 ||
        suffix - link >= 512)
        return -EINVAL;
    snprintf(url, 512, "ws%.*s", (int)(suffix - link) - 4, link + 4);
    if (!endpoint(url))
        return -EINVAL;
    const char *expiry = suffix + 9;
    size_t n = strspn(expiry, "0123456789");
    if (!n || n > 10 || expiry[n] != '.')
        return -EINVAL;
    pair->expires = strtoll(expiry, NULL, 10);
    const char *key = expiry + n + 1;
    if (strlen(key) != 129 || key[64] != '.')
        return -EINVAL;
    for (int i = 0; i < 2; i++) {
        if (i)
            key += 65;
        unsigned char *data = i ? pair->ticket : pair->host;
        for (int j = 0; j < 32; j++) {
            int a = OPENSSL_hexchar2int(key[2 * j]), b = OPENSSL_hexchar2int(key[2 * j + 1]);
            if (a < 0 || b < 0)
                return -EINVAL;
            data[j] = a * 16 + b;
        }
    }
    time_t now = time(NULL);
    if (pair->expires <= now) {
        fprintf(stderr, "invite expired. Ask for a fresh link.\n");
        return -ETIMEDOUT;
    }
    return pair->expires - now > 86400 ? -EINVAL : 0;
}

/* Read just the link. Leave confirmation input on the terminal for the
 * connector, including when both lines were sent down the same pipe. */
static int get_link(char url[512], Pair *pair, const char *arg) {
    if (strcmp(arg, "-"))
        return parse_url(url, pair, arg);
    char link[700];
    if (background < 0)
        fprintf(stderr, "Paste the private invite link and press Enter.\n");
    int rc = -EINVAL;
    for (size_t n = 0; n < sizeof(link); n++) {
        ssize_t count = read(STDIN_FILENO, link + n, 1);
        if (count < 0)
            break;
        if (!count || link[n] == '\n') {
            link[n] = 0;
            rc = parse_url(url, pair, link);
            break;
        }
        if (!link[n])
            break;
    }
    OPENSSL_cleanse(link, sizeof(link));
    return rc;
}

static int spawn_connector(const char *dir, const char *url, const char *stun, pid_t *pid,
                           int *control) {
    char path[PATH_MAX];
#ifdef __APPLE__
    ssize_t n = executable_path(path, sizeof(path) - 5);
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 5);
#endif
    if (n < 0 || n >= (ssize_t)sizeof(path) - 5)
        return -ENAMETOOLONG;
    strcpy(path + n, "-rtc");
    if (access(path, X_OK)) {
        fprintf(stderr, "Install the connector with make rtc-deps && make rtc\n");
        return -ENOENT;
    }
    int sockets[2];
#ifdef __APPLE__
    if (mac_pair(sockets))
#else
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets))
#endif
        return -errno;
    pid_t parent = getpid();
    *pid = fork();
    if (!*pid) {
        close(sockets[0]);
#ifndef __APPLE__
        if (prctl(PR_SET_PDEATHSIG, SIGKILL))
            _exit(1);
#endif
        if (getppid() != parent || dup2(sockets[1], 3) < 0 || fcntl(3, F_SETFD, 0))
            _exit(1);
        if (background >= 0 && fcntl(background, F_SETFD, 0))
            _exit(1);
        execl(path, path, "pair", dir, "-", url, stun, (char *)NULL);
        _exit(1);
    }
    int rc = *pid < 0 ? -errno : 0;
    close(sockets[1]);
    *control = sockets[0];
    return rc;
}
void session_close(pid_t pid) {
    if (pid > 0) {
        kill(pid, SIGTERM);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
    }
}
static int receive(int fd, void *data, size_t size, time_t expires) {
    struct timeval timeout = {.tv_sec = expires - time(NULL)};
    if (timeout.tv_sec <= 0)
        return -ETIMEDOUT;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)))
        return -errno;
    if (recv(fd, data, size, PAIR_RECV) != (ssize_t)size) {
        fprintf(stderr, "invite unavailable, declined or expired\n");
        return -ECONNREFUSED;
    }
    return 0;
}

/* Return 1 to preserve local-only startup when no signaling is configured. */
int session_open(Project *p, Store *db, const char *dir, const char *link, bool yes,
                 bool implicit, pid_t *pid) {
    git_repository *git = NULL;
    git_config *cfg = NULL;
    int rc = 0, fd = -1;
    char url[512], pub[65], ticket[65];
    const char *stun = NULL, *signal = NULL;
    Pair pair = {.guest = link != NULL, .yes = yes, .runtime = background};
    Identity host = {0};
    git_oid session;
    GIT(git_repository_open(&git, dir));
    GIT(git_repository_config_snapshot(&cfg, git));
    int status = 0;
    if (!link) {
        status = git_config_get_string(&signal, cfg, "collab.signaling");
        if (status == GIT_ENOTFOUND && implicit) {
            fprintf(stderr,
                    "Local mode. Configure collab.signaling to issue a private invite.\n");
            rc = 1;
            goto done;
        }
        if (status == GIT_ENOTFOUND) {
            signal = "wss://collab.heidi.codes";
            status = 0;
        }
        if (status || !endpoint(signal) || strlen(signal) >= sizeof(url)) {
            fprintf(stderr, "Set collab.signaling to a wss:// signaling endpoint or loopback "
                            "ws://host:port\n");
            rc = -EINVAL;
            goto done;
        }
        strcpy(url, signal);
    }
    status = git_config_get_string(&stun, cfg, "collab.stun");
    bool default_stun = status == GIT_ENOTFOUND;
    if ((status && status != GIT_ENOTFOUND) ||
        (stun && (strncmp(stun, "stun:", 5) || !stun[5]))) {
        rc = -EINVAL;
        goto done;
    }
    int32_t ttl = 600;
    if (link) {
        TRY(get_link(url, &pair, link));
        TRY(project_preflight(git, NULL));
        memcpy(session.id, pair.host, 20);
        identity_hex(pub, pair.host);
        fprintf(stderr, "Connecting to host %s through %s\n", pub, url);
    } else {
        status = git_config_get_int32(&ttl, cfg, "collab.inviteTTL");
        if ((status && status != GIT_ENOTFOUND) || ttl < 1 || ttl > 86400) {
            rc = -EINVAL;
            goto done;
        }
        if (RAND_priv_bytes(pair.host, 32) != 1 || RAND_priv_bytes(pair.ticket, 32) != 1) {
            rc = -EIO;
            goto done;
        }
        TRY(identity_seed(&host, pair.host));
        identity_hex(pub, host.pub);
        memcpy(session.id, host.pub, 20);
    }
    if (default_stun && !strcmp(url, "wss://collab.heidi.codes"))
        stun = "stun:stun.cloudflare.com:3478";
    TRY(spawn_connector(dir, url, stun, pid, &fd));
    if (!link) {
        TRY(project_start(p, db, dir, NULL, false, &session, NULL));
        memcpy(pair.offer.version, "CGI1", 4);
        strcpy(pair.offer.branch, p->branch);
        memcpy(pair.offer.base, p->base.id, 20);
        pair.expires = time(NULL) + ttl;
    }
    if (send(fd, &pair, sizeof(pair), MSG_NOSIGNAL) != sizeof(pair)) {
        rc = -EPIPE;
        goto done;
    }
    char ok;
    TRY(receive(fd, &ok, 1, pair.expires));
    if (ok != 'Y') {
        rc = -EPROTO;
        goto done;
    }
    if (!link) {
        identity_hex(ticket, pair.ticket);
        fprintf(stderr,
                "Private write invite expires in %d seconds. Share only with a trusted "
                "collaborator.\n",
                ttl);
        char invite[700];
        snprintf(invite, sizeof(invite), "http%s/join#c1.%lld.%s.%s", url + 2,
                 (long long)pair.expires, pub, ticket);
        if (background >= 0)
            rc = bg_put(background, "invite", invite);
        else {
            puts(invite);
            fflush(stdout);
        }
        OPENSSL_cleanse(invite, sizeof(invite));
        OPENSSL_cleanse(ticket, sizeof(ticket));
    } else {
        if (background >= 0) {
            TRY(bg_put(background, "state", "joining"));
            bg_ready();
        }
        TRY(receive(fd, &pair.offer, sizeof(pair.offer), pair.expires));
        TRY(project_preflight(git, &pair.offer));
        if (background >= 0)
            TRY(bg_put(background, "branch", pair.offer.branch));
        if (send(fd, "Y", 1, MSG_NOSIGNAL) != 1) {
            rc = -EPIPE;
            goto done;
        }
        TRY(receive(fd, &ok, 1, pair.expires));
        if (ok != 'Y' || time(NULL) >= pair.expires) {
            rc = -EACCES;
            goto done;
        }
        TRY(project_start(p, db, dir, NULL, false, &session, &pair.offer));
        if (send(fd, "Y", 1, MSG_NOSIGNAL) != 1)
            rc = -EPIPE;
    }
done:
    if (fd >= 0)
        close(fd);
    OPENSSL_cleanse(&pair, sizeof(pair));
    EVP_PKEY_free(host.key);
    git_config_free(cfg);
    git_repository_free(git);
    return rc;
}
