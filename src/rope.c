#include "crdt.h"
#include <sys/mman.h>

/* References are one-based arena offsets. Growth can move either arena
 * without invalidating links. The ID index remains sorted independently
 * of arrival order and of the implicit treap's document order. */
typedef struct Run {
    Id id;
    uint64_t depth;
    uint32_t length, first;
    union {
        uint8_t bytes[8];
        uint8_t *large;
    };
} Run;

typedef struct Span {
    uint32_t run, next, parent, left, right;
    uint32_t start, length;
    unsigned priority : 31, dead : 1;
    size_t weight;
} Span;

static uint8_t *payload(Run *run) {
    return run->length <= sizeof(run->bytes) ? run->bytes : run->large;
}
static void release_run(Run *run) {
    if (run->length > sizeof(run->bytes))
        free(run->large);
}

/* Small files share the normal heap. Use separately releasable mappings
 * for large arrays so a compaction doesn't leave a history-sized heap. */
enum { MAPPED = 16384 };
static void release(void *p, size_t cap, size_t width) {
    if (cap >= MAPPED)
        munmap(p, (cap + 1) * width);
    else
        free(p);
}
static void *resize(void *p, size_t old, size_t n, size_t width) {
    if (!n || n > (PTRDIFF_MAX / width) - 1)
        return NULL;
    size_t len = (n + 1) * width;
    if (old < MAPPED && n < MAPPED)
        return realloc(p, len);
#ifndef __APPLE__
    if (old >= MAPPED && n >= MAPPED) {
        void *q = mremap(p, (old + 1) * width, len, MREMAP_MAYMOVE);
        return q == MAP_FAILED ? NULL : q;
    }
#endif
    void *q = n < MAPPED
                  ? malloc(len)
                  : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED || !q)
        return NULL;
    if (p)
        memcpy(q, p, ((old < n ? old : n) + 1) * width);
    release(p, old, width);
    return q;
}
static size_t grow(size_t n) {
    return n == 0 ? 2 : n > UINT32_MAX / 2 ? UINT32_MAX : 2 * n;
}
static int reserve_runs(Rope *r, size_t n) {
    if (n > UINT32_MAX || n < r->count)
        return -EFBIG;
    uint32_t *order = reallocarray(r->runs, n, sizeof(*order));
    if (!order)
        return -ENOMEM;
    r->runs = order;
    Run *v = resize(r->entries, r->capacity, n, sizeof(*v));
    if (!v)
        return -ENOMEM;
    r->entries = v;
    r->capacity = n;
    return 0;
}
static int reserve_spans(Rope *r, size_t n) {
    if (n > UINT32_MAX || n < r->span_count)
        return -EFBIG;
    Span *v = resize(r->spans, r->span_capacity, n, sizeof(*v));
    if (!v)
        return -ENOMEM;
    r->spans = v;
    r->span_capacity = n;
    return 0;
}
static int new_span(Rope *r, uint32_t *out) {
    if (r->span_count == UINT32_MAX)
        return -EFBIG;
    if (r->span_count == r->span_capacity) {
        int rc = reserve_spans(r, grow(r->span_capacity));
        if (rc)
            return rc;
    }
    *out = ++r->span_count;
    return 0;
}

static size_t weight(const Rope *r, uint32_t s) {
    return s ? r->spans[s].weight : 0;
}
size_t rope_size(const Rope *r) {
    return weight(r, r->root);
}
static void update(Rope *r, uint32_t id) {
    Span *s = &r->spans[id];
    s->weight = weight(r, s->left) + weight(r, s->right) + (s->dead ? 0 : s->length);
}
static void refresh(Rope *r, uint32_t i) {
    for (; i; i = r->spans[i].parent)
        update(r, i);
}
static uint32_t first(const Rope *r, uint32_t i) {
    while (i && r->spans[i].left)
        i = r->spans[i].left;
    return i;
}
static uint32_t successor(const Rope *r, uint32_t i) {
    const Span *v = r->spans;
    if (v[i].right)
        return first(r, v[i].right);
    while (v[i].parent && v[v[i].parent].right == i)
        i = v[i].parent;
    return v[i].parent;
}

