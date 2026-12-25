#include "internal.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

/* The bytes after the Git envelope are identical in the WAL and the commit.
 * GW02 | digest of ordered parent IDs | CRC32 of preceding header bytes
 * followed by length | ~length | CRC32 | versioned operation, all big endian. */
static void put32(uint8_t *p, uint32_t v) {
    v = htonl(v);
    memcpy(p, &v, 4);
}
static uint32_t get32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}

int journal_base(const Frontier *f, uint8_t out[20]) {
    /* This store uses libgit2's default SHA-1 object format. */
    _Static_assert(sizeof(git_oid) == 20, "gitrope requires SHA-1 libgit2");
    git_oid oid;
    if (git_odb_hash(&oid, f->ids, f->count * sizeof(git_oid), GIT_OBJECT_BLOB) < 0)
        return -EIO;
    memcpy(out, oid.id, 20);
    return 0;
}

/* Only an incomplete suffix is recoverable. Length damage cannot silently
 * turn a complete frame into a short one because the complement must match. */
int frame_size(const uint8_t *p, size_t remaining, size_t *payload) {
    if (remaining < FRAME_HEADER)
        return -ENODATA;
    uint32_t len = get32(p);
    if (!len || get32(p + 4) != ~len)
        return -EBADMSG;
    if (len > remaining - FRAME_HEADER)
        return -ENODATA;
    if (get32(p + 8) != crc32(0, p + FRAME_HEADER, len))
        return -EBADMSG;
    *payload = len;
    return 0;
}

int validate_journal(const uint8_t *p, size_t length, bool recover, size_t *valid,
                     size_t *count) {
    *valid = *count = 0;
    if (length < WAL_HEADER)
        return recover ? 0 : -EBADMSG;
    bool causal = !memcmp(p, "GW02", 4);
    if ((!causal && memcmp(p, "GW01", 4)) || get32(p + 24) != crc32(0, p, 24))
        return -EBADMSG;
    size_t pos = WAL_HEADER;
    Id last = {0};
    while (pos < length) {
        size_t len;
        int rc = frame_size(p + pos, length - pos, &len);
        if (recover && rc == -ENODATA)
            break;
        if (rc)
            return rc;
        Id id;
        if (event_id(p + pos + FRAME_HEADER, len, &id))
            return -EBADMSG;
        if (memcmp(p + pos + FRAME_HEADER, causal ? "GR02" : "GR01", 4) &&
            (!causal || (memcmp(p + pos + FRAME_HEADER, "GR03", 4) &&
                         memcmp(p + pos + FRAME_HEADER, "GR04", 4) &&
                         memcmp(p + pos + FRAME_HEADER, "GR05", 4))))
            return -EBADMSG;
        if (!causal && *count && (id.replica != last.replica || id.clock != last.clock + 1))
            return -EBADMSG;
        last = id;
        pos += FRAME_HEADER + len;
        (*count)++;
    }
    if (!*count && !recover)
        return -EBADMSG;
    *valid = pos;
    return 0;
}

/* One allocation owns both descriptors and the buffered copy. The first
 * DELTA_HEADER bytes are filled when preparing a Git commit. */
#define MAX_CAPACITY (SIZE_MAX - sizeof(Journal) - DELTA_HEADER)

static int transfer(int fd, uint8_t *p, size_t len, off_t offset, bool writing) {
    while (len) {
        ssize_t n = writing ? pwrite(fd, p, len, offset) : pread(fd, p, len, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n ? -errno : -EIO;
        offset += n;
        len -= n;
        p += n;
    }
    return 0;
}

void journal_close(Store *db) {
    Journal *j = db->wal;
    if (!j)
        return;
    close(j->fd);
    if (j->dir >= 0)
        close(j->dir);
    free(j->staged.index);
    free(j);
    db->wal = NULL;
}

/* Keep an open duplicate of the same locked directory description until
 * the batch has been published and its WAL synchronously invalidated. */
int journal_open(Store *db, int dir, bool recovery) {
    int fd =
        openat(dir, WAL_FILE, O_RDWR | O_CLOEXEC | O_NOFOLLOW | (recovery ? 0 : O_CREAT), 0600);
    if (fd < 0)
        return recovery && errno == ENOENT ? 0 : -errno;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int rc = -errno;
        close(fd);
        return rc;
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)UINT32_MAX + BATCH_BYTES + FRAME_HEADER) {
        close(fd);
        return -EINVAL;
    }
    if (recovery && !st.st_size) {
        close(fd);
        return 0;
    }
    if (!recovery && st.st_size) {
        close(fd);
        return -ESTALE;
    }
    if ((uint64_t)st.st_size > MAX_CAPACITY) {
        close(fd);
        return -EFBIG;
    }
    size_t capacity = recovery ? (size_t)st.st_size : 4096;
    Journal *j = malloc(sizeof(*j) + DELTA_HEADER + capacity);
    if (!j) {
        close(fd);
        return -ENOMEM;
    }
    db->wal = j;
    *j = (Journal){.fd = fd, .dir = fcntl(dir, F_DUPFD_CLOEXEC, 0), .capacity = capacity};
    int rc = 0;
    if (j->dir < 0) {
        rc = -errno;
        goto done;
    }
    uint8_t *p = j->bytes + DELTA_HEADER;
    if (recovery) {
        TRY(transfer(fd, p, st.st_size, 0, false));
        TRY(validate_journal(p, st.st_size, true, &j->length, &j->count));
        if (!j->count) {
            if (ftruncate(fd, 0) < 0 || fdatasync(fd) < 0)
                rc = -errno;
            journal_close(db);
        }
    } else {
        /* Make the file name durable before acknowledging any operations. */
        if (fsync(dir) < 0) {
            rc = -errno;
            goto done;
        }
        memcpy(p, "GW02", 4);
        TRY(journal_base(&db->heads, p + 4));
        put32(p + 24, crc32(0, p, 24));
    }
