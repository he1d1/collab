#include "control.h"
#ifdef __APPLE__
#include "fsrpc.h"
#include "fspipe.h"
#endif
#if defined(__APPLE__) && defined(HAVE_FUSE3)
#include "macmount.h"
#endif
#include "project.h"
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#ifndef __APPLE__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* Linux abstract Unix socket: same repository via different paths has the same
 * address. No stale path, symlink or unlink race after an unclean exit. */
static int endpoint(const char *path, bool server) {
    struct stat st;
    if (stat(path, &st) < 0)
        return -errno;
    if (!S_ISDIR(st.st_mode))
        return -ENOTDIR;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
#ifdef __APPLE__
    int err = mac_address(&addr, path, 'c', server);
    if (err)
        return err;
    socklen_t len = sizeof(addr);
    int fd = mac_socket(0);
#else
    int n = snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "git-collab.6.%ju.%ju.%ju",
                     (uintmax_t)geteuid(), (uintmax_t)st.st_dev, (uintmax_t)st.st_ino);
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path) - 1)
        return -ENAMETOOLONG;
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + n;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#endif
    if (fd < 0)
        return -errno;
    int rc = server ? bind(fd, (struct sockaddr *)&addr, len)
                    : connect(fd, (struct sockaddr *)&addr, len);
    if (!rc && server)
        rc = listen(fd, 16);
    if (rc < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    return fd;
}
static int authorize(int fd, int seconds) {
#ifdef __APPLE__
    int err = mac_authorize(fd);
    if (err)
        return err;
#else
    struct ucred cred;
    socklen_t n = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &n) < 0)
        return -errno;
    if (cred.uid != geteuid())
        return -EACCES;