static void insert_after(Rope *r, uint32_t prev, uint32_t i) {
    /* Priorities affect only the shape of the local index. */
    Span *v = r->spans;
    v[i].priority = (unsigned)rand();
    if (!prev || v[prev].right) {
        uint32_t next = first(r, prev ? v[prev].right : r->root);
        if (next)
            v[next].left = i;
        else
            r->root = i;
        v[i].parent = next;
    } else {
        v[prev].right = i;
        v[i].parent = prev;
    }
    while (v[i].parent && v[i].priority > v[v[i].parent].priority) {
        uint32_t p = v[i].parent, g = v[p].parent;
        if (!g)
            r->root = i;
        else if (v[g].left == p)
            v[g].left = i;
        else
            v[g].right = i;
        v[i].parent = g;
        if (v[p].left == i) {
            v[p].left = v[i].right;
            if (v[p].left)
                v[v[p].left].parent = p;
            v[i].right = p;
        } else {
            v[p].right = v[i].left;
            if (v[p].right)
                v[v[p].right].parent = p;
            v[i].left = p;
        }
        v[p].parent = i;
        update(r, p);
    }
    refresh(r, i);
}

static uint32_t seek(const Rope *r, size_t *pos) {
    uint32_t i = r->root;
    while (i) {
        Span *s = &r->spans[i];
        size_t left = weight(r, s->left);
        if (*pos < left) {
            i = s->left;
            continue;
        }
        *pos -= left;
        if (!s->dead) {
            if (*pos < s->length)
                return i;
            *pos -= s->length;
        }
        i = s->right;
    }
    return 0;
}

size_t rope_read(const Rope *r, size_t pos, void *buf, size_t len) {
    size_t done = 0;
    for (uint32_t i = seek(r, &pos); i && done < len; i = successor(r, i)) {
        Span *s = &r->spans[i];
        if (s->dead)
            continue;
        size_t n = s->length - pos;
        if (n > len - done)
            n = len - done;
        memcpy((uint8_t *)buf + done, payload(&r->entries[s->run]) + s->start + pos, n);
        done += n;
        pos = 0;
    }
    return done;
}

/* Translate a local splice into stable identifiers before replication.
 * A position beyond EOF is a zero-filled extension, as for pwrite. */
int rope_plan(const Rope *r, size_t pos, size_t remove, const void *data, size_t len, Edit *e) {
    size_t size = rope_size(r), gap = pos > size ? pos - size : 0;
    if (len > MAX_INSERT || gap > MAX_INSERT - len)
        return -EFBIG;
    pos -= gap;
    if (pos) {
        size_t off = pos - 1;
        Span *p = &r->spans[seek(r, &off)];
        e->after = r->entries[p->run].id;
        e->offset = p->start + off + 1;
    }
    size_t capacity = 0;
    for (uint32_t i = seek(r, &pos); i && remove; i = successor(r, i)) {
        Span *s = &r->spans[i];
        if (s->dead)
            continue;
        size_t n = s->length - pos;
        if (n > remove)
            n = remove;
        if (e->count == capacity) {
            capacity = capacity ? capacity * 2 : 8;
            if (capacity > UINT32_MAX)
                return -EFBIG;
            Range *p = reallocarray(e->deleted, capacity, sizeof(*p));
            if (!p)
                return -ENOMEM;
            e->deleted = p;
        }
        e->deleted[e->count++] = (Range){r->entries[s->run].id, s->start + pos, n};
        remove -= n;
        pos = 0;
    }
    e->length = gap + len;
    if (e->length) {
        e->data = calloc(1, e->length);
        if (!e->data)
            return -ENOMEM;
        if (len)
            memcpy(e->data + gap, data, len);
    }
    return 0;
}

