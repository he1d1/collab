#include "am.h"
#include "bridge.h"
#include "control.h"
#include "project.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#ifndef __APPLE__
#include <sys/signalfd.h>
#endif
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <zlib.h>

enum { FRAME = 16, LEGACY_HELLO = 36, GREETING = 44, ACK_BYTES = 28 };
typedef struct Buffer {
    struct Buffer *next;
    size_t length, offset;
    uint8_t data[];
} Buffer;
typedef struct {
    int fd;
    bool dial, failed, busy, again, legacy;
    bool snapshots, requested, tried;
    git_oid checkpoint;
    unsigned version;
    uint64_t nonce, peer;
    git_oid remote, wanted, tip;
    uint8_t header[FRAME], *body;
    size_t received, queued;
    Buffer *head, *tail;
    int64_t last_read, last_write;
} Link;
typedef struct {
    const char *repo;
    git_repository *git;
    int dir;
    Ledger ledger;
    Link links[AM_LINKS];
    uint32_t active;
    Waves acks;
    Export view;
    git_oid operations, topology, snapshot;
    uint8_t *vector;
    size_t length;
    int64_t now, retry;
    int fatal;
    unsigned version;
    uint32_t fallback;
    bool legacy;
    git_oid compacted;
} Peer;

static int64_t millis(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static uint32_t unpack(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}
static void pack(uint8_t *p, uint32_t v) {
    v = htonl(v);
    memcpy(p, &v, 4);
}

/* One nonblocking FIFO per edge. Slow readers can lose a connection,
 * never silently lose one of the messages on it. */
static void queue(Link *l, enum Message type, const void *p, size_t n) {
    if (l->failed)
        return;
    if (n > PACKET_LIMIT || l->queued + FRAME + n > 2 * PACKET_LIMIT) {
        l->failed = true;
        return;
    }
    Buffer *b = malloc(sizeof(*b) + FRAME + n);
    if (!b) {
        l->failed = true;
        return;
    }
    *b = (Buffer){.length = FRAME + n};
    memcpy(b->data, "GAP1", 4);
    pack(b->data + 4, type);
    pack(b->data + 8, n);
    if (n)
        memcpy(b->data + FRAME, p, n);
    pack(b->data + 12, crc32(crc32(0, b->data, 12), b->data + FRAME, n));
    if (l->tail)
        l->tail->next = b;
    else
        l->head = b;
    l->tail = b;
    l->queued += b->length;
}
static int flush(Link *l, int64_t now) {
    while (l->head) {
        Buffer *b = l->head;
        ssize_t n = send(l->fd, b->data + b->offset, b->length - b->offset, MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return 0;
        if (n <= 0)
            return -EPIPE;
        l->last_write = now;
        b->offset += n;
        if (b->offset != b->length)
            return 0;
        l->queued -= b->length;
        l->head = b->next;
        if (!l->head)
            l->tail = NULL;
        free(b);
    }
    return 0;
}
static void dispose(Link *l) {
    close(l->fd);
    free(l->body);
    while (l->head) {
        Buffer *next = l->head->next;
        free(l->head);
        l->head = next;
    }
    *l = (Link){.fd = -1};
}
static void emit(void *ctx, uint32_t mask, enum Message type, uint64_t id) {
    Peer *p = ctx;
    uint8_t body[ACK_BYTES];
    write64(body, id);
    memcpy(body + 8, p->snapshot.id, 20);
    for (unsigned i = 0; i < AM_LINKS; i++)
        if (mask & (1u << i))
            queue(&p->links[i], type, body, sizeof(body));
}
static void participants(Peer *p) {
    if (git_oid_is_zero(&p->view.header.staged))
        return;
    Participants status = {.self = p->ledger.self,
                           .events = p->view.header.events + p->view.header.pending,
                           .acked = p->acks.acknowledged};
    for (unsigned i = 0; i < AM_LINKS; i++)
        if (p->active & (1u << i))
            status.peers[status.count++] = p->links[i].peer;
    int fd = openat(p->dir, "participants.new",
                    O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC | O_WRONLY, 0600);
    if (fd < 0)
        return;
    bool ok = write(fd, &status, sizeof(status)) == sizeof(status);
    if (!close(fd) && ok)
        renameat(p->dir, "participants.new", p->dir, "participants");
}
static void report(Peer *p) {
    participants(p);
    size_t open = 0, paired = 0;
    for (size_t i = 0; i < p->ledger.count; i++) {
        uint64_t bits = p->ledger.edges[i].broken;
        open += bits == 1 || bits == 2;
        paired += bits == 3;
    }
    printf("peer=%016" PRIx64 " links=%u fissures=%zu paired=%zu component=%s events=%" PRIu64
           " heads=",
           p->ledger.self, (unsigned)__builtin_popcount(p->active), open, paired,
           p->acks.acknowledged ? "acked" : "waiting",
           p->view.header.events + p->view.header.pending);
    for (size_t i = 0; i < p->view.header.tips; i++) {
        char id[33];
        format_id(id, p->view.tips[i]);
        printf("%s%s", i ? "," : "", id);
    }
    putchar('\n');
    fflush(stdout);
}
static int invalidate(Peer *p) {
    uint8_t data[40];
    memcpy(data, p->operations.id, 20);
    memcpy(data + 20, p->topology.id, 20);
    if (git_odb_hash(&p->snapshot, data, sizeof(data), GIT_OBJECT_BLOB) < 0)
        return -EIO;
    p->acks = (Waves){0};
    p->retry = p->now + 100;
    if (p->vector)
        report(p);
    return 0;
}

/* STATUS describes only committed or fdatasync'd operations. An UPDATE
 * itself cannot make a wave eligible. Refresh after the writer accepts it. */
static int refresh(Peer *p) {
    Export x;
    int rc = call_mount(p->repo, STATUS, NULL, &x);
    if (rc)
        return rc;
    if (p->vector && !git_oid_equal(&p->view.header.legacy, &x.header.legacy)) {
        export_free(&x);
        return -ESTALE;
    }
    if (p->git && p->vector && !x.header.joining &&
        (p->view.header.joining || !git_oid_equal(&p->view.header.commit, &x.header.commit))) {
        p->view.header.joining = false;
        p->view.header.commit = x.header.commit;
        for (unsigned i = 0; i < AM_LINKS; i++)
            if (p->active & (1u << i))
                queue(&p->links[i], GIT_TIP, x.header.commit.id, 20);
    }
    size_t count = x.header.size / sizeof(Version);
    size_t n = 20 + count * PROOF_BYTES;
    uint8_t *v = malloc(n);
    if (!v) {
        export_free(&x);
        return -ENOMEM;
    }
    memcpy(v, x.header.legacy.id, 20);
    for (size_t i = 0; i < count; i++)
        version_pack(v + 20 + i * PROOF_BYTES, ((Version *)x.bytes) + i);
    if (p->length == n && !memcmp(p->vector, v, n)) {
        export_free(&x);
        free(v);
        return 0;
    }
    export_free(&p->view);
    p->view = x;
    free(p->vector);
    p->vector = v;
    p->length = n;
    if (git_odb_hash(&p->operations, v, n, GIT_OBJECT_BLOB) < 0)
        return -EIO;
    for (unsigned i = 0; i < AM_LINKS; i++)
        if (p->active & (1u << i))
            queue(&p->links[i], HAVE, p->operations.id, 20);
    return invalidate(p);
}

/* A join can arrive over an alternate path before HELLO, or after
 * a crash between the two endpoint saves. Close our half whenever
 * there is no matching live (or still handshaking) socket. */
static int topology(Peer *p, enum Message type, bool changed) {
    Ledger *g = &p->ledger;
    for (size_t i = 0; i < g->count; i++) {
        Edge *e = &g->edges[i];
        if (e->broken == 3 || (e->a != g->self && e->b != g->self))
            continue;
        bool found = false;
        for (unsigned j = 0; j < AM_LINKS; j++) {
            Link *l = &p->links[j];
            if (l->fd >= 0 && l->nonce == e->nonce) {
                found = true;
                if (e->broken)
                    l->failed = true;
                break;
            }
        }
        uint64_t bit = e->a == g->self ? 1 : 2;
        if (!found && !(e->broken & bit)) {
            e->broken |= bit;
            changed = true;
            type = FISSURE;
        }
    }
    if (!changed)
        return 0;
    int rc = am_save(p->dir, g);
    if (rc)
        return rc;
    size_t n = g->count * EDGE_BYTES;
    uint8_t *data = malloc(n ? n : 1);
    if (!data)
        return -ENOMEM;
    am_encode(data, g);
    if (git_odb_hash(&p->topology, data, n, GIT_OBJECT_BLOB) < 0) {
        free(data);
        return -EIO;
    }
    for (unsigned i = 0; i < AM_LINKS; i++)
        if (p->active & (1u << i))
            queue(&p->links[i], type, data, n);
    free(data);
    return invalidate(p);
}

static void request_page(Peer *p, Link *l) {
    l->busy = true;
    if (l->snapshots && !l->tried &&
        (p->length == 20 || (p->length == 20 + PROOF_BYTES && read64(p->vector + 28) == 1))) {
        l->tried = l->requested = true;
        l->checkpoint = l->remote;
        queue(l, GET_SEED, l->checkpoint.id, 20);
    } else
        queue(l, GET, p->vector + 20, p->length - 20);
}
static int answer(Peer *p, Link *l, const uint8_t *body, size_t n) {
    if (n % PROOF_BYTES || n / PROOF_BYTES > VECTOR_LIMIT / sizeof(Version))
        return -EBADMSG;
    size_t count = n / PROOF_BYTES;
    Version *v = calloc(count ? count : 1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    for (size_t i = 0; i < count; i++)
        version_unpack(&v[i], body + i * PROOF_BYTES);
    Request req = {
        .op = READ_OPS, .legacy = p->view.header.legacy, .size = count * sizeof(Version)};
    Export delta;
    int rc = request_mount(p->repo, req, (uint8_t *)v, &delta);
    free(v);
    if (!rc)
        rc = validate_packet(delta.bytes, delta.header.size, l->version);
    if (!rc)
        queue(l, delta.header.more ? MORE : UPDATE, delta.bytes, delta.header.size);
    export_free(&delta);
    return rc;
}
static void greet(Peer *p, Link *l) {
    uint8_t hello[GREETING];
    write64(hello, p->ledger.self);
    write64(hello + 8, l->dial ? l->nonce : 0);
    memcpy(hello + 16, p->view.header.legacy.id, 20);
    /* New peers exchange a range, never translate fingerprinted records.
     * Old implementations expect exactly 36 bytes and predate GR04. */
    pack(hello + 36, 2);
    /* Level six adds GS01 messages, operation formats still end at GR05.
     * An older peer takes the minimum of the two advertised maxima. */
    pack(hello + 40, p->version);
    queue(l, HELLO, hello, l->legacy ? LEGACY_HELLO : sizeof(hello));
}
static int originate(Peer *p, Link *l) {
    if (getrandom(&l->nonce, 8, 0) != 8 || !l->nonce)
        return -EIO;
    l->dial = true;
    greet(p, l);
    return 0;
}

/* Ref advertisements have a separate lifecycle from operation ACKs.
 * The requester can name only the advertised tip, never an arbitrary
 * object in the sender's database. FIFO delivers rewrites in order. */
static int archive_message(Peer *p, Link *l, enum Message type, const uint8_t *body, size_t n) {
    if (!p->git || n < 20)
        return -EPROTO;
    git_oid id;
    memcpy(id.id, body, 20);
    Header *h = &p->view.header;
    if (type == GIT_TIP && n == 20) {
        git_commit *commit = NULL;
        l->tip = id;
        l->wanted = id;
        if (git_oid_is_zero(&id) || !git_commit_lookup(&commit, p->git, &id)) {
            git_commit_free(commit);
            memset(&l->wanted, 0, sizeof(l->wanted));
            return project_receive(p->git, h->branch, l->peer, &id, NULL, 0);
        }
        uint8_t req[40];
        memcpy(req, id.id, 20);
        memcpy(req + 20, h->commit.id, 20);
        queue(l, GIT_WANT, req, sizeof(req));
        return 0;
    }
    if (type == GIT_WANT && n == 40) {
        if (h->joining || git_oid_is_zero(&id) || !git_oid_equal(&id, &h->commit))
            return 0;
        git_oid known;
        memcpy(known.id, body + 20, 20);
        uint8_t *pack = NULL;
        size_t size = 0;
        int rc = project_archive(p->git, &id, &known, &pack, &size);
        if (!rc)
            queue(l, GIT_PACK, pack, size);
        free(pack);
        if (rc == -EFBIG) {
            fprintf(stderr,
                    "git-collab: Git pack exceeds 128 MiB, fetch the branch with Git\n");
            return 0;
        }
        return rc;
    }
    if (type == GIT_PACK && n > 20) {
        if (git_oid_is_zero(&id) || !git_oid_equal(&id, &l->wanted))
            return 0;
        memset(&l->wanted, 0, sizeof(l->wanted));
        return project_receive(p->git, h->branch, l->peer, &id, body + 20, n - 20);
    }
    return -EPROTO;
}
static int receive(Peer *p, unsigned index, enum Message type, const uint8_t *body, size_t n) {
    Link *l = &p->links[index];
    if (!l->peer) {
        if (type != HELLO || (n != GREETING && n != LEGACY_HELLO))
            return -EPROTO;
        l->legacy = n == LEGACY_HELLO;
        unsigned minimum = l->legacy ? 2 : unpack(body + 36);
        unsigned maximum = l->legacy ? 3 : unpack(body + 40);
        l->version = maximum < p->version ? maximum : p->version;
        if (minimum < 2 || minimum > l->version)
            return -EPROTONOSUPPORT;
        l->snapshots = l->version >= 6;
        if (l->snapshots)
            l->version = 5;
        if (p->git)
            fprintf(stderr, "git-collab: negotiated GR%02u%s\n", l->version,
                    l->legacy ? " (legacy HELLO)" : "");
        if (memcmp(body + 16, p->view.header.legacy.id, 20))
            return -ESTALE;
        uint64_t remote = read64(body), nonce = read64(body + 8);
        if (!remote || remote == p->ledger.self || l->dial != (nonce == 0))
            return -EPROTO;
        if (!l->dial) {
            for (size_t i = 0; i < p->ledger.count; i++)
                if (p->ledger.edges[i].nonce == nonce)
                    return -EPROTO;
            l->nonce = nonce;
            greet(p, l);
        } else {
            for (size_t i = 0; i < p->ledger.count; i++)
                if (p->ledger.edges[i].nonce == l->nonce && p->ledger.edges[i].broken)
                    return -EPROTO;
        }
        uint8_t edge[EDGE_BYTES];
        edge_encode(edge, (Edge){l->nonce, l->dial ? p->ledger.self : remote,
                                 l->dial ? remote : p->ledger.self, 0});
        int rc = am_join(&p->ledger, edge, sizeof(edge));
        if (rc < 0)
            return rc;
        l->peer = remote;
        p->active |= 1u << index;
        p->fatal = topology(p, WELCOME, true);
        queue(l, HAVE, p->operations.id, 20);
        if (p->git && !p->view.header.joining)
            queue(l, GIT_TIP, p->view.header.commit.id, 20);
        return p->fatal;
    }
    switch (type) {
    case GIT_TIP:
    case GIT_WANT:
    case GIT_PACK:
        return archive_message(p, l, type, body, n);
    case WELCOME:
    case FISSURE: {
        int rc = am_join(&p->ledger, body, n);
        if (rc < 0)
            return rc;
        if (rc)
            p->fatal = topology(p, type, true);
        return p->fatal;
    }
    case HAVE:
        if (n != 20)
            return -EBADMSG;
        if (memcmp(body, l->remote.id, 20)) {
            memcpy(l->remote.id, body, 20);
            if (!git_oid_equal(&l->remote, &p->operations)) {
                if (l->busy)
                    l->again = true;
                else
                    request_page(p, l);
            }
        }
        return 0;
    case GET_SEED: {
        if (!l->snapshots || n != 20)
            return -EPROTO;
        Request req = {.op = READ_SEED, .legacy = p->view.header.legacy};
        memcpy(req.tip.id, body, 20);
        Export x;
        int err = request_mount(p->repo, req, NULL, &x);
        if (err)
            queue(l, NO_SEED, body, 20);
        else
            queue(l, SEED, x.bytes, x.header.size);
        export_free(&x);
        return 0;
    }
    case NO_SEED:
    case SEED: {
        if (!l->requested || !l->busy || (type == NO_SEED && n != 20))
            return -EPROTO;
        l->requested = false;
        if (type == SEED) {
            Request req = {.op = APPLY_SEED,
                           .legacy = p->view.header.legacy,
                           .tip = l->checkpoint,
                           .size = n};
            Export x;
            int err = request_mount(p->repo, req, l->body, &x);
            export_free(&x);
            if (err)
                fprintf(stderr,
                        "git-collab: checkpoint unavailable (%s), resuming by operation\n",
                        strerror(-err));
            if ((p->fatal = refresh(p)))
                return p->fatal;
        }
        l->busy = false;
        l->again = false;
        if (!git_oid_equal(&l->remote, &p->operations))
            request_page(p, l);
        return 0;
    }
    case GET:
        return answer(p, l, body, n);
    case MORE:
    case UPDATE: {
        if (!l->busy || l->requested)
            return -EPROTO;
        int valid = validate_packet(body, n, l->version);
        if (valid)
            return valid;
        Request req = {.op = APPLY_OPS, .legacy = p->view.header.legacy, .size = n};
        Export reply;
        int rc = request_mount(p->repo, req, l->body, &reply);
        if (rc)
            return rc;
        if ((p->fatal = refresh(p)))
            return p->fatal;
        l->busy = false;
        if (type == MORE || (l->again && !git_oid_equal(&l->remote, &p->operations)))
            request_page(p, l);
        l->again = false;
        return 0;
    }
    case ACKME:
    case LOCAL:
    case GLOBAL: {
        if (n != ACK_BYTES || !read64(body))
            return -EBADMSG;
        if (memcmp(body + 8, p->snapshot.id, 20))
            return 0;
        bool before = p->acks.acknowledged;
        am_receive(&p->acks, p->now, p->active, 1u << index, type, read64(body), emit, p);
        if (!before && p->acks.acknowledged)
            report(p);
        return 0;
    }
    default:
        return -EPROTO;
    }
}

static int read_frame(Peer *p, unsigned index) {
    Link *l = &p->links[index];
    if (l->received < FRAME) {
        ssize_t k = recv(l->fd, l->header + l->received, FRAME - l->received, 0);
        if (k < 0 && (errno == EAGAIN || errno == EINTR))
            return 0;
        if (k <= 0)
            return -ECONNRESET;
        l->last_read = p->now;
        l->received += k;
        if (l->received < FRAME)
            return 0;
        _Static_assert(sizeof(AM_START) - 1 == FRAME, "adapter preface length");
        if (!l->peer && !l->dial && !memcmp(l->header, AM_START, FRAME)) {
            l->received = 0;
            return originate(p, l);
        }
        uint32_t type = unpack(l->header + 4), n = unpack(l->header + 8);
        uint32_t max = (type == UPDATE || type == MORE || type == GIT_PACK || type == SEED)
                           ? PACKET_LIMIT
                       : type == GIT_WANT                     ? 40
                       : type == GET                          ? VECTOR_LIMIT
                       : (type == WELCOME || type == FISSURE) ? LEDGER_LIMIT
                                                              : GREETING;
        if (memcmp(l->header, "GAP1", 4) || n > max || (!l->peer && type != HELLO))
            return -EPROTO;
        l->body = malloc(n ? n : 1);
        if (!l->body)
            return -ENOMEM;
    }
    size_t n = unpack(l->header + 8);
    if (l->received < FRAME + n) {
        ssize_t k = recv(l->fd, l->body + (l->received - FRAME), FRAME + n - l->received, 0);
        if (k < 0 && (errno == EAGAIN || errno == EINTR))
            return 0;
        if (k <= 0)
            return -ECONNRESET;
        l->last_read = p->now;
        l->received += k;
        if (l->received < FRAME + n)
            return 0;
    }
    if (unpack(l->header + 12) != crc32(crc32(0, l->header, 12), l->body, n))
        return -EBADMSG;
    int rc = receive(p, index, unpack(l->header + 4), l->body, n);
    free(l->body);
    l->body = NULL;
    l->received = 0;
    return rc;
}

static int endpoint(const char *repo, bool server) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
#ifdef __APPLE__
    int error = mac_address(&a, repo, 'a', server);
    if (error)
        return error;
    int fd = mac_socket(1);
#else
    int n = snprintf(a.sun_path, sizeof(a.sun_path), "%s/" AM_SOCKET, repo);
    if (n < 0 || (size_t)n >= sizeof(a.sun_path))
        return -ENAMETOOLONG;
    if (server) {
        struct stat st;
        if (!lstat(a.sun_path, &st)) {
            if (!S_ISSOCK(st.st_mode))
                return -EEXIST;
            if (unlink(a.sun_path))
                return -errno;
        } else if (errno != ENOENT)
            return -errno;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#endif
    if (fd < 0)
        return -errno;
    int rc = server ? bind(fd, (struct sockaddr *)&a, sizeof(a))
                    : connect(fd, (struct sockaddr *)&a, sizeof(a));
    if (!rc && server)
        rc = listen(fd, AM_LINKS);
    if (rc) {
        rc = -errno;
        close(fd);
        return rc;
    }
    return fd;
}
static int attach(Peer *p, unsigned i, int fd, bool dial) {
#ifdef __APPLE__
    if (mac_authorize(fd)) {
#else
    struct ucred cred;
    socklen_t size = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) < 0 || cred.uid != geteuid()) {
#endif
        close(fd);
        return -EACCES;
    }
    Link *l = &p->links[i];
    *l = (Link){.fd = fd, .dial = dial, .last_read = p->now, .last_write = p->now};
    l->legacy = p->legacy || (dial && (p->fallback & (1u << i)));
    if (dial)
        p->fallback &= ~(1u << i);
    if (dial && originate(p, l)) {
        dispose(l);
        return -EIO;
    }
    return 0;
}
static int run_peer(Peer *p, int server, int stop, unsigned count, char **targets) {
    int64_t check = 0, dial = 0;
    int rc = 0;
    p->now = millis();
    TRY(topology(p, WELCOME, true));
    TRY(refresh(p));
    for (;;) {
        p->now = millis();
        if (p->now >= check) {
            TRY(refresh(p));
            /* This ACK is scoped to the current component only. It permits
             * retirement of reconstructible hot data, never archive deletion. */
            if (p->git && !p->view.header.joining && p->acks.acknowledged &&
                !git_oid_equal(&p->compacted, &p->operations)) {
                Request req = {.op = ACK_COMPACT,
                               .legacy = p->view.header.legacy,
                               .size = p->view.header.size};
                Export reply;
                int result = request_mount(p->repo, req, p->view.bytes, &reply);
                if (result && result != -EAGAIN)
                    fprintf(stderr, "git-collab: compact: %s\n", strerror(-result));
                if (result != -EAGAIN)
                    p->compacted = p->operations;
            }
            if (p->view.header.joining && p->acks.acknowledged) {
                for (unsigned i = 0; i < AM_LINKS; i++) {
                    Link *l = &p->links[i];
                    if (!(p->active & (1u << i)) ||
                        !git_oid_equal(&l->tip, &p->view.header.commit))
                        continue;
                    Request req = {.op = ACTIVATE,
                                   .legacy = p->view.header.legacy,
                                   .size = p->view.header.size};
                    Export reply;
                    int result = request_mount(p->repo, req, p->view.bytes, &reply);
                    if (result && result != -EAGAIN)
                        return result;
                    break;
                }
            }
            check = p->now + 100;
        }
        if (p->now >= dial) {
            for (unsigned i = 0; i < count; i++) {
                if (p->links[i].fd >= 0)
                    continue;
                int fd = endpoint(targets[i], false);
                if (fd >= 0)
                    TRY(attach(p, i, fd, true));
                else if (fd != -ENOENT && fd != -ECONNREFUSED && fd != -EAGAIN)
                    return fd;
            }
            dial = p->now + 500;
        }
        if (!p->acks.acknowledged && p->now >= p->retry) {
            uint64_t id;
            if (getrandom(&id, 8, 0) != 8 || !id)
                return -EIO;
            am_receive(&p->acks, p->now, p->active, 0, ACKME, id, emit, p);
            if (p->acks.acknowledged)
                report(p);
            p->retry = p->now + 1000;
        }
        struct pollfd fds[AM_LINKS + 2] = {{server, POLLIN, 0}, {stop, POLLIN, 0}};
        for (unsigned i = 0; i < AM_LINKS; i++) {
            Link *l = &p->links[i];
            if (l->fd < 0) {
                fds[i + 2].fd = -1;
                continue;
            }
            if (p->now - l->last_read > 30000)
                l->failed = true;
            if (l->peer && !l->head && p->now - l->last_write >= 5000)
                queue(l, HAVE, p->operations.id, 20);
            fds[i + 2] = (struct pollfd){l->fd, POLLIN | (l->head ? POLLOUT : 0), 0};
        }
        int k = poll(fds, AM_LINKS + 2, 100);
        if (k < 0 && errno == EINTR)
            continue;
        if (k < 0)
            return -errno;
        if (fds[1].revents) {
#ifdef __APPLE__
            if (signal_stopped(stop))
#else
            struct signalfd_siginfo info;
            if (read(stop, &info, sizeof(info)) != sizeof(info) || info.ssi_signo != SIGUSR1)
#endif
                break;
            check = 0; /* coalesced wakeup, refresh from the durable vector */
        }
        p->now = millis();
        for (unsigned i = 0; i < AM_LINKS; i++) {
            Link *l = &p->links[i];
            if (l->fd < 0)
                continue;
            int flags = fds[i + 2].revents;
            int err = 0;
            if (!l->failed && (flags & POLLIN))
                err = read_frame(p, i);
            if (p->fatal)
                return p->fatal;
            if (!err && !l->failed && (flags & POLLOUT))
                err = flush(l, p->now);
            if (l->failed || err || (flags & (POLLERR | POLLHUP | POLLNVAL))) {
                if (err && err != -ECONNRESET && err != -EPIPE)
                    fprintf(stderr, "antimatter: link %u: %s\n", i, strerror(-err));
                if (err == -EPROTONOSUPPORT)
                    fprintf(stderr, "git-collab: incompatible record format, upgrade the peer "
                                    "before continuing. No record was downgraded.\n");
                if (i < count && !l->peer &&
                    (err == -ECONNRESET || err == -EPIPE || (flags & POLLHUP)))
                    p->fallback ^= 1u << i;
                bool established = l->peer != 0;
                dispose(l);
                p->active &= ~(1u << i);
                TRY(topology(p, FISSURE, established));
            }
        }
        if (fds[0].revents & POLLIN) {
#ifdef __APPLE__
            int fd = mac_accept(server, 1);
#else
            int fd = accept4(server, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#endif
            if (fd < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    continue;
                return -errno;
            }
            unsigned i = count;
            while (i < AM_LINKS && p->links[i].fd >= 0)
                i++;
            if (i == AM_LINKS)
                close(fd);
            else
                attach(p, i, fd, false);
        }
    }
done:
    return rc;
}

int am_command(int argc, char **argv) {
    if (argc - 3 > AM_LINKS)
        return -E2BIG;
#ifdef __APPLE__
    if (!strcmp(argv[1], "agent") && watch_parent())
        return -EIO;
#endif
    Peer p = {.repo = argv[2]};
    for (unsigned i = 0; i < AM_LINKS; i++)
        p.links[i].fd = -1;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &mask, NULL))
        return -errno;
#ifdef __APPLE__
    int stop = signal_pipe(&mask);
#else
    int stop = signalfd(-1, &mask, SFD_CLOEXEC);
#endif
    if (stop < 0)
        return -errno;
    int server = -1, lock = -1, rc = 0;
    p.dir = open(p.repo, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (p.dir < 0) {
        rc = -errno;
        goto done;
    }
    lock = openat(p.dir, "gitrope.am.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    int locked = lock < 0 ? -1 : flock(lock, LOCK_EX | LOCK_NB);
#ifdef __APPLE__
    /* The previous agent can still be unwinding after a writer crash. */
    if (lock >= 0 && !strcmp(argv[1], "agent")) {
        for (int i = 0; locked && errno == EWOULDBLOCK && i < 50; i++) {
            usleep(10000);
            locked = flock(lock, LOCK_EX | LOCK_NB);
        }
    }
#endif
    if (locked) {
        rc = -errno;
        goto done;
    }
    Export initial;
    TRY(call_mount(p.repo, STATUS, NULL, &initial));
    bool project = initial.header.branch[0] != 0;
    git_oid private_key = initial.header.staged;
    export_free(&initial);
    if (!git_oid_is_zero(&private_key)) {
        char name[64];
        snprintf(name, sizeof(name), "collab/%s.git", git_oid_tostr_s(&private_key));
        int store = openat(p.dir, name, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
        if (store < 0) {
            rc = -errno;
            goto done;
        }
        close(p.dir);
        p.dir = store;
    }
    p.version = 5;
    if (project) {
        GIT(git_repository_open(&p.git, p.repo));
        git_config *cfg = NULL;
        GIT(git_repository_config_snapshot(&cfg, p.git));
        int32_t v;
        int old = 0;
        if (!git_config_get_int32(&v, cfg, "collab.recordversion") && v >= 2 && v <= 5)
            p.version = v;
        if (!git_config_get_bool(&old, cfg, "collab.legacyhandshake"))
            p.legacy = old != 0;
        int seed = 1;
        git_config_get_bool(&seed, cfg, "collab.bootstrap");
        if (seed && p.version == 5 && sizeof(size_t) == 8 && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
            p.version = 6;
        git_config_free(cfg);
    }
    TRY(am_load(p.dir, &p.ledger));
    server = endpoint(p.repo, true);
    if (server < 0) {
        rc = server;
        goto done;
    }
    rc = run_peer(&p, server, stop, argc - 3, argv + 3);
    for (unsigned i = 0; i < AM_LINKS; i++)
        if (p.links[i].fd >= 0)
            dispose(&p.links[i]);
    p.active = 0;
    if (!rc)
        rc = topology(&p, FISSURE, false);
#ifdef __APPLE__
    struct sockaddr_un addr = {0};
    if (!mac_address(&addr, p.repo, 'a', 0))
        unlink(addr.sun_path);
#else
    int native = open(p.repo, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (native >= 0) {
        unlinkat(native, AM_SOCKET, 0);
        close(native);
    }
#endif
    close(server);
done:
    if (lock >= 0)
        close(lock);
    if (p.dir >= 0)
        close(p.dir);
    close(stop);
    export_free(&p.view);
    git_repository_free(p.git);
    free(p.ledger.edges);
    free(p.vector);
    return rc;
}