#endif
    struct timeval timeout = {.tv_sec = seconds};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)))
        return -errno;
    return 0;
}
static int transfer(int fd, void *buffer, size_t length, bool sending) {
    char *p = buffer;
    while (length) {
        ssize_t n = sending ? send(fd, p, length, MSG_NOSIGNAL) : recv(fd, p, length, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n ? -errno : -ECONNRESET;
        p += n;
        length -= n;
    }
    return 0;
}

void export_free(Export *x) {
    free(x->heads);
    free(x->tips);
    free(x->bytes);
    *x = (Export){0};
}
int call_mount(const char *path, unsigned op, const git_oid *tip, Export *out) {
    Request req = {.op = op};
    if (tip)
        req.tip = *tip;
    return request_mount(path, req, NULL, out);
}

int request_mount(const char *path, Request req, uint8_t *data, Export *out) {
    *out = (Export){0};
    unsigned op = req.op;
    memcpy(req.magic, "GCL6", 4);
    int fd = endpoint(path, false);
    if (fd < 0)
        return fd;
    int rc = 0;
    TRY(authorize(fd, 60));
    TRY(transfer(fd, &req, sizeof(req), true));
    if (req.size) {
        if (!data || req.size > PACKET_LIMIT) {
            rc = -EINVAL;
            goto done;
        }
        TRY(transfer(fd, data, req.size, true));
    }
    Header *h = &out->header;
    TRY(transfer(fd, h, sizeof(*h), false));
    if (h->error) {
        rc = h->error;
        goto done;
    }
    if (op == APPLY_OPS || op == INTEGRATE ||
        (op >= ATTACH && op != READ_FILE && op != HISTORY && op != READ_SEED))
        goto done;
    if (op == READ_OPS || op == READ_FILE || op == READ_SEED) {
        if ((op == READ_OPS && h->size < 8) || h->size > PACKET_LIMIT) {
            rc = -EPROTO;
            goto done;
        }
    } else {
        if (!h->heads || h->heads > 1000000 || h->tips > 1000000 || h->size > VECTOR_LIMIT ||
            h->size % sizeof(Version) ||
            (op == EXPORT && h->pending && git_oid_is_zero(&h->staged))) {
            rc = -EPROTO;
            goto done;
        }
        out->heads = calloc(h->heads, sizeof(git_oid));
        if (!out->heads) {
            rc = -ENOMEM;
            goto done;
        }
        TRY(transfer(fd, out->heads, h->heads * sizeof(git_oid), false));
        if (h->tips) {
            out->tips = calloc(h->tips, sizeof(Id));
            if (!out->tips) {
                rc = -ENOMEM;
                goto done;
            }
            TRY(transfer(fd, out->tips, h->tips * sizeof(Id), false));
        }
    }
    if (h->size) {
        out->bytes = malloc(h->size);
        if (!out->bytes) {
            rc = -ENOMEM;
            goto done;
        }
        TRY(transfer(fd, out->bytes, h->size, false));
    }
done:
    if (rc)
        export_free(out);
    close(fd);
    return rc;
}

typedef struct {
    uint64_t parent;
    char name[256];
} Entry;
typedef struct {
    Header header;
    git_oid *heads;
    uint8_t *bytes;
    Id *tips;
    Entry *entries;
    SeedImage image;
    size_t used, inodes;
    bool invalidate;
} Reply;

static void release_reply(Reply *r) {
    free(r->heads);
    free(r->tips);
    free(r->bytes);
    free(r->entries);
    image_free(&r->image);
}

static int edit_request(Store *db, const Request *req, const uint8_t *data) {
    if (!req->size || !memchr(data, 0, req->size) || data[0] != '/')
        return -EINVAL;
    const char *path = (const char *)data;
    size_t start = strlen(path) + 1;
    if (start > 4096 || req->size - start > MAX_INSERT)
        return -EFBIG;
    if (!git_oid_is_zero(&req->tip)) {
        git_oid tree;
        int rc = view_tree(db, &tree);
        if (rc)
            return rc;
        if (!git_oid_equal(&req->tip, &tree))
            return -ESTALE;
    }
    struct stat st;
    /* Resolve EOF inside the single writer. A separate stat in the client
     * could leave a stale byte offset when the next peer edit arrives. */
    if (req->offset == UINT64_MAX && !req->remove) {
        int rc = operations.getattr(path, &st, NULL);
        if (rc)
            return rc;
        if (st.st_size > MAX_INSERT || req->size - start > MAX_INSERT - (size_t)st.st_size)
            return -EFBIG;
        return vfs_splice(path, st.st_size, 0, data + start, req->size - start);
    }
    if (req->offset > INT64_MAX)
        return -EINVAL;
    if (!req->offset && !req->remove && operations.getattr(path, &st, NULL) == -ENOENT) {
        int rc = operations.create(path, 0644, NULL);
        if (rc)
            return rc;
    }
    return vfs_splice(path, req->offset, req->remove, data + start, req->size - start);
}

static int read_request(const Request *req, const uint8_t *data, Reply *r) {
    if (!req->size || req->size > 4096 || data[req->size - 1])
        return -EINVAL;
    struct stat st;
    const char *path = (const char *)data;
    int rc = operations.getattr(path, &st, NULL);
    if (rc)
        return rc;
    if (st.st_size > MAX_INSERT)
        return -EFBIG;
    r->bytes = malloc(st.st_size + 1);
    if (!r->bytes)
        return -ENOMEM;
    rc = operations.read(path, (char *)r->bytes, st.st_size, 0, NULL);
    if (rc < 0)
        return rc;
    r->header.size = rc;
    return 0;
}

/* Copy all names before changing the tree. Rejected moves can become
 * effective and collisions can reassign aliases far from the arriving op.
 * Compare by stable slot, including after rollback/restore. */
typedef struct {
    const uint8_t *data;
    size_t size;
} Splices;
static int apply_splices(Store *db, void *ctx) {
    Splices *s = ctx;
    while (s->size) {
        BatchSplice item;
        if (s->size < sizeof(item))
            return -EINVAL;
        memcpy(&item, s->data, sizeof(item));
        s->size -= sizeof(item);
        s->data += sizeof(item);
        size_t len = (size_t)item.path + item.bytes;
        if (!item.path || item.path > 4096 || item.bytes > MAX_INSERT || len > s->size ||
            s->data[item.path - 1] || memchr(s->data, 0, item.path - 1))
            return -EINVAL;
        Request req = {.op = SPLICE, .size = len, .offset = item.offset, .remove = item.remove};
        if (s->data[0] != '/')
            return -EINVAL;
        struct stat st;
        if (operations.getattr((const char *)s->data, &st, NULL) == -ENOENT) {
            int check = project_check_new(db->project, (const char *)s->data + 1, false);
            if (check)
                return check;
        }
        int rc = edit_request(db, &req, s->data);
        if (rc)
            return rc;
        rc = operations.getattr((const char *)s->data, &st, NULL);
        if (rc || st.st_size > MAX_INSERT)
            return rc ? rc : -EFBIG;
        s->size -= len;
        s->data += len;
    }
    return 0;
}
static int run_batch(Store *db, const Request *req, const uint8_t *data, Reply *out) {
    if (req->op == UNDO) {
        Id id = {req->offset, req->remove};
        if (req->size) {
            if (!data || !data[0] || data[req->size - 1] ||
                strlen((const char *)data) + 1 != req->size)
                return -EINVAL;
            int rc = undo_author(db, (const char *)data, &id);
            if (rc)
                return rc;
        }
        out->header.events = id.clock;
        out->header.pending = id.replica;
        return selective_undo(db, id);
    }
    if (!req->size)
        return -EINVAL;
    git_oid live;
    int rc = view_tree(db, &live);
    if (rc)
        return rc;
    if (!git_oid_equal(&live, &req->tip))
        return -ESTALE;
    Splices splices = {data, req->size};
    return txn_run(db, "batch", (Id){0}, apply_splices, &splices);
}

static int ingest(Store *db, const Request *req, const uint8_t *data, Reply *out) {
    const git_oid *tip = &req->tip;
    if (req->op == INTEGRATE) {
        /* A peer can echo a sealed but still unpublished local tip. Its
         * operations are already durable here. Keep the writer's WAL open. */
        Journal *j = db->wal;
        if (j && j->staged.index && git_oid_equal(&j->staged.tip, tip))
            return 0;
        for (size_t i = 0; i < db->heads.count; i++) {
            const git_oid *local = &db->heads.ids[i];
            if (git_oid_equal(local, tip) || git_graph_descendant_of(db->repo, local, tip) == 1)
                return 0;
        }
    }
    /* Only mounted Linux FUSE consumes the before/after name tables. */
    size_t old = out->invalidate ? db->state.count : 0;
    Entry *prior = old ? calloc(old, sizeof(Entry)) : NULL;
    if (old && !prior)
        return -ENOMEM;
    for (size_t i = 1; i < old; i++) {
        Node *n = db->state.nodes[i];
        if (n->parent) {
            prior[i].parent = n->parent->ino;
            strcpy(prior[i].name, n->visible);
        }
    }
    int rc = req->op == INTEGRATE                  ? integrate(db, tip)
             : req->op == BATCH || req->op == UNDO ? run_batch(db, req, data, out)
             : req->op == RESTORE    ? project_restore(db, &req->tip, &req->legacy)
             : req->op == APPLY_SEED ? take_seed(db, tip, data, req->size)
             : req->op == SPLICE     ? edit_request(db, req, data)
                                     : stream_apply(db, data, req->size);
    if (!rc && db->project)
        rc = project_sync(db);
    /* An interrupted multi-frame import may have applied a durable prefix. */
    if (!out->invalidate || (rc && req->op == INTEGRATE)) {
        free(prior);
        return rc;
    }
    out->inodes = db->state.count;
    out->entries = calloc(old + out->inodes, sizeof(Entry));
    if (out->entries) {
        for (size_t i = 1; i < out->inodes; i++) {
            Node *n = db->state.nodes[i];
            size_t parent = n->parent ? n->parent->ino : 0;
            if (i < old && prior[i].parent == parent &&
                (!parent || !strcmp(prior[i].name, n->visible)))
                continue;
            if (i < old && prior[i].parent)
                out->entries[out->used++] = prior[i];
            if (parent) {
                Entry *e = &out->entries[out->used++];
                e->parent = parent;
                strcpy(e->name, n->visible);
            }
        }
    }
    /* With zero TTLs and direct I/O the view remains usable under
     * allocation pressure, even if only inode notices can be delivered. */
    free(prior);
    return rc;
}

static int dispatch(Store *db, const Request *req, const uint8_t *data, Reply *r) {
    if (db->failed)
        return -EIO;
    if (memcmp(req->magic, "GCL6", 4))
        return -EPROTO;
    if (db->project) {
        Project *p = db->project;
        if (req->op == ACK_COMPACT) {
            if (p->joining || !git_oid_equal(&p->scope, &req->legacy) ||
                req->size != db->ops.nwriters * sizeof(Version) ||
                (req->size && memcmp(data, db->ops.writers, req->size)))
                return -EAGAIN;
            if (db->ops.count - db->compacted < maintenance_interval(db->ops.count))
                return 0;
            if (db->job)
                return -EAGAIN;
            db->maintenance = true;
            int err = store_checkpoint(db);
            db->maintenance = false;
            if (err)
                return err;
            if (db->ops.count >= ASYNC_RECORDS)
                return archive_schedule(db);
            return state_archive(db, true);
        }
        if (req->op == ACTIVATE) {
            if (!git_oid_equal(&p->scope, &req->legacy) ||
                req->size != db->ops.nwriters * sizeof(Version) ||
                (req->size && memcmp(data, db->ops.writers, req->size)))
                return -EAGAIN;
            return project_activate(db);
        }
        if (p->joining && (req->op == SPLICE || req->op == READ_FILE || req->op == VIEW ||
                           req->op == BARRIER || req->op == HISTORY || req->op == RESTORE))
            return -EAGAIN;
        if (p->joining && req->op >= CHECKPOINT && req->op != APPLY_SEED)
            return -EAGAIN;
        r->header.joining = p->joining;
        if (req->op == INTEGRATE || req->op == EXPORT)
            return -ENOTSUP;
        if (req->op != STATUS && req->op != STOP) {
            if (req->op == BARRIER || req->op == HISTORY || req->op == RESTORE ||
                req->op == VIEW)
                p->scan_after = 0;
            int err = project_sync(db);
            if (err)
                return err;
        }
        strcpy(r->header.branch, p->branch);
        if (req->op == STATUS) {
            r->header.staged = p->private_key;
            r->header.more = p->connector > 0;
        }
        r->header.base = p->base;
        r->header.commit = p->commit;
        r->header.headless = p->root < 0;
    }
    if (req->op == READ_SEED || req->op == APPLY_SEED) {
        if (!db->project || !git_oid_equal(&req->legacy, &db->project->scope))
            return -ESTALE;
        if (req->op == APPLY_SEED)
            return ingest(db, req, data, r);
        int err = make_seed(db, &req->tip, &r->image);
        if (!err)
            r->header.size = r->image.size;
        return err;
    }
    if ((req->op == RESTORE || req->op == HISTORY) && !db->project)
        return -ENOTSUP;
    if (req->op == CHECKPOINT || req->op == COMPACT) {
        if (!db->project)
            return -ENOTSUP;
        if (db->job) {
            int pending = archive_poll(db, true);
            if (pending < 0)
                return pending;
        }
        db->maintenance = true;
        int err = store_checkpoint(db);
        db->maintenance = false;
        if (err)
            return err;
        size_t moves = db->state.move_count;
        err = state_archive(db, req->op == COMPACT);
        r->header.events = db->cached;
        r->header.pending = moves - db->state.move_count;
        return err;
    }
    if (req->op == RESTORE || req->op == UNDO || req->op == BATCH)
        return db->project ? ingest(db, req, data, r) : -ENOTSUP;
    /* Only checkpoint and capture immutable heads here. The CLI does
       expensive historical replay in its own address space. */
    if (req->op == HISTORY) {
        int err = store_checkpoint(db);
        if (!err)
            err = view_tree(db, &r->header.staged);
        if (err)
            return err;
    }
    if (req->op == STOP)
        return store_checkpoint(db);
    if (req->op == BARRIER)
        return store_checkpoint(db);
    if (req->op == VIEW)
        return view_tree(db, &r->header.staged);
    if (req->op == READ_FILE)
        return read_request(req, data, r);
    if (req->op == INTEGRATE || req->op == SPLICE)
        return ingest(db, req, data, r);
    int rc = op_cursor(db, &r->header.legacy);
    if (rc)
        return rc;
    if (db->project)
        r->header.legacy = db->project->scope;
    if (req->op == READ_OPS || req->op == APPLY_OPS) {
        if (!git_oid_equal(&r->header.legacy, &req->legacy))
            return -ESTALE;
        if (req->op == APPLY_OPS) {
            if (db->project) {
                rc = validate_packet(data, req->size, db->project->record_version);
                if (rc)
                    return rc;
            }
            return ingest(db, req, data, r);
        }
        PacketData packet;
        rc = stream_read(db, (const Version *)data, req->size / sizeof(Version), &packet);
        if (rc)
            return rc;
        r->bytes = packet.data;
        r->header.size = packet.size;
        r->header.more = packet.more;
        return 0;
    }
    if (req->op != STATUS && req->op != EXPORT && req->op != HISTORY)
        return -EINVAL;
    Journal *j = db->wal;
    OpGraph *g = &db->ops;
    if (g->nwriters > VECTOR_LIMIT / sizeof(Version))
        return -EFBIG;
    r->header.heads = db->heads.count;
    r->header.tips = g->ntips;
    r->header.events = db->count;
    r->header.pending = j ? j->count : 0;
    r->header.size = g->nwriters * sizeof(Version);
    r->heads = calloc(db->heads.count, sizeof(git_oid));
    if (!r->heads)
        return -ENOMEM;
    memcpy(r->heads, db->heads.ids, db->heads.count * sizeof(git_oid));
    if (g->ntips) {
        r->tips = calloc(g->ntips, sizeof(Id));
        if (!r->tips)
            return -ENOMEM;
        memcpy(r->tips, g->tips, g->ntips * sizeof(Id));
    }
    if (r->header.size) {
        r->bytes = malloc(r->header.size);
        if (!r->bytes)
            return -ENOMEM;
        memcpy(r->bytes, g->writers, r->header.size);
    }
    if (!rc && j && req->op == EXPORT)
        rc = stage_pending(db, &r->header.staged);
    return rc;
}

/* This worker never accesses the Store. It transfers requests through a
 * local FIFO to the FUSE event loop, then owns the immutable result. */
typedef struct {
    int listener, queue;
#ifdef __APPLE__
    int fs_listener;
    char resource[96];
#endif
    struct fuse_session *session;
    pthread_mutex_t mutex;
#if defined(__APPLE__) && defined(HAVE_FUSE3)
    MacMount mount;
#endif
} Worker;
static void notify(struct fuse_session *se, const Reply *r) {
#if !defined(HAVE_FUSE3) || defined(__APPLE__)
    /* FSKit does not implement invalidation notifications. */
    (void)se;
    (void)r;
#else
    if (!se)
        return;
    for (size_t i = 0; i < r->used; i++) {
        const Entry *e = &r->entries[i];
        int rc = fuse_lowlevel_notify_inval_entry(se, e->parent, e->name, strlen(e->name));
        if (rc && rc != -ENOENT)
            fprintf(stderr, "entry invalidation: %s\n", strerror(-rc));
    }
    /* An edit can preserve size and mtime. Conservatively invalidate all
     * inode slots until the engine tracks exact dirty spans. */
    for (size_t i = 1; i <= r->inodes; i++) {
        int rc = fuse_lowlevel_notify_inval_inode(se, i, 0, 0);
        if (rc && rc != -ENOENT)
            fprintf(stderr, "inode invalidation: %s\n", strerror(-rc));
    }
#endif
}
/* Only this internal message contains a pointer. The socket worker owns
 * the input bytes until the writer replies or shuts its queue down. */
typedef struct {
    Request req;
    uint8_t *data;
    bool filesystem;
} Work;

static void serve(Worker *w, int client) {
    Work work = {0};
    Request *req = &work.req;
    if (authorize(client, 3) || transfer(client, req, sizeof(*req), false))
        return;
    if (memcmp(req->magic, "GCL6", 4))
        return;
    if (req->size) {
        size_t limit = 0;
        switch (req->op) {
        case ACK_COMPACT:
        case ACTIVATE:
        case READ_OPS:
            if (req->size % sizeof(Version))
                return;
            limit = VECTOR_LIMIT;
            break;
        case APPLY_SEED:
        case APPLY_OPS:
            limit = PACKET_LIMIT;
            break;
        case UNDO:
            limit = 128;
            break;
        case BATCH:
            limit = TX_LIMIT;
            break;
        case SPLICE:
            limit = MAX_INSERT + 4096;
            break;
        case ATTACH:
        case READ_FILE:
            limit = 4096;
            break;
        }
        if (req->size > limit)
            return;
        work.data = malloc(req->size);
        if (!work.data)
            return;
        if (transfer(client, work.data, req->size, false))
            goto done;
    }
    Reply r = {0};
    if (transfer(w->queue, &work, sizeof(work), true) ||
        transfer(w->queue, &r, sizeof(r), false))
        goto done;
    pthread_mutex_lock(&w->mutex);
    notify(w->session, &r);
    pthread_mutex_unlock(&w->mutex);
    if (!transfer(client, &r.header, sizeof(r.header), true) && !r.header.error) {
        if (r.heads)
            transfer(client, r.heads, r.header.heads * sizeof(git_oid), true);
        if (r.tips)
            transfer(client, r.tips, r.header.tips * sizeof(Id), true);
        if (r.image.data)
            transfer(client, r.image.data, r.image.size, true);
        else if (r.bytes)
            transfer(client, r.bytes, r.header.size, true);
    }
    release_reply(&r);
done:
    free(work.data);
}
#ifdef __APPLE__
/* Grant FSKit access only to a fresh directory with a file-operation
 * pipe. The extension never needs a path to the checkout or Git store. */
static void fs_close(Worker *w) {
    if (w->fs_listener >= 0) {
        close(w->fs_listener);
        char path[108];
        snprintf(path, sizeof(path), "%s/rpc", w->resource);
        unlink(path);
        rmdir(w->resource);
        w->fs_listener = -1;
    }
}
static int fs_listen(Worker *w) {
    snprintf(w->resource, sizeof(w->resource), "/private/tmp/git-collab-%u/volume.XXXXXX",
             geteuid());
    if (!mkdtemp(w->resource))
        return -errno;
    int dir = open(w->resource, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int fd = -1;
    if (dir >= 0 && !mkfifoat(dir, "rpc", 0600))
        fd = fs_pipe_open(dir, "rpc", O_RDWR);
    int err = errno;
    if (dir >= 0) {
        if (fd < 0)
            unlinkat(dir, "rpc", 0);
        close(dir);
    }
    if (fd < 0) {
        rmdir(w->resource);
        return -err;
    }
    w->fs_listener = fd;
    return 0;
}
static void fs_serve(Worker *w, int fd, int output) {
    FsCall call;
    if (fs_pipe_io(fd, &call, sizeof(call), false, 5000))
        return;
    if (call.version != FS_VERSION || (call.op == FS_WRITE && call.length > FS_CHUNK))
        return;
    Work work = {.filesystem = true};
    size_t extra = call.op == FS_WRITE ? call.length : 0;
    work.req.size = sizeof(call) + extra;
    work.data = malloc(work.req.size);
    if (!work.data)
        return;
    memcpy(work.data, &call, sizeof(call));
    Reply r = {0};
    if (!fs_pipe_io(fd, work.data + sizeof(call), extra, false, 5000) &&
        !transfer(w->queue, &work, sizeof(work), true) &&
        !transfer(w->queue, &r, sizeof(r), false)) {
        FsResult result = {.error = -r.header.error, .bytes = r.header.error ? 0 : r.header.size,
                           .revision = r.header.events};
        if (!fs_pipe_io(output, &result, sizeof(result), true, 5000) && result.bytes)
            fs_pipe_io(output, r.bytes, result.bytes, true, 5000);
        release_reply(&r);
    }
    free(work.data);
}
#endif
static void *worker_loop(void *arg) {
    Worker *w = arg;
#ifdef __APPLE__
    /* A cancelled FSKit request may close the reply pipe early. */
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &blocked, NULL);
#endif
    struct pollfd p[] = {{w->listener, POLLIN, 0}, {w->queue, POLLIN, 0}, {-1, POLLIN, 0}};
    for (;;) {
#ifdef __APPLE__
        p[2].fd = w->fs_listener;
#endif
        int rc = poll(p, 3, -1);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0 || p[1].revents || !((p[0].revents | p[2].revents) & POLLIN))
            break;
#ifdef __APPLE__
        if (p[2].revents & POLLIN) {
            uint64_t ticket;
            if (read(w->fs_listener, &ticket, sizeof(ticket)) == sizeof(ticket)) {
                char in[24], out[24];
                fs_pipe_names(ticket, in, out);
                int dir = open(w->resource, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (dir >= 0) {
                    int input = fs_pipe_open(dir, in, O_RDONLY);
                    int output = fs_pipe_open(dir, out, O_WRONLY);
                    close(dir);
                    if (input >= 0 && output >= 0)
                        fs_serve(w, input, output);
                    if (input >= 0)
                        close(input);
                    if (output >= 0)
                        close(output);
                }
            }
            if (!(p[0].revents & POLLIN))
                continue;
        }
        int fd = mac_accept(w->listener, 0);
#else
        int fd = accept4(w->listener, NULL, NULL, SOCK_CLOEXEC);
#endif
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        serve(w, fd);
        close(fd);
    }
    shutdown(w->queue, SHUT_RDWR);
    return NULL;
}

/* Exactly one writer. The kernel queue and the control queue each receive
 * at most one turn per poll. Slow clients and blocking kernel notifications
 * stay outside the writer and cannot hold up filesystem requests. */
static volatile sig_atomic_t stopping;
static void stop_daemon(int sig) {
    (void)sig;
    stopping = 1;
}
#ifdef __APPLE__
#define MOUNT_OPTIONS "-obackend=fskit,default_permissions,fsname="
#else
#define MOUNT_OPTIONS "-odefault_permissions,fsname="
#endif
static int attach_mount(Store *db, Worker *worker, const Work *work) {
#ifndef HAVE_FUSE3
    (void)db; (void)worker; (void)work;
    return -ENOTSUP;
}
static void detach_mount(Worker *w) { (void)w; }
#else
    if (!db->project || db->project->joining || worker->session)
        return -EBUSY;
#ifdef __APPLE__
    if (db->project->fs_active)
        return -EBUSY;
#endif
    const char *path = (char *)work->data;
    if (!work->req.size || path[0] != '/' || path[work->req.size - 1])
        return -EINVAL;
    size_t len = strlen(path);
    const char *git = git_repository_path(db->project->git);
    const char *tree = git_repository_workdir(db->project->git);
    if (!strncmp(git, path, len) && git[len] == '/')
        return -EINVAL;
    if (!strncmp(path, git, strlen(git)))
        return -EINVAL;
    if (tree && ((!strncmp(path, tree, strlen(tree))) ||
                 (!strncmp(tree, path, len) && tree[len] == '/')))
        return -EINVAL;
    if (len == 1 || strlen(path) != work->req.size - 1)
        return -EINVAL;
    char *args[] = {"git-collab", MOUNT_OPTIONS "git-collab", NULL};
    struct fuse_args a = FUSE_ARGS_INIT(2, args);
    struct fuse_session *se = fuse_session_new(&a, &inode_ops, sizeof(inode_ops), db);
    fuse_opt_free_args(&a);
    if (!se)
        return -EIO;
#ifdef __APPLE__
    int rc = mac_mount_start(&worker->mount, se, path);
#else
    int rc = fuse_session_mount(se, path) < 0 ? -EIO : 0;
#endif
    if (rc) {
        fuse_session_destroy(se);
        return rc;
    }
    pthread_mutex_lock(&worker->mutex);
    worker->session = se;
    pthread_mutex_unlock(&worker->mutex);
    return 0;
}
static void detach_mount(Worker *w) {
    pthread_mutex_lock(&w->mutex);
    if (w->session) {
#ifdef __APPLE__
        mac_mount_stop(&w->mount);
#else
        fuse_session_unmount(w->session);
#endif
        fuse_session_destroy(w->session);
        w->session = NULL;
    }
    pthread_mutex_unlock(&w->mutex);
}
#endif
static int64_t ticks(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}
static int pump(Store *db, Worker *w, int q, pid_t agent) {
#ifndef HAVE_FUSE3
    int mount_fd = -1;
#elif !defined(__APPLE__)
    struct fuse_buf buf = {0};
#endif
    int rc = 0;
    bool busy = false;
    int64_t next = 0, cool = 0;
    size_t advertised = db->ops.count;
    while (!stopping) {
        if (db->ops.backing && ticks() >= cool) {
            op_cool(&db->ops);
            cool = ticks() + 5000;
        }
        if (db->job && archive_poll(db, false) < 0)
            fprintf(stderr,
                    "git-collab: background archive failed, original history retained\n");
        if (db->project && db->project->connector > 0 &&
            waitpid(db->project->connector, NULL, WNOHANG) == db->project->connector) {
            db->project->connector = -1;
            fprintf(stderr, "git-collab: connector stopped, local session still active\n");
        }
        if (agent > 0 && waitpid(agent, NULL, WNOHANG) == agent) {
            rc = -ECHILD;
            break;
        }
#ifdef HAVE_FUSE3
        struct fuse_session *se = w->session;
        if (se && fuse_session_exited(se)) {
            if (!db->project)
                break;
            detach_mount(w);
            continue;
        }
#ifdef __APPLE__
        int mount_fd = se ? w->mount.channel[0] : -1;
#else
        int mount_fd = se ? fuse_session_fd(se) : -1;
#endif
#endif
        if (agent > 0 && advertised != db->ops.count) {
            kill(agent, SIGUSR1);
            advertised = db->ops.count;
        }
        int watch = db->project && db->project->watch && !busy ? db->project->watch - 1 : -1;
        struct pollfd p[] = {
            {mount_fd, POLLIN, 0}, {q, POLLIN, 0}, {watch, POLLIN, 0}};
        int timeout = db->project ? 100 : 500;
#ifdef __APPLE__
        bool sweeping = !busy && db->project && db->project->auditing;
        if (sweeping)
            timeout = 2;
#else
        bool sweeping = false;
#endif
        int ready = poll(p, 3, timeout);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            rc = -errno;
            break;
        }
        if (db->project && (sweeping || ticks() >= next || p[2].revents)) {
            rc = project_sync(db);
            busy = rc == -EAGAIN;
            if (busy)
                rc = 0;
            if (rc)
                break;
            next = ticks() + 150;
        }
#ifdef HAVE_FUSE3
        if (p[0].revents) {
#ifdef __APPLE__
            int n = mac_mount_step(&w->mount);
#else
            int n = fuse_session_receive_buf(se, &buf);
#endif
            if (n == -EINTR)
                continue;
            if (n <= 0) {
                if (db->project) {
                    detach_mount(w);
                    continue;
                }
                rc = n;
                break;
            }
#ifndef __APPLE__
            fuse_session_process_buf(se, &buf);
#endif
        }
#endif
        if (p[1].revents) {
            Work work;
            Reply reply = {0};
#if defined(HAVE_FUSE3) && !defined(__APPLE__)
            reply.invalidate = w->session != NULL;
#endif
            rc = transfer(q, &work, sizeof(work), false);
            if (rc)
                break;
#ifdef __APPLE__
            if (work.filesystem) {
                reply.header.error = w->session ? -EBUSY :
                    fs_dispatch(db, work.data, work.req.size, &reply.bytes, &reply.header.size);
                reply.header.events = db->ops.count + 1;
            } else if (work.req.op == FS_RESOURCE && db->project) {
                if (db->project->joining || w->session)
                    reply.header.error = -EBUSY;
                else if (w->fs_listener < 0)
                    reply.header.error = fs_listen(w);
                if (!reply.header.error)
                    strlcpy(reply.header.branch, w->resource, sizeof(reply.header.branch));
            } else
#endif
            {
                reply.header.error = work.req.op == ATTACH
                                         ? attach_mount(db, w, &work)
                                         : dispatch(db, &work.req, work.data, &reply);
            }
            reply.header.mounted = w->session != NULL;
#ifdef __APPLE__
            if (db->project && db->project->fs_active)
                reply.header.mounted = true;
#endif
            reply.header.busy = busy;
            rc = transfer(q, &reply, sizeof(reply), true);
            if (rc) {
                release_reply(&reply);
                break;
            }
            if (work.req.op == STOP && !reply.header.error)
                break;
        }
    }
