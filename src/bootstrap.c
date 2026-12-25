#include "am.h"
#include "project.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>

/* GS01 is negotiated only on compatible Linux hosts. The wire payload is
 * a bounded zlib stream of scope, tree, GA01 segments, zero terminator
 * and the pointer-free state image. Never import sender cache indexes,
 * local refs, writer identity, or object paths. */

static int vector_match(Store *db, const git_oid *scope, const git_oid *expected) {
    if (db->ops.nwriters > VECTOR_LIMIT / sizeof(Version))
        return -EFBIG;
    size_t n = 20 + db->ops.nwriters * PROOF_BYTES;
    uint8_t *data = malloc(n);
    if (!data)
        return -ENOMEM;
    memcpy(data, scope->id, 20);
    for (size_t i = 0; i < db->ops.nwriters; i++)
        version_pack(data + 20 + i * PROOF_BYTES, db->ops.writers + i);
    git_oid actual;
    int rc = git_odb_hash(&actual, data, n, GIT_OBJECT_BLOB);
    free(data);
    return rc ? -EIO : git_oid_equal(&actual, expected) ? 0 : -ESTALE;
}

/* Git blob IDs include the raw length in their header. Measure the
 * state with its real serializer, and the log from record lengths only.
 * The daemon serializes writes throughout both passes. */
static CookieResult count_state(void *ctx, const char *data, CookieSize len) {
    (void)data;
    size_t *n = ctx;
    if (*n > MAX_IMAGE || (size_t)len > MAX_IMAGE - *n) {
        *n = MAX_IMAGE + 1;
        return 0;
    }
    *n += len;
    return len;
}

typedef struct {
    Store *db;
    git_oid tree;
} Seed;

/* Preserve GS01 segment boundaries including indivisible large edits. */
static int next_segment(OpGraph *g, size_t *i, size_t *bytes) {
    size_t n = 8; /* outer length and GA01 */
    do {
        op_scan(g, *i);
        Record *r = &g->items[(*i)++];
        if (r->legacy || r->length < PROOF_OFFSET + 20 || r->length > MAX_IMAGE - n - 4)
            return -EFBIG;
        n += 4 + r->length;
    } while (*i < g->count && n < BATCH_BYTES && g->items[*i].length < BATCH_BYTES - n);
    *bytes = n;
    return 0;
}

static int measure(Store *db, size_t *length) {
    size_t n = 44; /* scope, tree and zero terminator */
    for (size_t i = 0; i < db->ops.count;) {
        size_t bytes;
        int rc = next_segment(&db->ops, &i, &bytes);
        if (rc || bytes > MAX_IMAGE - n)
            return -EFBIG;
        n += bytes;
    }
#ifdef __APPLE__
    FILE *f = funopen(&n, NULL, count_state, NULL, NULL);
#else
    FILE *f = fopencookie(&n, "w", (cookie_io_functions_t){.write = count_state});
#endif
    if (!f)
        return -errno;
    int rc = write_state(f, &db->state);
    if (fclose(f) && !rc)
        rc = -EIO;
    *length = n;
    return n > MAX_IMAGE ? -EFBIG : rc;
}

static int emit(FILE *f, void *ctx) {
    Seed *seed = ctx;
    Store *db = seed->db;
    git_blob *cache = NULL;
    int rc = 0;
    if (!fwrite(db->project->scope.id, 20, 1, f) || !fwrite(seed->tree.id, 20, 1, f))
        return -EIO;
    for (size_t i = 0; i < db->ops.count;) {
        size_t first = i, bytes;
        TRY(next_segment(&db->ops, &i, &bytes));
        uint32_t n = htonl(bytes - 4);
        if (!fwrite(&n, 4, 1, f) || !fwrite("GA01", 4, 1, f)) {
            rc = -EIO;
            goto done;
        }
        for (size_t j = first; j < i; j++) {
            Record *r = &db->ops.items[j];
            const uint8_t *data;
            TRY(op_payload(db, r, &cache, &data));
            n = htonl(r->length);
            size_t tail = r->length - PROOF_OFFSET - 20;
            if (!fwrite(&n, 4, 1, f) || !fwrite(data, PROOF_OFFSET, 1, f) ||
                !fwrite((uint8_t[20]){0}, 20, 1, f) ||
                fwrite(data + PROOF_OFFSET + 20, 1, tail, f) != tail) {
                rc = -EIO;
                goto done;
            }
        }
    }
    rc = fwrite((uint8_t[4]){0}, 4, 1, f) ? write_state(f, &db->state) : -EIO;
done:
    git_blob_free(cache);
    return rc;
}

