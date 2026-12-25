#include "internal.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* Disposable, machine-local cache. Git checkpoints + journal are the source
 * of truth. No raw pointers or inode references cross the process boundary. */
typedef struct {
    Id id, mode_version;
    size_t parent;
    uint32_t mode;
    Stamp modified, children;
    char name[256], visible[256];
} DiskNode;
static int by_id(const void *a, const void *b) {
    return compare((*(Node *const *)a)->id, (*(Node *const *)b)->id);
}
int write_state(FILE *f, const State *s) {
    if (!fwrite(&s->count, sizeof(s->count), 1, f) || !fwrite(&s->last, sizeof(Id), 1, f))
        return -EIO;
    for (size_t i = 0; i < s->count; i++) {
        Node *n = s->nodes[i];
        DiskNode d = {.id = n->id,
                      .mode_version = n->mode_version,
                      .parent = n->parent ? n->parent->ino : 0,
                      .mode = n->mode,
                      .modified = n->modified,
                      .children = n->children_changed};
        /* The layout includes alignment padding after mode. */
        memset((char *)&d + offsetof(DiskNode, mode) + sizeof(d.mode), 0,
               offsetof(DiskNode, modified) - offsetof(DiskNode, mode) - sizeof(d.mode));
        strcpy(d.name, n->name);
        strcpy(d.visible, n->visible);
        if (!fwrite(&d, sizeof(d), 1, f))
            return -EIO;
        int rc = rope_write_cache(f, &n->content);
        if (rc)
            return rc;
    }
    return 0;
}
int read_state(FILE *f, State *s, size_t budget) {
    size_t n;
    if (!fread(&n, sizeof(n), 1, f) || !n || n > UINT32_MAX || n > budget / sizeof(DiskNode) ||
        !fread(&s->last, sizeof(Id), 1, f))
        return -EBADMSG;
    s->floor = s->last;
    s->nodes = calloc(n, sizeof(Node *));
    s->by_id = calloc(n, sizeof(Node *));
    size_t *parents = calloc(n, sizeof(size_t));
    int rc = 0;
    if (!s->nodes || !s->by_id || !parents) {
        rc = -ENOMEM;
        goto done;
    }
    s->capacity = n;
    for (size_t i = 0; i < n; i++) {
        DiskNode d;
        if (!fread(&d, sizeof(d), 1, f) || d.parent > n || d.name[255] || d.visible[255] ||
            (i == 0) != zero(d.id) || (!S_ISREG(d.mode) && !S_ISDIR(d.mode))) {
            rc = -EBADMSG;
            goto done;
        }
        Node *node = calloc(1, sizeof(Node));
        if (!node) {
            rc = -ENOMEM;
            goto done;
        }
        s->nodes[i] = s->by_id[i] = node;
        s->count++;
        node->id = d.id;
        node->mode_version = d.mode_version;
        node->ino = i + 1;
        node->mode = d.mode;
        node->modified = d.modified;
        node->children_changed = d.children;
        strcpy(node->name, d.name);
        strcpy(node->visible, d.visible);
        parents[i] = d.parent;
        TRY(rope_read_cache(f, &node->content, &budget));
    }
    for (size_t i = 0; i < n; i++)
        if (parents[i])
            s->nodes[i]->parent = s->nodes[parents[i] - 1];
    qsort(s->by_id, n, sizeof(Node *), by_id);
done:
    free(parents);
    if (rc) {
        state_free(s);
        *s = (State){0};
    }
    return rc;
}
int copy_state(State *out, const State *s) {
    char *bytes = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&bytes, &len);
    if (!f)
        return -errno;
    int rc = write_state(f, s);
    if (fclose(f))
        rc = -EIO;
    if (!rc) {
        f = fmemopen(bytes, len, "rb");
        if (!f)
            rc = -errno;
        else {
            rc = read_state(f, out, SIZE_MAX);
            out->pruned = s->pruned;
            fclose(f);
        }
    }
    free(bytes);
    return rc;
}

