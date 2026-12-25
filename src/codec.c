#include "crdt.h"
#include <stdio.h>

void format_id(char out[33], Id id) {
    snprintf(out, 33, "%016" PRIx64 "%016" PRIx64, id.clock, id.replica);
}

void event_free(Event *e) {
    free(e->parents);
    free(e->edit.deleted);
    free(e->edit.data);
}

/* Versioned, big-endian, no C struct layout or NUL terminators on disk. */
enum { HEADER = 116, RANGE_SIZE = 24 };
static void put(uint8_t **p, uint64_t value, unsigned width) {
    while (width--)
        *(*p)++ = value >> (width * 8);
}
static uint64_t get(const uint8_t **p, unsigned width) {
    uint64_t value = 0;
    while (width--)
        value = (value << 8) | *(*p)++;
    return value;
}
static void put_id(uint8_t **p, Id id) {
    put(p, id.clock, 8);
    put(p, id.replica, 8);
}
static Id get_id(const uint8_t **p) {
    Id id;
    id.clock = get(p, 8);
    id.replica = get(p, 8);
    return id;
}

int encode(const Event *e, uint8_t **out, size_t *size) {
    const Edit *edit = &e->edit;
    size_t n = strlen(e->name);
    uint64_t total = HEADER + n + (uint64_t)edit->count * RANGE_SIZE + edit->length;
    if (e->causal)
        total += 24 + 16ULL * e->parent_count;
    size_t label = strnlen(e->author, sizeof(e->author));
    if (e->authored) {
        if (!e->causal || e->authored < 0 || label == sizeof(e->author))
            return -EINVAL;
        total += 29 + label;
    }
    if (total > SIZE_MAX)
        return -EFBIG;
    *size = total;
    uint8_t *p = *out = malloc(*size);
    if (!p)
        return -ENOMEM;
    memcpy(p,
           e->kind == CANCEL ? "GR05"
           : e->kind == TXN  ? "GR04"
           : e->authored     ? "GR03"
           : e->causal       ? "GR02"
                             : "GR01",
           4);
    p += 4;
    put(&p, e->kind, 4);
    put(&p, e->mode, 4);
    put(&p, e->time, 8);
    put_id(&p, e->id);
    put_id(&p, e->target);
    put_id(&p, e->parent);
    put_id(&p, e->replace);
    put_id(&p, edit->after);
    put(&p, edit->offset, 4);
    put(&p, edit->count, 4);
    put(&p, edit->length, 4);
    put(&p, n, 4);
    if (e->causal) {
        memcpy(p, e->previous, 20);
        p += 20;
        put(&p, e->parent_count, 4);
        for (uint32_t i = 0; i < e->parent_count; i++)
            put_id(&p, e->parents[i]);
    }
    if (e->authored) {
        put(&p, e->authored, 8);
        memcpy(p, e->restore, 20);
        p += 20;
        put(&p, label, 1);
        memcpy(p, e->author, label);
        p += label;
    }
    memcpy(p, e->name, n);
    p += n;
    for (uint32_t i = 0; i < edit->count; i++) {
        Range d = edit->deleted[i];
        put_id(&p, d.run);
        put(&p, d.start, 4);
        put(&p, d.length, 4);
    }
    if (edit->length)
        memcpy(p, edit->data, edit->length);
    return 0;
}

/* Sorting a delta batch needs only the ID. Decode variable-length payloads
 * once, in application order. */
int event_id(const void *data, size_t size, Id *out) {
    const uint8_t *p = data;
    if (size < HEADER || (memcmp(p, "GR01", 4) && memcmp(p, "GR02", 4) &&
                          memcmp(p, "GR03", 4) && memcmp(p, "GR04", 4) && memcmp(p, "GR05", 4)))
        return -EINVAL;
    p += 4 + 4 + 4 + 8;
    *out = get_id(&p);
    return out->clock ? 0 : -EINVAL;
}

int decode(Event *e, const void *data, size_t size) {
    *e = (Event){0};
    const uint8_t *p = data;
    if (size < HEADER || (memcmp(p, "GR01", 4) && memcmp(p, "GR02", 4) &&
                          memcmp(p, "GR03", 4) && memcmp(p, "GR04", 4) && memcmp(p, "GR05", 4)))
        return -EINVAL;
    bool compound = !memcmp(p, "GR04", 4);
    bool cancel = !memcmp(p, "GR05", 4);
    bool metadata = cancel || compound || !memcmp(p, "GR03", 4);
    e->causal = metadata || !memcmp(p, "GR02", 4);
    p += 4;
    e->kind = get(&p, 4);
    if (compound != (e->kind == TXN) || e->kind < CREATE || e->kind > CANCEL ||
        cancel != (e->kind == CANCEL))
        return -EINVAL;
    e->mode = get(&p, 4);
    e->time = (int64_t)get(&p, 8);
    e->id = get_id(&p);
    e->target = get_id(&p);
    e->parent = get_id(&p);
    e->replace = get_id(&p);
    Edit *edit = &e->edit;
    edit->after = get_id(&p);
    edit->offset = get(&p, 4);
    edit->count = get(&p, 4);
    edit->length = get(&p, 4);
    uint32_t n = get(&p, 4);
    uint64_t expected = HEADER + (uint64_t)edit->count * RANGE_SIZE + n + edit->length;
    if (e->causal) {
        if (size < HEADER + 24)
            return -EINVAL;
        memcpy(e->previous, p, 20);
        p += 20;
        e->parent_count = get(&p, 4);
        expected += 24 + 16ULL * e->parent_count;
    }
    if (metadata) {
        if (expected + 29 > size)
            return -EINVAL;
        const uint8_t *meta = p + 16ULL * e->parent_count;
        e->authored = (int64_t)get(&meta, 8);
        memcpy(e->restore, meta, 20);
        meta += 20;
        size_t label = *meta++;
        expected += 29 + label;
        if (e->authored <= 0 || label >= sizeof(e->author) || expected != size ||
            memchr(meta, 0, label))
            return -EINVAL;
        memcpy(e->author, meta, label);
    }
    if (n > 255 || edit->length > (compound ? TX_LIMIT : MAX_INSERT) || expected != size ||
        memchr(p + 16ULL * e->parent_count + (metadata ? 29 + strlen(e->author) : 0), 0, n))
        return -EINVAL;
    if (cancel && (n || e->mode || edit->count || edit->length || !zero(e->parent) ||
                   !zero(e->replace) || !zero(edit->after) || edit->offset))
        return -EINVAL;
    if (e->parent_count) {
        e->parents = calloc(e->parent_count, sizeof(Id));
        if (!e->parents)
            return -ENOMEM;
        for (uint32_t i = 0; i < e->parent_count; i++)
            e->parents[i] = get_id(&p);
    }
    if (metadata)
        p += 29 + strlen(e->author);
    memcpy(e->name, p, n);
    p += n;
    if (edit->count) {
        edit->deleted = calloc(edit->count, sizeof(Range));
        if (!edit->deleted)
            goto oom;
        for (uint32_t i = 0; i < edit->count; i++) {
            Range *d = &edit->deleted[i];
            d->run = get_id(&p);
            d->start = get(&p, 4);
            d->length = get(&p, 4);
        }
    }
    if (edit->length) {
        edit->data = malloc(edit->length);
        if (!edit->data)
            goto oom;
        memcpy(edit->data, p, edit->length);
    }
    return 0;
oom:
    event_free(e);
    *e = (Event){0};
    return -ENOMEM;
}
