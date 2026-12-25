#include "bridge.h"
#include "background.h"
#include "invite.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <openssl/rand.h>
#include <poll.h>
#include <rtc/rtc.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#ifndef __APPLE__
#include <sys/eventfd.h>
#endif
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* One independent connector per authorized pair. Only the main thread
 * reads or writes the AM stream. Library callbacks merely wake the poller. */
enum { CHUNK = 16384, HIGH = 256 * 1024, SIGNAL_LIMIT = SDP_LIMIT + SIGNATURE_BYTES };
static volatile sig_atomic_t stopping;
static atomic_int gathered = -1;
static int wake_fd;
#ifdef __APPLE__
static int wake_writer;
#endif

/* TURN is opt-in on both ends. Never accept credentials from a link,
 * repository config, argv or a signaling peer. */
static char turn[1025];
static bool relay_only;

static bool relay_config(void) {
    const char *path = getenv("COLLAB_TURN_FILE"), *policy = getenv("COLLAB_RELAY_ONLY");
    if (policy && strcmp(policy, "1") && strcmp(policy, "0"))
        return false;
    relay_only = policy && *policy == '1';
    if (!path)
        return !relay_only;
    if (*path != '/')
        return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !(st.st_mode & 077) &&
              st.st_uid == geteuid() && st.st_size > 0 && st.st_size < (off_t)sizeof(turn) &&
              read(fd, turn, st.st_size) == st.st_size;
    close(fd);
    if (!ok || memchr(turn, 0, st.st_size))
        return false;
    if (turn[st.st_size - 1] == '\n')
        turn[st.st_size - 1] = 0;
    if (strncmp(turn, "turn:", 5))
        return false;
    /* Strict UDP URL, percent-escaped credentials and DNS/IPv4 host. */
    const char *s = turn + 5;
    for (int i = 0; i < 2; i++) {
        const char *start = s;
        while (*s && *s != (i ? '@' : ':')) {
            if (*s == '%' && strspn(s + 1, "0123456789abcdefABCDEF") >= 2)
                s += 3;
            else if (strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._~-", *s))
                s++;
            else
                return false;
        }
        if (s == start || !*s)
            return false;
        s++;
    }
    size_t host = strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
    if (!host || s[host] != ':')
        return false;
    s += host + 1;
    size_t digits = strspn(s, "0123456789");
    return digits && digits <= 5 && !s[digits] && atoi(s) > 0 && atoi(s) <= 65535;
}

static void stop(int sig) {
    (void)sig;
    stopping = 1;
}
static int64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void wake(int channel, void *ptr) {
    (void)channel;
    (void)ptr;
#ifdef __APPLE__
    (void)write(wake_writer, "!", 1);
#else
    eventfd_write(wake_fd, 1);
#endif
}
static void gathering(int pc, rtcGatheringState state, void *ptr) {
    (void)ptr;
    if (state == RTC_GATHERING_COMPLETE)
        atomic_store(&gathered, pc);
}
/* A link authorizes a one-time introduction. The host key is fresh for
 * every session. The guest signs the offer and both fresh challenges with
 * its own persistent identity before the host approves that identity. */
static Pair pair;
static bool pairing, approved, rejected;
static Identity pinned;
static int64_t expires;
static bool expired(void) {
    if (background >= 0 && !faccessat(background, "cancel", F_OK, 0))
        stopping = 1;
    return pairing && !approved && (now() >= expires || time(NULL) >= pair.expires);
}
static bool wait_open(int channel, int64_t deadline) {
    while (!stopping && !expired() && now() < deadline) {
        if (rtcIsOpen(channel))
            return true;
        if (rtcIsClosed(channel))
            break;
        poll(NULL, 0, 20);
    }
    return false;
}
static int next_message(int ws, unsigned char *buffer, int size, int64_t deadline) {
    while (!stopping && !expired() && now() < deadline) {
        int n = size;
        int rc = rtcReceiveMessage(ws, (char *)buffer, &n);
        if (!rc)
            return n;
        if (rc != RTC_ERR_NOT_AVAIL || rtcIsClosed(ws))
            break;
        poll(NULL, 0, 20);
    }
    return -1;
}
static bool introduce(int ws, const Identity *id, Challenges *c) {
    unsigned char hello[69] = "GRT1";
    hello[4] = !id->offer;
    memcpy(hello + 5, id->room, KEY_BYTES);
    if (RAND_bytes(c->ours, KEY_BYTES) != 1)
        return false;
    memcpy(hello + 37, c->ours, KEY_BYTES);
    return rtcSendMessage(ws, (char *)hello, sizeof(hello)) == 0 &&
           next_message(ws, c->theirs, KEY_BYTES, now() + 35000) == KEY_BYTES;
}

/* Non-trickle ICE: one authenticated description per side, with all
 * candidates included. No signaling connection survives setup. */
static bool describe(int ws, int pc, const Identity *id, const Challenges *c,
                     int64_t deadline) {
    unsigned char msg[SIGNAL_LIMIT + 1];
    char *sdp = (char *)msg + SIGNATURE_BYTES;
    if (rtcSetLocalDescription(pc, id->offer ? "offer" : "answer") < 0)
        return false;
    while (atomic_load(&gathered) != pc) {
        if (stopping || expired() || now() >= deadline || rtcIsClosed(ws))
            return false;
        poll(NULL, 0, 20);
    }
    if (rtcGetLocalDescription(pc, sdp, SDP_LIMIT + 1) < 0)
        return false;
    size_t n = strlen(sdp);
    if (!identity_auth(id, c, true, sdp, n, msg))
        return false;
    return rtcSendMessage(ws, (char *)msg, SIGNATURE_BYTES + n) == 0;
}
static bool accept_description(int ws, int pc, const Identity *id, const Challenges *c,
                               int64_t deadline) {
    unsigned char msg[SIGNAL_LIMIT + 1];
    int n = next_message(ws, msg, SIGNAL_LIMIT, deadline);
    if (n <= SIGNATURE_BYTES)
        return false;
    msg[n] = 0;
    char *sdp = (char *)msg + SIGNATURE_BYTES;
    size_t len = n - SIGNATURE_BYTES;
    if (memchr(sdp, 0, len) || !identity_auth(id, c, false, sdp, len, msg)) {
        fprintf(stderr, "rtc: peer signature rejected\n");
        return false;
    }
    if ((!turn[0] && strcasestr(sdp, " typ relay")) || !strstr(sdp, "a=fingerprint:"))
        return false;
    return rtcSetRemoteDescription(pc, sdp, id->offer ? "answer" : "offer") == 0;
}
static bool accepted_pair(int pc, bool *relayed) {
    char a[2048], b[2048];
    if (rtcGetSelectedCandidatePair(pc, a, sizeof(a), b, sizeof(b)) < 0)
        return false;
    const char *pair[] = {a, b};
    for (int i = 0; i < 2; i++) {
        const char *t = strstr(pair[i], " typ ");
        if (turn[0] && t && !strncmp(t + 5, "relay", 5)) {
            *relayed = true;
            continue;
        }
        if (relay_only || !t || (strncmp(t + 5, "host", 4) && strncmp(t + 5, "srflx", 5) &&
                   strncmp(t + 5, "prflx", 5)))
            return false;
    }
    return true;
}

static int local_socket(const char *repo, bool dial) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
#ifdef __APPLE__
    if (mac_address(&addr, repo, 'a', 0))
        return -1;
    int fd = mac_socket(1);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) || mac_authorize(fd) ||