/* A late structural operation may need the discarded undo stack. Rebuild
 * before insertion, keeping open FUSE handle numbers and batching status. */
int expand_state(Store *db) {
    State old = {0};
    int rc = rebuild(db, &old, db->ops.count, NULL, (Id){0}, false);
    if (rc)
        goto done;
    if (db->state.count != old.count) {
        rc = -EBADMSG;
        goto done;
    }
    for (size_t i = 0; i < old.count; i++) {
        Node *node = find_id(&old, db->state.nodes[i]->id);
        if (!node) {
            rc = -EBADMSG;
            goto done;
        }
        node->ino = i + 1;
        old.nodes[i] = node;
    }
    old.batching = db->state.batching;
    state_free(&db->state);
    db->state = old;
    old = (State){0};
done:
    state_free(&old);
    return rc;
}

#define CACHE_MAGIC "GCS3"
enum { RETAIN = 8 };
typedef struct {
    char magic[4];
    uint32_t record, node, version;
    size_t bytes;
    git_oid digest;
} Envelope;
typedef struct {
    git_oid tip;
    size_t count, ntips, nwriters, pruned;
} Index;
typedef struct {
    size_t count;
    git_oid tip;
    char name[96];
} Candidate;

static int candidates(git_repository *repo, Candidate top[RETAIN], bool trim) {
    DIR *dir = opendir(git_repository_path(repo));
    if (!dir)
        return 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        Candidate c = {0};
        char hex[41], extra;
        if (sscanf(entry->d_name, "state-%zu-%40[0-9a-f]%c", &c.count, hex, &extra) != 2 ||
            strlen(hex) != 40 || git_oid_fromstr(&c.tip, hex) || !c.count)
            continue;
        snprintf(c.name, sizeof(c.name), "state-%zu-%s", c.count, hex);
        if (strcmp(c.name, entry->d_name))
            continue;
        for (int i = 0; i < RETAIN; i++)
            if (c.count > top[i].count) {
                Candidate tmp = top[i];
                top[i] = c;
                c = tmp;
            }
        if (trim && c.count)
            unlinkat(dirfd(dir), c.name, 0);
    }
    closedir(dir);
    return top[0].count != 0;
}

/* GCS4 keeps the sorted records in independently compressed blocks
 * following the metadata stream. Ordered block digests are themselves
 * covered by the metadata digest. Small caches still use GCS3. */
static size_t block_size(size_t count, size_t i) {
    size_t n = count - i;
    return (n < INDEX_BLOCK ? n : INDEX_BLOCK) * sizeof(Record);
}

static int block_hashes(FILE *f, OpGraph *g) {
    for (size_t i = 0; i < g->count; i += INDEX_BLOCK) {
        git_oid digest;
        if (git_odb_hash(&digest, g->items + i, block_size(g->count, i), GIT_OBJECT_BLOB) ||
            !fwrite(&digest, sizeof(digest), 1, f))
            return -EIO;
        op_drop_block(g, i);
    }
    return 0;
}

static int record_blocks(int fd, OpGraph *g, size_t count, FILE *hashes) {
    uLong max = compressBound(INDEX_BLOCK * sizeof(Record));
    uint8_t *buf = malloc(max);
    if (!buf)
        return -ENOMEM;
    int rc = 0;
    for (size_t i = 0; i < count; i += INDEX_BLOCK) {
        uLongf bytes = block_size(count, i), size = max;
        uint8_t *data = (uint8_t *)(g->items + i);
        if (hashes) {
            git_oid want, got;
            if (!fread(&want, sizeof(want), 1, hashes) ||
                read(fd, &size, sizeof(size)) != sizeof(size) || !size || size > max ||
                read(fd, buf, size) != (ssize_t)size) {
                rc = -EBADMSG;
                break;
            }
            uLong used = size;
            if (uncompress2(data, &bytes, buf, &used) != Z_OK || used != size ||
                bytes != block_size(count, i) ||
                git_odb_hash(&got, data, bytes, GIT_OBJECT_BLOB) ||
                !git_oid_equal(&got, &want)) {
                rc = -EBADMSG;
                break;
            }
        } else if (compress2(buf, &size, data, bytes, 1) != Z_OK ||
                   write(fd, &size, sizeof(size)) != sizeof(size) ||
                   write(fd, buf, size) != (ssize_t)size) {
            rc = -EIO;
            break;
        }
        op_drop_block(g, i);
    }
    free(buf);
    return rc;
}