static uint32_t lookup(const Rope *r, Id id) {
    size_t lo = 0, hi = r->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t slot = r->runs[mid];
        int c = compare(id, r->entries[slot].id);
        if (!c)
            return slot;
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return 0;
}
static uint32_t containing(const Rope *r, const Run *run, uint32_t byte) {
    uint32_t i = run->first;
    while (byte >= r->spans[i].start + r->spans[i].length)
        i = r->spans[i].next;
    return i;
}
static int split(Rope *r, uint32_t i, uint32_t boundary) {
    if (boundary == r->spans[i].start + r->spans[i].length)
        return 0;
    uint32_t tail;
    int rc = new_span(r, &tail);
    if (rc)
        return rc;
    Span *s = &r->spans[i];
    r->spans[tail] = (Span){.run = s->run,
                            .dead = s->dead,
                            .start = boundary,
                            .length = s->start + s->length - boundary,
                            .next = s->next};
    s->next = tail;
    s->length = boundary - s->start;
    insert_after(r, i, tail);
    return 0;
}
static int erase(Rope *r, Range d) {
    uint32_t slot = lookup(r, d.run);
    if (!slot)
        return -EINVAL;
    Run *run = &r->entries[slot];
    if (!d.length || d.start >= run->length || d.length > run->length - d.start)
        return -EINVAL;
    uint32_t i = containing(r, run, d.start);
    if (r->spans[i].start < d.start) {
        int rc = split(r, i, d.start);
        if (rc)
            return rc;
        i = r->spans[i].next;
    }
    uint32_t end = d.start + d.length;
    while (i && r->spans[i].start < end) {
        if (r->spans[i].start + r->spans[i].length > end) {
            int rc = split(r, i, end);
            if (rc)
                return rc;
        }
        r->spans[i].dead = true;
        refresh(r, i);
        i = r->spans[i].next;
    }
    return 0;
}

/* In preorder skip higher-ID siblings and their descendants. The
 * continuation of a split run is an implicit lower-ID sibling. */
static uint32_t insertion_point(Rope *r, uint32_t anchor, Id id, uint64_t depth) {
    uint32_t prev = anchor;
    for (uint32_t i = prev ? successor(r, prev) : first(r, r->root); i; i = successor(r, i)) {
        Span *s = &r->spans[i];
        Run *run = &r->entries[s->run];
        uint64_t at = run->depth + s->start;
        if (at < depth || (at == depth && compare(run->id, id) < 0))
            break;
        prev = i;
    }
    return prev;
}

int rope_apply(Rope *r, Id id, const Edit *e) {
    for (uint32_t i = 0; i < e->count; i++) {
        int rc = erase(r, e->deleted[i]);
        if (rc)
            return rc;
    }
    if (!e->length)
        return 0;
    uint32_t anchor = 0;
    uint64_t depth = 0;
    if (!zero(e->after)) {
        uint32_t slot = lookup(r, e->after);
        if (!slot || !e->offset)
            return -EINVAL;
        Run *run = &r->entries[slot];
        if (e->offset > run->length || compare(id, run->id) <= 0)
            return -EINVAL;
        depth = run->depth + e->offset;
        anchor = containing(r, run, e->offset - 1);
        int rc = split(r, anchor, e->offset);
        if (rc)
            return rc;
    } else if (e->offset)
        return -EINVAL;
    if (r->count == UINT32_MAX)
        return -EFBIG;
    if (r->count == r->capacity) {
        int rc = reserve_runs(r, grow(r->capacity));
        if (rc)
            return rc;
    }
    uint32_t slot = r->count + 1;
    Run *run = &r->entries[slot];
    *run = (Run){.id = id, .depth = depth, .length = e->length};
    if (e->length > sizeof(run->bytes)) {
        run->large = malloc(e->length);
        if (!run->large)
            return -ENOMEM;
    }
    int rc = new_span(r, &run->first);
    if (rc) {
        release_run(run);
        return rc;
    }
    memcpy(payload(run), e->data, e->length);
    r->spans[run->first] = (Span){.run = slot, .length = e->length};
    size_t pos = r->count++;
    while (pos && compare(id, r->entries[r->runs[pos - 1]].id) < 0) {
        r->runs[pos] = r->runs[pos - 1];
        pos--;
    }
    r->runs[pos] = slot;
    /* A new maximum precedes every existing sibling. In particular,
     * the span following its anchor can be an orphaned descendant of
     * a retired sibling, so depth alone cannot locate that boundary.
     * Concurrent arrivals expand the pruned history before application. */
    uint32_t prev = pos + 1 == r->count ? anchor : insertion_point(r, anchor, id, depth);
    insert_after(r, prev, run->first);
    return 0;
}