#else
    int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/" AM_SOCKET, repo);
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path))
        return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) || cred.uid != geteuid() ||
#endif
        (dial &&
         send(fd, AM_START, sizeof(AM_START) - 1, MSG_NOSIGNAL) != sizeof(AM_START) - 1)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Forward a byte stream over reliable ordered binary messages. GAP1
 * framing lives in the peer. A page may span many channel messages.
 * Stop polling the local socket when SCTP has enough work queued. */
static void pump(int fd, int dc) {
    int cap = rtcMaxMessageSize(dc);
    if (cap <= 0)
        return;
    if (cap > CHUNK)
        cap = CHUNK;
    if (rtcSetAvailableCallback(dc, wake) < 0 || rtcSetClosedCallback(dc, wake) < 0 ||
        rtcSetBufferedAmountLowThreshold(dc, HIGH / 2) < 0 ||
        rtcSetBufferedAmountLowCallback(dc, wake) < 0)
        return;
    char outgoing[CHUNK], incoming[CHUNK];
    size_t offset = 0, left = 0;
    while (!stopping && rtcIsOpen(dc)) {
        if (background >= 0 && !faccessat(background, "pause", F_OK, 0)) {
            poll(NULL, 0, 100);
            continue;
        }
        if (!left) {
            int n = CHUNK;
            int rc = rtcReceiveMessage(dc, incoming, &n);
            if (!rc && n > 0) {
                offset = 0;
                left = n;
            } else if (rc != RTC_ERR_NOT_AVAIL)
                break;
        }
        int buffered = rtcGetBufferedAmount(dc);
        if (buffered < 0)
            break;
        short events = (left ? POLLOUT : 0) | (buffered < HIGH ? POLLIN : 0);
        struct pollfd fds[] = {{fd, events, 0}, {wake_fd, POLLIN, 0}};
        if (poll(fds, 2, 250) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[1].revents & POLLIN) {
#ifdef __APPLE__
            char buf[256];
            (void)read(wake_fd, buf, sizeof(buf));
#else
            eventfd_t count;
            eventfd_read(wake_fd, &count);
#endif
        }
        int flags = fds[0].revents;
        if (flags & (POLLHUP | POLLERR | POLLNVAL))
            break;
        if (flags & POLLOUT) {
            ssize_t n = send(fd, incoming + offset, left, MSG_NOSIGNAL);
            if (n > 0) {
                offset += n;
                left -= n;
            } else if (!n || (errno != EINTR && errno != EAGAIN))
                break;
        }
        if (flags & POLLIN) {
            ssize_t n = recv(fd, outgoing, cap, 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0 || rtcSendMessage(dc, outgoing, n) < 0)
                break;
        }
    }
}