static int write_cache(Store *db) {
    int rc = 0;
    char *data = NULL, *path = NULL, *tmp = NULL;
    uint8_t *z = NULL;
    size_t n = 0;
    FILE *f = open_memstream(&data, &n);
    if (!f)
        return -errno;
    OpGraph *g = &db->ops;
    Index ix = {.tip = db->heads.ids[0],
                .count = g->count,
                .pruned = db->state.pruned,
                .ntips = g->ntips,
                .nwriters = g->nwriters};
    bool blocked = ix.count >= INDEX_BLOCK;
    if (!fwrite(&ix, sizeof(ix), 1, f) ||
        (blocked ? block_hashes(f, g) != 0
                 : fwrite(g->items, sizeof(Record), ix.count, f) != ix.count) ||
        fwrite(g->tips, sizeof(Id), ix.ntips, f) != ix.ntips ||
        fwrite(g->writers, sizeof(Version), ix.nwriters, f) != ix.nwriters)
        rc = -EIO;
    if (!rc)
        rc = write_state(f, &db->state);
    if (fclose(f))
        rc = -EIO;
    if (rc)
        goto done;
    Envelope h = {.magic = {0},
                  .record = sizeof(Record),
                  .node = sizeof(DiskNode),
                  .version = sizeof(Version),
                  .bytes = n};
    memcpy(h.magic, blocked ? "GCS4" : CACHE_MAGIC, 4);
    GIT(git_odb_hash(&h.digest, data, n, GIT_OBJECT_BLOB));
    uLongf zn = compressBound(n);
    z = malloc(zn);
    if (!z) {
        rc = -ENOMEM;
        goto done;
    }
    if (compress2(z, &zn, (uint8_t *)data, n, 1) != Z_OK) {
        rc = -EIO;
        goto done;
    }
    if (asprintf(&path, "%sstate-%zu-%s", git_repository_path(db->repo), ix.count,
                 git_oid_tostr_s(&ix.tip)) < 0) {
        path = NULL;
        rc = -ENOMEM;
        goto done;
    }
    if (asprintf(&tmp, "%s.XXXXXX", path) < 0) {
        tmp = NULL;
        rc = -ENOMEM;
        goto done;
    }
    int fd = mkstemp(tmp);
    if (fd < 0) {
        rc = -errno;
        goto done;
    }
    if (write(fd, &h, sizeof(h)) != sizeof(h) ||
        (blocked && write(fd, &zn, sizeof(zn)) != sizeof(zn)) ||
        write(fd, z, zn) != (ssize_t)zn || (blocked && record_blocks(fd, g, ix.count, NULL)) ||
        fdatasync(fd))
        rc = -EIO;
    if (close(fd))
        rc = -EIO;
    if (!rc && rename(tmp, path))
        rc = -errno;
    if (rc)
        unlink(tmp);
    else {
        Candidate top[RETAIN] = {0};
        candidates(db->repo, top, true);
        db->cached = ix.count;
    }
done:
    free(data);
    free(z);
    free(path);
    free(tmp);
    return rc;
}