void rope_free(Rope *r) {
    for (size_t i = 1; i <= r->count; i++)
        release_run(&r->entries[i]);
    free(r->runs);
    release(r->entries, r->capacity, sizeof(Run));
    release(r->spans, r->span_capacity, sizeof(Span));
    *r = (Rope){0};
}

/* Run order indexes retain insertion identity. Document order includes
 * tombstones, but their original bytes stay only in the immutable archive. */
int rope_write_cache(FILE *f, const Rope *r) {
    size_t spans = 0;
    for (uint32_t j = first(r, r->root); j; j = successor(r, j))
        spans++;
    if (!fwrite(&r->count, sizeof(size_t), 1, f) || !fwrite(&spans, sizeof(spans), 1, f))
        return -EIO;
    for (size_t i = 0; i < r->count; i++) {
        Run *run = &r->entries[r->runs[i]];
        if (!fwrite(&run->id, sizeof(Id), 1, f) || !fwrite(&run->depth, 8, 1, f) ||
            !fwrite(&run->length, 4, 1, f))
            return -EIO;
    }
    for (uint32_t j = first(r, r->root); j; j = successor(r, j)) {
        Span *s = &r->spans[j];
        if (!fwrite(&r->entries[s->run].id, sizeof(Id), 1, f) || !fwrite(&s->start, 4, 1, f) ||
            !fwrite(&s->length, 4, 1, f) || fputc(s->dead, f) == EOF)
            return -EIO;
        if (!s->dead &&
            fwrite(payload(&r->entries[s->run]) + s->start, 1, s->length, f) != s->length)
            return -EIO;
    }
    return 0;
}
int rope_read_cache(FILE *f, Rope *r, size_t *budget) {
    size_t n, spans;
    if (!fread(&n, sizeof(n), 1, f) || !fread(&spans, sizeof(spans), 1, f) || n > spans ||
        spans > UINT32_MAX || spans > *budget / 25)
        return -EBADMSG;
    if (!n)
        return spans ? -EBADMSG : 0;
    *budget -= spans * 25;
    int rc = reserve_runs(r, n);
    if (rc)
        return rc;
    rc = reserve_spans(r, spans);
    if (rc)
        return rc;
    uint32_t *tails = calloc(n + 1, sizeof(*tails));
    if (!tails)
        return -ENOMEM;
    rc = -EBADMSG;
    for (size_t i = 0; i < n; i++) {
        Run *run = &r->entries[i + 1];
        *run = (Run){0};
        r->runs[r->count++] = i + 1;
        if (!fread(&run->id, sizeof(Id), 1, f) || !fread(&run->depth, 8, 1, f) ||
            !fread(&run->length, 4, 1, f) || !run->length || run->length > MAX_INSERT ||
            (i && compare(r->entries[i].id, run->id) >= 0))
            goto done;
    }
    uint32_t prev = 0;
    for (size_t i = 0; i < spans; i++) {
        Id id;
        uint32_t start, len;
        if (!fread(&id, sizeof(id), 1, f) || !fread(&start, 4, 1, f) || !fread(&len, 4, 1, f))
            goto done;
        int dead = fgetc(f);
        uint32_t slot = lookup(r, id);
        if (!slot || dead < 0 || dead > 1 || !len)
            goto done;
        Run *run = &r->entries[slot];
        uint32_t tail = tails[slot];
        if (start >= run->length || len > run->length - start ||
            start != (tail ? r->spans[tail].start + r->spans[tail].length : 0))
            goto done;
        if (!dead) {
            if (!payload(run)) {
                if (run->length > *budget)
                    goto done;
                *budget -= run->length;
                run->large = calloc(1, run->length);
            }
            if (!payload(run)) {
                rc = -ENOMEM;
                goto done;
            }
            if (fread(payload(run) + start, 1, len, f) != len)
                goto done;
        }
        uint32_t j = ++r->span_count;
        r->spans[j] = (Span){.run = slot, .start = start, .length = len, .dead = dead};
        if (tail)
            r->spans[tail].next = j;
        else
            run->first = j;
        tails[slot] = j;
        insert_after(r, prev, j);
        prev = j;
    }
    for (size_t i = 1; i <= n; i++)
        if (!tails[i] ||
            r->spans[tails[i]].start + r->spans[tails[i]].length != r->entries[i].length)
            goto done;
    rc = 0;
done:
    free(tails);
    return rc;
}