int make_seed(Store *db, const git_oid *expected, SeedImage *out) {
    Project *p = db->project;
    const Version *base = op_writer(db->ops.writers, db->ops.nwriters, 1);
    size_t imported = base ? base->id.clock : 0;
    if (!p || p->joining || p->record_version < 5 || db->ops.count < imported + 64 ||
        db->ops.count > MAX_IMAGE / PROOF_OFFSET || db->state.batching)
        return -EAGAIN;
    int rc = vector_match(db, &p->scope, expected);
    if (rc)
        return rc;
    Seed seed = {.db = db};
    size_t length = 0;
    TRY(view_tree(db, &seed.tree));
    TRY(measure(db, &length));
    rc = image_pack(out, length, emit, &seed);
done:
    op_cool(&db->ops);
    return rc;
}

static uint32_t number(const uint8_t *data) {
    uint32_t n;
    memcpy(&n, data, 4);
    return ntohl(n);
}

static int check_step(Event *e, void *unused) {
    (void)unused;
    if ((e->kind == MOVE || e->kind == CREATE) && !valid_name(e->name))
        return -EBADMSG;
    return 0;
}

static int segment(Store *s, git_treebuilder *log, size_t idx, const uint8_t *data,
                   size_t len) {
    if (len <= 4 || memcmp(data, "GA01", 4))
        return -EBADMSG;
    git_oid oid;
    int rc = 0;
    GIT(git_blob_create_frombuffer(&oid, s->repo, data, len));
    for (size_t pos = 4; pos < len;) {
        if (len - pos < 4)
            return -EBADMSG;
        size_t n = number(data + pos);
        pos += 4;
        if (n > len - pos || n < PROOF_OFFSET + 20 ||
            memcmp(data + pos + PROOF_OFFSET, (uint8_t[20]){0}, 20))
            return -EBADMSG;
        Event e;
        TRY(decode(&e, data + pos, n));
        Record r = {.id = e.id, .blob = oid, .skip = pos, .length = n, .archived = true};
        if (s->ops.count && compare(s->ops.items[s->ops.count - 1].id, e.id) >= 0)
            rc = -EBADMSG;
        else
            rc = e.kind == TXN ? txn_visit(&e, check_step, NULL) : check_step(&e, NULL);
        if (!rc)
            rc = accept_archive(s, r, &e);
        event_free(&e);
        if (rc)
            return rc;
        pos += n;
    }
    char name[48];
    snprintf(name, sizeof(name), "archive-%016zx", idx);
    GIT(git_treebuilder_insert(NULL, log, name, &oid, GIT_FILEMODE_BLOB));
done:
    return rc;
}

static int sort_names(const void *a, const void *b) {
    const Node *x = *(Node *const *)a, *y = *(Node *const *)b;
    size_t i = x->parent ? x->parent->ino : 0, j = y->parent ? y->parent->ino : 0;
    return i == j ? strcmp(x->visible, y->visible) : i < j ? -1 : 1;
}

/* Validate parent chains before any view traversal, including trash.
 * The common import must retain exactly its original inode numbers. */
static int check_state(Store *s, Store *db) {
    State *s0 = &s->state;
    if (!s->ops.count || compare(s0->last, s->ops.items[s->ops.count - 1].id) ||
        s0->count < db->state.count || s0->nodes[0]->parent || !S_ISDIR(s0->nodes[0]->mode))
        return -EBADMSG;
    Node **names = calloc(s0->count, sizeof(*names));
    uint8_t *mark = calloc(s0->count, 1);
    int rc = -EBADMSG;
    size_t n = 0;
    if (!names || !mark) {
        rc = -ENOMEM;
        goto done;
    }
    for (size_t i = 0; i < s0->count; i++) {
        Node *node = s0->nodes[i];
        if ((i && compare(s0->by_id[i - 1]->id, s0->by_id[i]->id) >= 0) ||
            (i < db->state.count && compare(db->state.nodes[i]->id, node->id)) ||
            (node->mode & ~(S_IFMT | 0777)) || (S_ISDIR(node->mode) && node->content.count) ||
            compare(node->id, s0->last) > 0)
            goto done;
        if (node->parent) {
            char alias[64] = LOG_NAME "-";
            format_id(alias + sizeof(LOG_NAME), node->id);
            if (!S_ISDIR(node->parent->mode) || !valid_name(node->name) ||
                (strcmp(node->visible, node->name) && strcmp(node->visible, alias)))
                goto done;
            names[n++] = node;
        }
        Node *cur = node;
        while (cur && !mark[cur->ino - 1]) {
            mark[cur->ino - 1] = 1;
            cur = cur->parent;
        }
        if (cur && mark[cur->ino - 1] == 1)
            goto done;
        for (cur = node; cur && mark[cur->ino - 1] == 1; cur = cur->parent)
            mark[cur->ino - 1] = 2;
    }
    qsort(names, n, sizeof(*names), sort_names);
    for (size_t i = 1; i < n; i++)
        if (!sort_names(names + i - 1, names + i))
            goto done;
    rc = 0;
done:
    free(names);
    free(mark);
    return rc;
}