static int read_cache(Store *db, Candidate *c) {
    Envelope h;
    Index ix;
    git_oid digest;
    char *path = NULL;
    uint8_t *z = NULL, *data = NULL;
    FILE *f = NULL;
    int rc = -EBADMSG;
    if (asprintf(&path, "%s%s", git_repository_path(db->repo), c->name) < 0)
        return -ENOMEM;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    free(path);
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= (off_t)sizeof(h) ||
        read(fd, &h, sizeof(h)) != sizeof(h) ||
        (memcmp(h.magic, CACHE_MAGIC, 4) && memcmp(h.magic, "GCS4", 4)) ||
        h.node != sizeof(DiskNode) || h.record != sizeof(Record) ||
        h.version != sizeof(Version) || h.bytes < sizeof(ix) || h.bytes > UINT32_MAX)
        goto done;
    bool blocked = !memcmp(h.magic, "GCS4", 4);
    uLong n = st.st_size - sizeof(h);
    if (blocked && (read(fd, &n, sizeof(n)) != sizeof(n) || !n || n > (uLong)st.st_size))
        goto done;
    if (n > compressBound(h.bytes))
        goto done;
    z = malloc(n);
    data = malloc(h.bytes);
    if (!z || !data) {
        rc = -ENOMEM;
        goto done;
    }
    uLongf total = h.bytes;
    uLong used = n;
    if (read(fd, z, n) != (ssize_t)n || uncompress2(data, &total, z, &used) != Z_OK ||
        used != n || total != h.bytes || git_odb_hash(&digest, data, total, GIT_OBJECT_BLOB) ||
        !git_oid_equal(&digest, &h.digest))
        goto done;
    f = fmemopen(data, total, "rb");
    if (!f || !fread(&ix, sizeof(ix), 1, f) || !git_oid_equal(&ix.tip, &c->tip) ||
        ix.count != c->count || ix.count > UINT32_MAX / sizeof(Record) ||
        (blocked ? (ix.count + INDEX_BLOCK - 1) / INDEX_BLOCK > total / sizeof(git_oid)
                 : ix.count > total / sizeof(Record)) ||
        !ix.ntips || !ix.nwriters || ix.ntips > ix.count || ix.nwriters > ix.count)
        goto done;
    OpGraph *g = &db->ops;
    if (op_reserve(db, ix.count)) {
        rc = -ENOMEM;
        goto done;
    }
    g->tips = calloc(ix.ntips, sizeof(Id));
    g->writers = calloc(ix.nwriters, sizeof(Version));
    if (!g->items || !g->tips || !g->writers) {
        rc = -ENOMEM;
        goto done;
    }
    if ((blocked
             ? record_blocks(fd, g, ix.count, f) != 0 || lseek(fd, 0, SEEK_CUR) != st.st_size
             : fread(g->items, sizeof(Record), ix.count, f) != ix.count) ||
        fread(g->tips, sizeof(Id), ix.ntips, f) != ix.ntips ||
        fread(g->writers, sizeof(Version), ix.nwriters, f) != ix.nwriters)
        goto done;
    g->count = ix.count;
    g->ntips = g->tip_cap = ix.ntips;
    g->nwriters = g->writer_cap = ix.nwriters;
    g->legacy_dirty = true;
    rc = read_state(f, &db->state, SIZE_MAX);
    db->state.pruned = ix.pruned != 0;
    if (!rc && (ftell(f) != (long)total || compare(db->state.last, g->items[ix.count - 1].id)))
        rc = -EBADMSG;
    if (!rc)
        db->cached = db->count = ix.count;
done:
    if (rc) {
        state_free(&db->state);
        db->state = (State){0};
        op_free(&db->ops);
    }
    if (f)
        fclose(f);
    free(data);
    free(z);
    close(fd);
    return rc;
}

int load_cache(Store *db, const git_oid *heads, size_t n, git_oid *base) {
    if (n != 1)
        return 0;
    Candidate top[RETAIN] = {0};
    if (!candidates(db->repo, top, false))
        return 0;
    for (size_t i = 0; i < RETAIN && top[i].count; i++) {
        Candidate *c = top + i;
        if (!git_oid_equal(heads, &c->tip) &&
            git_graph_descendant_of(db->repo, heads, &c->tip) != 1)
            continue;
        if (read_cache(db, c))
            continue;
        *base = c->tip;
        return 1;
    }
    return 0;
}