/* Compact both arenas in place. Preserve every span of a partially
 * visible run, including deleted coordinates used by future edits.
 * A late concurrent insertion can recover retired anchors from history. */
size_t rope_retire(Rope *r) {
    if (!r->count)
        return 0;
    if (!rope_size(r)) {
        size_t removed = r->count;
        rope_free(r);
        return removed;
    }
    bool hidden = false;
    for (size_t i = 1; i <= r->span_count; i++)
        if (r->spans[i].dead) {
            hidden = true;
            break;
        }
    if (!hidden)
        return 0;
    uint32_t *runs = calloc(r->count + 1, sizeof(*runs));
    uint32_t *spans = calloc(r->span_count + 1, sizeof(*spans));
    if (!runs || !spans) {
        free(runs);
        free(spans);
        return 0;
    }
    size_t kept = 0, nspan = 0;
    for (size_t i = 1; i <= r->count; i++)
        for (uint32_t j = r->entries[i].first; j; j = r->spans[j].next)
            if (!r->spans[j].dead) {
                runs[i] = ++kept;
                break;
            }
    size_t removed = r->count - kept;
    if (!removed)
        goto done;
    for (size_t i = 1; i <= r->span_count; i++)
        if (runs[r->spans[i].run])
            spans[i] = ++nspan;
    size_t n = 0;
    for (size_t i = 0; i < r->count; i++)
        if (runs[r->runs[i]])
            r->runs[n++] = runs[r->runs[i]];
    for (size_t i = 1; i <= r->count; i++) {
        Run *run = &r->entries[i];
        if (!runs[i]) {
            release_run(run);
            continue;
        }
        run->first = spans[run->first];
        r->entries[runs[i]] = *run;
    }
    /* Thread document order through left before rebuilding the treap. */
    uint32_t head = 0, tail = 0;
    for (uint32_t i = first(r, r->root); i; i = successor(r, i)) {
        if (!spans[i])
            continue;
        if (tail)
            r->spans[tail].left = spans[i];
        else
            head = spans[i];
        tail = i;
    }
    r->spans[tail].left = 0;
    for (size_t i = 1; i <= r->span_count; i++) {
        if (!spans[i])
            continue;
        Span *s = &r->spans[i];
        s->next = spans[s->next];
        s->run = runs[s->run];
        r->spans[spans[i]] = *s;
    }
    r->root = tail = 0;
    while (head) {
        Span *s = &r->spans[head];
        uint32_t next = s->left;
        s->left = s->right = s->parent = 0;
        insert_after(r, tail, head);
        tail = head;
        head = next;
    }
    r->count = kept;
    r->span_count = nspan;
    if (kept <= r->capacity / 2) {
        Run *p = resize(r->entries, r->capacity, kept, sizeof(*p));
        if (p) {
            r->entries = p;
            r->capacity = kept;
            uint32_t *q = reallocarray(r->runs, kept, sizeof(*q));
            if (q)
                r->runs = q;
        }
    }
    if (nspan <= r->span_capacity / 2)
        reserve_spans(r, nspan);
done:
    free(spans);
    free(runs);
    return removed;
}