#if defined(HAVE_FUSE3) && !defined(__APPLE__)
    free(buf.mem);
#endif
    return rc;
}

static int run_loop(Store *db, struct fuse_session *se, const char *mountpoint) {
    (void)mountpoint;
    int listener =
        endpoint(git_repository_path(db->project ? db->project->git : db->repo), true);
    if (listener < 0)
        return listener;
    int pair[2];
#ifdef __APPLE__
    if (mac_pair(pair) < 0) {
#else
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) {
#endif
        int rc = -errno;
        close(listener);
        return rc;
    }
    Worker w = {.listener = listener, .queue = pair[1], .session = se,
                .mutex = PTHREAD_MUTEX_INITIALIZER};
#if defined(__APPLE__) && defined(HAVE_FUSE3)
    if (se) {
        int err = mac_mount_start(&w.mount, se, mountpoint);
        if (err) {
            close(pair[0]);
            close(pair[1]);
            close(listener);
            return err;
        }
    }
#endif
#ifdef __APPLE__
    w.fs_listener = -1;
#endif
    pid_t agent = -1;
    if (db->project) {
        signal(SIGINT, stop_daemon);
        signal(SIGTERM, stop_daemon);
#ifdef __APPLE__
        char executable[PATH_MAX];
        if (executable_path(executable, sizeof(executable)) < 0) {
            close(pair[0]);
            close(pair[1]);
            close(listener);
            return -ENOENT;
        }
#else
        const char *executable = "/proc/self/exe";
#endif
        pid_t parent = getpid();
        sigset_t blocked, previous;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGUSR1);
        sigprocmask(SIG_BLOCK, &blocked, &previous);
        agent = fork();
        if (agent)
            sigprocmask(SIG_SETMASK, &previous, NULL);
        if (!agent) {
#ifndef __APPLE__
            if (prctl(PR_SET_PDEATHSIG, SIGKILL))
                _exit(1);
#endif
            if (getppid() != parent)
                _exit(1);
            execv(executable, db->project->agent);
            _exit(1);
        }
        if (agent < 0) {
            int err = -errno;
            close(pair[0]);
            close(pair[1]);
            close(listener);
            return err;
        }
    }