/* For a historical cut, only use checkpoints whose complete sorted prefix
 * belongs to the cut. This rejects snapshots on another causal branch. */
int history_cache(Store *db, State *state, const bool *use, size_t limit, size_t *start) {
    Candidate top[RETAIN] = {0};
    candidates(db->repo, top, false);
    for (size_t i = 0; i < RETAIN && top[i].count; i++) {
        Candidate *c = top + i;
        if (c->count > limit)
            continue;
        Store prior = {.repo = db->repo};
        if (read_cache(&prior, c))
            continue;
        bool valid = true;
        /* A pruned prefix can only serve its sequential descendants.
         * Older concurrent inserts may depend on a discarded anchor. */
        if (prior.state.pruned) {
            size_t tips = prior.ops.ntips;
            Id last = prior.state.last;
            for (size_t j = c->count; j < db->ops.count && valid; j++) {
                op_scan(&db->ops, j);
                Record *r = db->ops.items + j;
                if (use && !use[j])
                    continue;
                valid = tips == 1 && r->parents == 1 && !compare(last, r->parent);
                tips = 1;
                last = r->id;
            }
        }
        for (size_t j = 0; j < c->count; j++) {
            op_scan(&db->ops, j);
            op_scan(&prior.ops, j);
            Record *r = &db->ops.items[j], *s = &prior.ops.items[j];
            if ((use && !use[j]) || compare(r->id, s->id) ||
                !git_oid_equal(&r->fingerprint, &s->fingerprint)) {
                valid = false;
                break;
            }
        }
        for (size_t j = c->count; valid && j < db->ops.count; j++) {
            op_scan(&db->ops, j);
            if ((!use || use[j]) && db->ops.items[j].first <= prior.state.floor.clock)
                valid = false;
        }
        op_free(&prior.ops);
        if (!valid) {
            state_free(&prior.state);
            continue;
        }
        *state = prior.state;
        *start = c->count;
        return 0;
    }
    *start = 0;
    return state_init(state);
}

size_t retire_anchors(State *state) {
    size_t count = 0;
    for (size_t i = 1; i < state->count; i++)
        count += rope_retire(&state->nodes[i]->content);
    state->pruned |= count != 0;
    return count;
}

int state_archive(Store *db, bool compact) {
    if (db->wal || db->heads.count != 1 || db->state.batching)
        return -EBUSY;
    if (!db->ops.count)
        return 0;
    /* The original durable log can restore hidden anchors even if
     * verification fails. Keep the live bytes, inode addresses and
     * visible tree for the independent comparison. */
    size_t runs = compact && db->project ? retire_anchors(&db->state) : 0;
    int rc = compact && db->project ? rewrite_archive(db) : 0;
    if (rc)
        return rc;
    if (!compact)
        return write_cache(db);
    runs += retire_state(&db->state);
    rc = write_cache(db);
    if (!rc && db->project) {
        int err = prune_archive(db);
        if (err)
            fprintf(stderr, "git-collab: deferred loose object cleanup: %s\n", strerror(-err));
        fprintf(stderr, "git-collab: compacted %zu operations, retired %zu rope runs\n",
                db->ops.count, runs);
    }
    return rc;
}

size_t retire_state(State *s) {
    /* Drop only reconstructible state. Keep node addresses and inode
     * numbers, avoiding a full serialize/deserialize cycle. */

    free(s->moves);
    s->moves = NULL;
    s->applied_moves = s->move_count = s->move_capacity = 0;
    s->floor = s->last;
    for (size_t i = 0; i < s->count; i++) {
        free(s->nodes[i]->cached_blob);
        s->nodes[i]->cached_blob = NULL;
    }
    return retire_anchors(s);
}