done:
    if (rc)
        journal_close(db);
    return rc;
}

int journal_append(Store *db, const Event *e) {
    Journal *j = db->wal;
    if (j->staged.index)
        return -EBUSY; /* A peer may already have published these exact bytes. */
    uint8_t *payload = NULL;
    size_t n;
    int rc = 0;
    TRY(encode(e, &payload, &n));
    if (n > UINT32_MAX) {
        rc = -EFBIG;
        goto done;
    }
    size_t offset = j->length ? j->length : WAL_HEADER;
    if (n > SIZE_MAX - offset - FRAME_HEADER) {
        rc = -EFBIG;
        goto done;
    }
    Record r = {.id = e->id, .skip = DELTA_HEADER + offset + FRAME_HEADER, .length = n};
    GIT(git_odb_hash(&r.fingerprint, payload, n, GIT_OBJECT_BLOB));
    rc = op_check(&db->ops, e, &r.fingerprint);
    if (rc) {
        if (rc > 0)
            rc = 0;
        goto done;
    }
    size_t end = offset + FRAME_HEADER + n;
    if (end > MAX_CAPACITY || end > (uint64_t)UINT32_MAX + BATCH_BYTES + FRAME_HEADER) {
        rc = -EFBIG;
        goto done;
    }
    if (end > j->capacity) {
        size_t cap = 2 * j->capacity;
        if (cap < end || cap > MAX_CAPACITY)
            cap = end;
        Journal *grown = realloc(j, sizeof(*j) + DELTA_HEADER + cap);
        if (!grown) {
            rc = -ENOMEM;
            goto done;
        }
        j = db->wal = grown;
        j->capacity = cap;
    }
    uint8_t *base = j->bytes + DELTA_HEADER;
    uint8_t *p = base + offset;
    put32(p, n);
    put32(p + 4, ~(uint32_t)n);
    put32(p + 8, crc32(0, payload, n));
    memcpy(p + FRAME_HEADER, payload, n);
    /* Deterministic Git import builds a new, unpublished temporary store.
     * Its durable commit is the first visible result. Live operations
     * still sync each acknowledged journal frame, including remote edits. */
    if (!db->seeding) {
        rc = transfer(j->fd, base + j->length, end - j->length, j->length, true);
        if (!rc && fdatasync(j->fd) < 0)
            rc = -errno;
    }
    if (!rc)
        rc = op_accept(db, r, e);
    if (rc) {
        /* A failed apply can have partially modified the in-memory rope.
         * Keep the previous acknowledged prefix and force a clean reload. */
        if (ftruncate(j->fd, j->length) < 0 || fdatasync(j->fd) < 0)
            rc = -EIO;
        db->failed = true;
    } else {
        j->length = end;
        j->count++;
    }
done:
    free(payload);
    return rc;
}

int journal_retire(Store *db) {
    Journal *j = db->wal;
    /* libgit2 fsyncs objects and refs. Also sync the directory containing
     * the published main ref before discarding the only recovery copy. */
    int refs = openat(j->dir, "refs/heads", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (refs < 0)
        return -errno;
    int rc = fsync(refs) < 0 ? -errno : 0;
    close(refs);
    if (rc)
        return rc;
    if (ftruncate(j->fd, 0) < 0 || fdatasync(j->fd) < 0)
        return -errno;
    journal_close(db);
    return 0;
}