static bool confirm(const char *question, const char *key) {
    if (pair.yes)
        return true;
    if (background >= 0) {
        unsigned char random[16];
        char token[33], request[512], reply[4];
        if (RAND_bytes(random, sizeof(random)) != 1)
            return false;
        for (int i = 0; i < 16; i++)
            snprintf(token + 2*i, 3, "%02x", random[i]);
        snprintf(request, sizeof(request), "%s role=%s key=%s branch=%s", token,
                 pair.guest ? "guest" : "host", key, pair.offer.branch);
        if (bg_put(background, "request", request))
            return false;
        bool yes = false;
        while (!stopping && !expired()) {
            if (!bg_get(background, token, reply, sizeof(reply)) && reply[0]) {
                yes = !strcmp(reply, "Y");
                break;
            }
            poll(NULL, 0, 100);
        }
        unlinkat(background, "request", 0);
        unlinkat(background, token, 0);
        return yes && !expired() && !stopping;
    }
    fprintf(stderr, "%s [y/N] ", question);
    struct pollfd in = {STDIN_FILENO, POLLIN, 0};
    char answer[16];
    size_t n = 0;
    while (!stopping && !expired() && n < sizeof(answer) - 1) {
        if (poll(&in, 1, 200) <= 0)
            continue;
        if (read(0, answer + n, 1) != 1)
            break;
        if (answer[n] == '\n') {
            answer[n] = 0;
            return !strcasecmp(answer, "y") || !strcasecmp(answer, "yes");
        }
        n++;
    }
    return false;
}
static bool local_ok(void) {
    char ok;
    struct pollfd in = {3, POLLIN, 0};
    while (!stopping && !expired())
        if (poll(&in, 1, 200) > 0)
            return recv(3, &ok, 1, PAIR_RECV) == 1 && ok == 'Y';
    return false;
}
static bool admit(int dc, Identity *id, const Challenges *c) {
    unsigned char request[KEY_BYTES + SIGNATURE_BYTES], ok;
    char hex[65];
    Invitation *offer = &pair.offer;
    if (expired())
        return false;
    if (pair.guest) {
        if (next_message(dc, (unsigned char *)offer, sizeof(*offer), expires) !=
                sizeof(*offer) ||
            memcmp(offer->version, "CGI1", 4) ||
            !memchr(offer->branch, 0, sizeof(offer->branch)) ||
            send(3, offer, sizeof(*offer), MSG_NOSIGNAL) != sizeof(*offer) || !local_ok())
            return false;
        identity_hex(hex, pinned.pub);
        fprintf(stderr, "Join %s with guest key %s\n", offer->branch, hex);
        /* prepare() cleared the invitation buffers after pinning the host. */
        identity_hex(hex, pinned.other);
        if (!confirm("Share this checkout and branch history with write access?", hex))
            return false;
        memcpy(request, pinned.pub, KEY_BYTES);
        if (!identity_auth(&pinned, c, true, (char *)offer, sizeof(*offer),
                           request + KEY_BYTES) ||
            rtcSendMessage(dc, (char *)request, sizeof(request)) ||
            next_message(dc, &ok, 1, expires) != 1 || ok != 'Y' || expired())
            return false;
        if (send(3, "Y", 1, MSG_NOSIGNAL) != 1)
            return false;
        /* Approval has completed. A large initial import can outlast the link. */
        approved = true;
        char ready;
        if (recv(3, &ready, 1, PAIR_RECV) != 1 || ready != 'Y')
            return false;
    } else {
        if (rtcSendMessage(dc, (char *)offer, sizeof(*offer)) ||
            next_message(dc, request, sizeof(request), expires) != sizeof(request))
            return false;
        identity_hex(hex, request);
        if (!memcmp(request, id->other, KEY_BYTES) || identity_pin(&pinned, hex) ||
            !identity_auth(&pinned, c, false, (char *)offer, sizeof(*offer),
                           request + KEY_BYTES))
            return false;
        fprintf(stderr, "Guest key %s requests access to %s\n", hex, offer->branch);
        rejected = !confirm("Allow this guest to read branch history and edit files?", hex);
        if (rejected || expired() || rtcSendMessage(dc, "Y", 1))
            return false;
        approved = true;
    }
    if (background >= 0) {
        unlinkat(background, "invite", 0);
        bg_put(background, "peer", hex);
    }
    close(3);
    EVP_PKEY_free(id->remote);
    EVP_PKEY_free(id->key);
    *id = pinned;
    pinned = (Identity){0};
    fprintf(stderr, "rtc: approved, invitation consumed\n");
    return true;
}
static int prepare(Identity *id, const char *repo) {
    if (recv(3, &pair, sizeof(pair), PAIR_RECV) != sizeof(pair))
        return -EINVAL;
    background = pair.runtime;
    time_t ttl = pair.expires - time(NULL);
    if (ttl <= 0 || ttl > 86400)
        return -ETIMEDOUT;
    expires = now() + 1000 * ttl;
    Identity ticket = {0};
    char hex[65];
    int rc = identity_seed(&ticket, pair.ticket);
    if (!rc && pair.guest) {
        identity_hex(hex, pair.host);
        *id = ticket;
        ticket = (Identity){0};
        rc = identity_load(&pinned, repo);
        if (!rc)
            rc = identity_pin(&pinned, hex);
    } else if (!rc) {
        identity_hex(hex, ticket.pub);
        rc = identity_seed(id, pair.host);
        if (!rc)
            rc = identity_seed(&pinned, pair.host);
    }
    EVP_PKEY_free(ticket.key);
    OPENSSL_cleanse(pair.host, sizeof(pair.host));
    OPENSSL_cleanse(pair.ticket, sizeof(pair.ticket));
    if (!rc)
        rc = identity_pin(id, hex);
    if (!rc && send(3, "Y", 1, MSG_NOSIGNAL) != 1)
        rc = -EPIPE;
    return rc;
}

