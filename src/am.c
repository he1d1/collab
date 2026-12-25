#include "am.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

/* Antimatter's three waves on reliable FIFO streams. The first ACKME
 * selects a parent. A crossing ACKME on a cycle discharges that edge
 * without making it a tree edge. Only children need the global reply. */
void am_receive(Waves *s, int64_t now, uint32_t links, uint32_t from, enum Message type,
                uint64_t id, Emit emit, void *ctx) {
    if (!id || (from & ~links) || (from & (from - 1)))
        return;
    Wave *m = NULL, *slot = NULL;
    for (size_t i = 0; i < AM_WAVES; i++) {
        Wave *w = &s->waves[i];
        if (w->expires <= now)
            slot = w;
        else if (w->id == id) {
            m = w;
            break;
        }
    }
    if (!m) {
        if (type != ACKME || !slot)
            return;
        m = slot;
        *m = (Wave){.id = id, .parent = from, .waiting = links & ~from, .expires = now + 30000};
        if (m->waiting)
            emit(ctx, m->waiting, ACKME, id);
    } else if (m->complete || !from)
        return;
    else if (type == GLOBAL) {
        if (from != m->parent || m->waiting)
            return;
        m->complete = s->acknowledged = true;
        if (m->children)
            emit(ctx, m->children, GLOBAL, id);
        return;
    } else {
        if (!(m->waiting & from) || (type != LOCAL && type != ACKME))
            return;
        m->waiting &= ~from;
        if (type == LOCAL)
            m->children |= from;
    }
    if (m->waiting)
        return;
    if (m->parent)
        emit(ctx, m->parent, LOCAL, id);
    else {
        m->complete = s->acknowledged = true;
        if (m->children)
            emit(ctx, m->children, GLOBAL, id);
    }
}

void edge_encode(uint8_t *p, Edge e) {
    write64(p, e.nonce);
    write64(p + 8, e.a);
    write64(p + 16, e.b);
    write64(p + 24, e.broken);
}
void am_encode(uint8_t *p, const Ledger *l) {
    for (size_t i = 0; i < l->count; i++)
        edge_encode(p + i * EDGE_BYTES, l->edges[i]);
}

/* Sorted union. Broken endpoints only accumulate. A matched pair remains
 * as a tombstone against delayed welcomes from a third partition. */
int am_join(Ledger *l, const uint8_t *p, size_t n) {
    if (n % EDGE_BYTES || n > LEDGER_LIMIT)
        return -EBADMSG;
    size_t count = n / EDGE_BYTES;
    if (!count)
        return 0;
    Edge *result = calloc(l->count + count, sizeof(Edge));
    if (!result)
        return -ENOMEM;
    size_t i = 0, k = 0;
    bool changed = false;
    uint64_t last = 0;
    for (size_t j = 0; j < count; j++, p += EDGE_BYTES) {
        Edge e = {read64(p), read64(p + 8), read64(p + 16), read64(p + 24)};
        if (e.nonce <= last || !e.a || !e.b || e.a == e.b || e.broken > 3)
            goto invalid;
        last = e.nonce;
        while (i < l->count && l->edges[i].nonce < e.nonce)
            result[k++] = l->edges[i++];
        if (i < l->count && l->edges[i].nonce == e.nonce) {
            Edge old = l->edges[i++];
            if (old.a != e.a || old.b != e.b)
                goto invalid;
            e.broken |= old.broken;
            changed |= old.broken != e.broken;
        } else
            changed = true;
        result[k++] = e;
    }
    while (i < l->count)
        result[k++] = l->edges[i++];
    if (k > LEDGER_LIMIT / EDGE_BYTES) {
        free(result);
        return -EFBIG;
    }
    free(l->edges);
    l->edges = result;
    l->count = k;
    return changed;
invalid:
    free(result);
    return -EBADMSG;
}

#define STATE_FILE "gitrope.am"
enum { PREFIX = 16 };
static int file_io(int fd, uint8_t *p, size_t n, bool writing) {
    while (n) {
        ssize_t k = writing ? write(fd, p, n) : read(fd, p, n);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0)
            return k < 0 ? -errno : -EIO;
        n -= k;
        p += k;
    }
    return 0;
}

int am_save(int dir, const Ledger *l) {
    size_t size = PREFIX + EDGE_BYTES * l->count;
    uint8_t *p = malloc(size);
    if (!p)
        return -ENOMEM;
    memcpy(p, "GAM1", 4);
    write64(p + 8, l->self);
    am_encode(p + PREFIX, l);
    uint32_t crc = htonl(crc32(0, p + 8, size - 8));
    memcpy(p + 4, &crc, 4);
    int fd = openat(dir, STATE_FILE ".tmp",
                    O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    int rc = fd < 0 ? -errno : file_io(fd, p, size, true);
    free(p);
    if (!rc && fsync(fd))
        rc = -errno;
    if (fd >= 0 && close(fd) && !rc)
        rc = -errno;
    if (!rc && (renameat(dir, STATE_FILE ".tmp", dir, STATE_FILE) || fsync(dir)))
        rc = -errno;
    return rc;
}

int am_load(int dir, Ledger *l) {
    int fd = openat(dir, STATE_FILE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT)
            return -errno;
        if (getrandom(&l->self, 8, 0) != 8 || !l->self)
            return -EIO;
        return am_save(dir, l);
    }
    struct stat st;
    int rc = 0;
    uint8_t *p = NULL;
    if (fstat(fd, &st)) {
        rc = -errno;
        goto done;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < PREFIX || st.st_size > PREFIX + LEDGER_LIMIT) {
        rc = -EBADMSG;
        goto done;
    }
    size_t size = st.st_size;
    p = malloc(size);
    if (!p) {
        rc = -ENOMEM;
        goto done;
    }
    TRY(file_io(fd, p, size, false));
    uint32_t crc;
    memcpy(&crc, p + 4, 4);
    if (memcmp(p, "GAM1", 4) || ntohl(crc) != crc32(0, p + 8, size - 8) || !read64(p + 8)) {
        rc = -EBADMSG;
        goto done;
    }
    l->self = read64(p + 8);
    TRY(am_join(l, p + PREFIX, size - PREFIX));
    /* A crash loses all live sockets. Never revive an old connection ID. */
    bool changed = false;
    for (size_t i = 0; i < l->count; i++) {
        Edge *e = &l->edges[i];
        uint64_t old = e->broken;
        e->broken |= e->a == l->self ? 1 : e->b == l->self ? 2 : 0;
        changed |= old != e->broken;
    }
    rc = changed ? am_save(dir, l) : 0;
done:
    free(p);
    close(fd);
    return rc;
}