int take_seed(Store *db, const git_oid *expected, const uint8_t *packet, size_t size) {
    Project *p = db->project;
    if (!p || p->record_version < 5 || db->wal || db->heads.count != 1 ||
        db->ops.nwriters > 1 || (db->ops.nwriters && db->ops.writers[0].id.replica != 1))
        return -EAGAIN;
    FILE *f = NULL;
    size_t n;
    int rc = image_open(&f, &n, packet, size);
    if (rc)
        return rc;
    Store s = {.repo = db->repo, .indexing = true};
    git_treebuilder *log = NULL;
    git_oid actual, tip, scope, tree;
    int fd = -1;
    uint8_t *block = NULL;
    size_t capacity = 0;
    if (!fread(scope.id, 20, 1, f) || !fread(tree.id, 20, 1, f) ||
        !git_oid_equal(&scope, &p->scope)) {
        rc = -EBADMSG;
        goto done;
    }
    GIT(git_treebuilder_new(&log, s.repo, NULL));
    size_t left = n - 40, index = 0;
    for (;;) {
        uint8_t word[4];
        if (left < 4 || !fread(word, 4, 1, f)) {
            rc = -EBADMSG;
            goto done;
        }
        left -= 4;
        size_t len = number(word);
        if (!len)
            break;
        if (len > left || len < 8) {
            rc = -EBADMSG;
            goto done;
        }
        /* A segment larger than the batch target must consist of one
         * indivisible record. Check its framing before growing the buffer. */
        uint8_t header[8];
        if (!fread(header, 8, 1, f) || memcmp(header, "GA01", 4) ||
            (len > BATCH_BYTES && number(header + 4) != len - 8)) {
            rc = -EBADMSG;
            goto done;
        }
        if (len > capacity) {
            uint8_t *next = realloc(block, len);
            if (!next) {
                rc = -ENOMEM;
                goto done;
            }
            block = next;
            capacity = len;
        }
        memcpy(block, header, 8);
        if (fread(block + 8, 1, len - 8, f) != len - 8) {
            rc = -EBADMSG;
            goto done;
        }
        TRY(segment(&s, log, index++, block, len));
        left -= len;
    }
    free(block);
    block = NULL;
    TRY(vector_match(&s, &p->scope, expected));
    const Version *base = op_writer(s.ops.writers, s.ops.nwriters, 1);
    if (s.ops.count <= db->ops.count || !!base != !!db->ops.nwriters ||
        (base && (compare(base->id, db->ops.writers[0].id) ||
                  !git_oid_equal(&base->fingerprint, &db->ops.writers[0].fingerprint)))) {
        rc = -ESTALE;
        goto done;
    }
    TRY(read_state(f, &s.state, n));
    if (fgetc(f) != EOF || ferror(f)) {
        rc = -EBADMSG;
        goto done;
    }
    TRY(check_state(&s, db));
    TRY(view_tree(&s, &actual));
    if (!git_oid_equal(&actual, &tree)) {
        rc = -EBADMSG;
        goto done;
    }
    TRY(archive_finish(s.repo, log, &actual, &tip));
    TRY(project_check(p));
    fd = lock_store(db);
    if (fd < 0) {
        rc = fd;
        goto done;
    }
    TRY(publish_head(db, &tip, "collab: initial checkpoint", true));
    state_free(&db->state);
    op_free(&db->ops);
    db->recent_edit = (Id){0};
    db->ops = s.ops;
    db->state = s.state;
    db->state.pruned = true;
    s.ops = (OpGraph){0};
    s.state = (State){0};
    db->compacted = db->count = db->ops.count;
    int refs = openat(fd, "refs/heads", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (refs < 0 || fsync(refs)) {
        rc = -errno;
        db->failed = true;
    }
    if (refs >= 0)
        close(refs);
    if (!rc && state_archive(db, false))
        fprintf(stderr, "git-collab: initial cache unavailable, archive retained\n");
    if (!rc)
        fprintf(stderr,
                "git-collab: installed checkpoint operations=%zu bytes=%zu replayed=0\n",
                db->count, size);
done:
    if (fd >= 0)
        close(fd);
    if (f)
        fclose(f);
    state_free(&s.state);
    op_free(&s.ops);
    git_treebuilder_free(log);
    free(block);
    return rc;
}