#ifdef __APPLE__
    if (db->project)
        mac_watch_start(db->project);
#endif
    pthread_t thread;
    sigset_t mask, original;
    sigfillset(&mask);
    pthread_sigmask(SIG_SETMASK, &mask, &original);
    int rc = pthread_create(&thread, NULL, worker_loop, &w);
    pthread_sigmask(SIG_SETMASK, &original, NULL);
    if (rc)
        rc = -rc;
    else {
        if (db->project && db->project->started)
            db->project->started();
        rc = pump(db, &w, pair[0], agent);
        shutdown(pair[0], SHUT_RDWR);
        pthread_join(thread, NULL);
    }
    if (db->project)
        detach_mount(&w);
#if defined(__APPLE__) && defined(HAVE_FUSE3)
    else if (se)
        mac_mount_stop(&w.mount);
#endif
#ifdef __APPLE__
    fs_close(&w);
#endif
    pthread_mutex_destroy(&w.mutex);
    close(pair[0]);
    close(pair[1]);
#ifdef __APPLE__
    struct sockaddr_un addr = {0};
    socklen_t len = sizeof(addr);
    if (!getsockname(listener, (struct sockaddr *)&addr, &len))
        unlink(addr.sun_path);
#endif
    close(listener);
    if (agent > 0 && rc != -ECHILD) {
        kill(agent, SIGTERM);
        while (waitpid(agent, NULL, 0) < 0 && errno == EINTR) {
        }
    }
    return rc;
}

int live_loop(Store *db, struct fuse_session *se) {
    return run_loop(db, se, NULL);
}

int live_mount(Store *db, const char *path) {
#ifndef HAVE_FUSE3
    (void)db; (void)path;
    return -ENOTSUP;
}
#else
    int rc = store_claim_mount(db);
    if (rc)
        return rc;
    char *argv[] = {"gitrope", MOUNT_OPTIONS "gitrope", NULL};
    struct fuse_args args = FUSE_ARGS_INIT(2, argv);
    struct fuse_session *se = fuse_session_new(&args, &inode_ops, sizeof(inode_ops), db);
    fuse_opt_free_args(&args);
    if (!se)
        return -EIO;
    if (fuse_set_signal_handlers(se) < 0)
        rc = -EIO;
    else {
#ifdef __APPLE__
        rc = run_loop(db, se, path);
#else
        if (fuse_session_mount(se, path) < 0)
            rc = -EIO;
        else {
            rc = live_loop(db, se);
            fuse_session_unmount(se);
        }
#endif
        fuse_remove_signal_handlers(se);
    }
    fuse_session_destroy(se);
    return rc;
}
#endif