static bool session(Identity *id, const char *repo, const char *url, const char *stun) {
    int pc = -1, dc = -1, fd = -1;
    rtcWsConfiguration web = {.connectionTimeoutMs = 8000, .maxMessageSize = SIGNAL_LIMIT};
    int ws = rtcCreateWebSocketEx(url, &web);
    Challenges c;
    if (ws < 0 || !wait_open(ws, now() + 10000) || !introduce(ws, id, &c))
        goto done;

    const char *servers[2];
    int count = 0;
    if (stun && !relay_only)
        servers[count++] = stun;
    if (turn[0])
        servers[count++] = turn;
    rtcConfiguration cfg = {.disableAutoNegotiation = true,
                            .maxMessageSize = CHUNK,
                            .iceServers = count ? servers : NULL,
                            .iceServersCount = count,
                            .iceTransportPolicy = relay_only ? RTC_TRANSPORT_POLICY_RELAY
                                                             : RTC_TRANSPORT_POLICY_ALL};
    atomic_store(&gathered, -1);
    pc = rtcCreatePeerConnection(&cfg);
    if (pc < 0 || rtcSetGatheringStateChangeCallback(pc, gathering) < 0)
        goto done;
    rtcDataChannelInit channel = {.negotiated = true, .manualStream = true, .stream = 0};
    dc = rtcCreateDataChannelEx(pc, "gitrope/am/1", &channel);
    if (dc < 0)
        goto done;
    int64_t deadline = now() + 23000;
    if (!id->offer && !accept_description(ws, pc, id, &c, deadline))
        goto done;
    if (!describe(ws, pc, id, &c, deadline))
        goto done;
    if (id->offer && !accept_description(ws, pc, id, &c, deadline))
        goto done;
    bool relayed = false;
    if (!wait_open(dc, now() + 15000) || !accepted_pair(pc, &relayed))
        goto done;
    rtcDeleteWebSocket(ws);
    ws = -1;
    bool dial = id->offer;
    if (pairing && !approved && !admit(dc, id, &c)) {
        fprintf(stderr, "rtc: invitation declined, incompatible or expired\n");
        if (pair.guest || rejected)
            stopping = 1;
        else {
            EVP_PKEY_free(pinned.remote);
            pinned.remote = NULL;
        }
        goto done;
    }
    deadline = now() + 10000;
    do {
        fd = local_socket(repo, dial);
        if (fd >= 0 || !pairing)
            break;
        poll(NULL, 0, 50);
    } while (!stopping && now() < deadline);
    if (fd < 0) {
        fprintf(stderr, "rtc: start gitrope antimatter for this repository first\n");
        goto done;
    }
    fprintf(stderr, "rtc: authenticated %s channel open\n", relayed ? "relayed" : "direct");
    if (background >= 0)
        bg_put(background, "route", relayed ? "relay" : "direct");
    pump(fd, dc);
    if (background >= 0)
        unlinkat(background, "route", 0);
done:
    if (fd >= 0)
        close(fd);
    if (ws >= 0)
        rtcDeleteWebSocket(ws);
    if (dc >= 0)
        rtcDeleteDataChannel(dc);
    if (pc >= 0)
        rtcDeletePeerConnection(pc);
    return fd >= 0;
}
static bool valid_url(const char *url) {
    if (!strncmp(url, "wss://", 6))
        return url[6] != 0;
    const char *local[] = {"ws://127.0.0.1:", "ws://localhost:", "ws://[::1]:"};
    for (size_t i = 0; i < sizeof(local) / sizeof(*local); i++) {
        size_t prefix = strlen(local[i]);
        if (strncmp(url, local[i], prefix))
            continue;
        const char *port = url + prefix;
        size_t digits = strspn(port, "0123456789");
        return digits > 0 && digits <= 5 && (!port[digits] || port[digits] == '/');
    }
    return false;
}
int main(int argc, char **argv) {
    pairing = argc >= 2 && !strcmp(argv[1], "pair");
    bool show = argc == 3 && !strcmp(argv[1], "id");
    if (!show &&
        !((argc == 5 || argc == 6) && (pairing || !strcmp(argv[1], "connect")) &&
          valid_url(argv[4]) && (argc == 5 || (!strncmp(argv[5], "stun:", 5) && argv[5][5])))) {
        fputs("usage: gitrope-rtc id REPO.git\n"
              "       gitrope-rtc connect REPO.git PEER_PUBLIC_KEY WSS_URL [stun:HOST:PORT]\n",
              stderr);
        return 2;
    }
    if (!show && !relay_config()) {
        fputs("rtc: invalid COLLAB_TURN_FILE or COLLAB_RELAY_ONLY\n", stderr);
        return 2;
    }
    Identity id = {0};
#ifdef __APPLE__
    if (pairing && watch_parent())
        return 1;
#endif
    int rc = pairing ? prepare(&id, argv[2]) : identity_load(&id, argv[2]);
    if (!rc && !show && !pairing)
        rc = identity_pin(&id, argv[3]);
    if (rc)
        fprintf(stderr, "rtc: identity: %s\n", strerror(-rc));
    else if (show) {
        for (size_t i = 0; i < KEY_BYTES; i++)
            printf("%02x", id.pub[i]);
        putchar('\n');
    } else {
        signal(SIGTERM, stop);
        signal(SIGINT, stop);
        signal(SIGPIPE, SIG_IGN);
#ifdef __APPLE__
        int fds[2];
        if (mac_pipe(fds)) {
            rc = -errno;
            goto done;
        }
        wake_fd = fds[0];
        wake_writer = fds[1];
#else
        wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (wake_fd < 0) {
            rc = -errno;
            perror("eventfd");
            goto done;
        }
#endif
        rtcInitLogger(RTC_LOG_ERROR, NULL);
        rtcPreload();
        int delay = 1;
        while (!stopping && !expired()) {
            bool opened = session(&id, argv[2], argv[4], argc == 6 ? argv[5] : NULL);
            if (stopping || expired())
                break;
            if (opened)
                delay = 1;
            fprintf(stderr, "rtc: %s, retry in %d s\n",
                    opened ? "channel closed" : "setup failed", delay);
            for (int i = 0; i < 10 * delay && !stopping && !expired(); i++)
                poll(NULL, 0, 100);
            if (delay < 8)
                delay *= 2;
        }
        if (expired())
            fprintf(stderr, "rtc: invitation expired\n");
        rtcCleanup();
        close(wake_fd);
#ifdef __APPLE__
        close(wake_writer);
#endif
    }
done:
    if (background >= 0) {
        unlinkat(background, "invite", 0);
        unlinkat(background, "request", 0);
        unlinkat(background, "route", 0);
    }
    EVP_PKEY_free(pinned.key);
    EVP_PKEY_free(pinned.remote);
    EVP_PKEY_free(id.key);
    EVP_PKEY_free(id.remote);
    return rc != 0;
}
