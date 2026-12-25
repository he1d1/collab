#include "internal.h"
#include <stdio.h>
#include <strings.h>

int state_init(State *s) {
    *s = (State){0};
    s->nodes = calloc(8, sizeof(Node *));
    if (!s->nodes)
        return -ENOMEM;
    Node *root = calloc(1, sizeof(*root));
    if (!root) {
        free(s->nodes);
        s->nodes = NULL;
        return -ENOMEM;
    }
    s->by_id = calloc(8, sizeof(Node *));
    if (!s->by_id) {
        free(root);
        free(s->nodes);
        *s = (State){0};
        return -ENOMEM;
    }
    s->by_id[0] = root;
    s->capacity = 8;
    root->mode = S_IFDIR | 0755;
    root->ino = 1;
    s->nodes[s->count++] = root;
    return 0;
}

void state_free(State *s) {
    for (size_t i = 0; i < s->count; i++) {
        rope_free(&s->by_id[i]->content);
        free(s->by_id[i]->cached_blob);
        free(s->by_id[i]);
    }
    free(s->nodes);
    free(s->by_id);
    free(s->moves);
    *s = (State){0};
}

bool valid_name(const char *name) {
    return *name && strlen(name) <= 255 && !strchr(name, '/') && strcmp(name, ".") &&
           strcmp(name, "..") && strcasecmp(name, ".git") && strcmp(name, LOG_NAME) &&
           strncmp(name, LOG_NAME "-", sizeof(LOG_NAME));
}

Node *find_id(const State *s, Id id) {
    size_t lo = 0, hi = s->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = compare(id, s->by_id[mid]->id);
        if (!c)
            return s->by_id[mid];
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

Node *child(const State *s, const Node *parent, const char *name) {
    for (size_t i = 1; i < s->count; i++) {
        Node *n = s->by_id[i];
        if (n->parent == parent && !strcmp(name, n->visible))
            return n;
    }
    return NULL;
}

bool below(Node *node, Node *ancestor) {
    for (; node; node = node->parent)
        if (node == ancestor)
            return true;
    return false;
}

/* Same-name siblings are legal in the CRDT. Give the oldest creation the
 * requested name and all others a collision-free, addressable alias. */
static void project(State *s, Node *parent, const char *name) {
    if (!parent)
        return;
    bool taken = false;
    for (size_t i = 1; i < s->count; i++) {
        Node *n = s->by_id[i];
        if (n->parent != parent || strcmp(n->name, name))
            continue;
        if (taken) {
            strcpy(n->visible, LOG_NAME "-");
            format_id(n->visible + sizeof(LOG_NAME), n->id);
        } else
            strcpy(n->visible, name);
        taken = true;
    }
}

/* Only structural operations participate in the reversible log. Node allocation,
 * rope contents and file metadata survive undo, including for late creates. */
typedef struct Move {
    Id id;
    int64_t time;
    Node *node, *parent, *victim;
    char name[256];
    bool accepted;
    Node *old_parent, *victim_parent;
    char old_name[256];
    Stamp before_old, before_new, before_victim;
} Move;

static void link_node(State *s, Node *n, Node *parent, const char *name) {
    Node *old = n->parent;
    n->parent = NULL;
    project(s, old, n->name);
    if (name)
        strcpy(n->name, name);
    n->parent = parent;
    project(s, parent, n->name);
}

static Stamp changed(Node *n) {
    return n ? n->children_changed : (Stamp){0};
}

static void do_move(State *s, Move *m) {
    Node *n = m->node;
    m->accepted = !below(m->parent, n);
    if (!m->accepted)
        return;
    m->old_parent = n->parent;
    strcpy(m->old_name, n->name);
    m->victim_parent = m->victim ? m->victim->parent : NULL;
    m->before_old = changed(m->old_parent);
    m->before_new = changed(m->parent);
    m->before_victim = changed(m->victim_parent);
    if (m->victim)
        link_node(s, m->victim, NULL, NULL);
    link_node(s, n, m->parent, m->parent ? m->name : NULL);
    Stamp stamp = {m->id, m->time};
    if (m->old_parent)
        m->old_parent->children_changed = stamp;
    if (m->parent)
        m->parent->children_changed = stamp;
    if (m->victim_parent)
        m->victim_parent->children_changed = stamp;
}

static void undo_move(State *s, Move *m) {
    if (!m->accepted)
        return;
    link_node(s, m->node, m->old_parent, m->old_name);
    if (m->victim)
        link_node(s, m->victim, m->victim_parent, NULL);
    if (m->old_parent)
        m->old_parent->children_changed = m->before_old;
    if (m->parent)
        m->parent->children_changed = m->before_new;
    if (m->victim_parent)
        m->victim_parent->children_changed = m->before_victim;
}

static Node *allocate_node(State *s, const Event *e) {
    if (s->count == s->capacity) {
        Node **p = reallocarray(s->nodes, 2 * s->capacity, sizeof(*p));
        if (!p)
            return NULL;
        s->nodes = p;
        p = reallocarray(s->by_id, 2 * s->capacity, sizeof(*p));
        if (!p)
            return NULL;
        s->by_id = p;
        s->capacity *= 2;
    }
    Node *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->id = n->mode_version = e->id;
    n->mode = e->mode;
    n->modified = (Stamp){e->id, e->time};
    n->ino = s->count + 1;
    size_t i = s->count;
    while (i && compare(s->by_id[i - 1]->id, n->id) > 0) {
        s->by_id[i] = s->by_id[i - 1];
        i--;
    }
    s->by_id[i] = n;
    s->nodes[s->count++] = n;
    return n;
}

static void redo_until(State *s, size_t end) {
    while (s->applied_moves < end) {
        do_move(s, &s->moves[s->applied_moves++]);
        s->redone++;
    }
}

void finish_moves(State *s) {
    redo_until(s, s->move_count);
    s->batching = false;
}

/* Kleppmann et al., Fig. 4. Recompute undo information during redo, even for
 * previously rejected operations. CREATE and REMOVE are moves from/to trash. */
static int integrate_move(State *s, const Event *e, Node *n) {
    Move m = {.id = e->id, .time = e->time};
    if (e->kind != REMOVE) {
        m.parent = find_id(s, e->parent);
        if (!m.parent || !S_ISDIR(m.parent->mode) || !valid_name(e->name) ||
            compare(e->parent, e->id) >= 0)
            return -EINVAL;
        strcpy(m.name, e->name);
    }
    if (!zero(e->replace)) {
        m.victim = find_id(s, e->replace);
        if (e->kind != MOVE || !m.victim || m.victim == n || m.victim == m.parent ||
            compare(e->replace, e->id) >= 0)
            return -EINVAL;
    }
    if (s->move_count == s->move_capacity) {
        size_t capacity = s->move_capacity ? s->move_capacity * 2 : 8;
        Move *p = reallocarray(s->moves, capacity, sizeof(*p));
        if (!p)
            return -ENOMEM;
        s->moves = p;
        s->move_capacity = capacity;
    }
    if (e->kind == CREATE) {
        if (n || compare(e->target, e->id) || (!S_ISREG(e->mode) && !S_ISDIR(e->mode)) ||
            (e->mode & ~(S_IFMT | 0777)))
            return -EINVAL;
        n = allocate_node(s, e);
        if (!n)
            return -ENOMEM;
    }
    m.node = n;
    /* For a sorted incoming batch, keep the undone suffix suspended
     * until each old move is due. Never redo it once per arriving event. */
    size_t i = s->move_count;
    while (i && compare(s->moves[i - 1].id, e->id) > 0)
        i--;
    while (s->applied_moves > i)
        undo_move(s, &s->moves[--s->applied_moves]);
    redo_until(s, i);
    memmove(s->moves + i + 1, s->moves + i, (s->move_count - i) * sizeof(Move));
    s->moves[i] = m;
    s->move_count++;
    do_move(s, &s->moves[s->applied_moves++]);
    if (!s->batching)
        finish_moves(s);
    return 0;
}

/* Call once per unique operation, in any causal delivery order. */
int apply(State *s, const Event *e) {
    if (e->kind == TXN)
        return txn_apply(s, e);
    if (!e->id.clock || zero(e->target))
        return -EINVAL;
    Node *n = find_id(s, e->target);
    if (e->kind != CREATE && (!n || compare(e->target, e->id) >= 0))
        return -EINVAL;
    int rc = 0;
    switch (e->kind) {
    case CREATE:
    case MOVE:
    case REMOVE:
        rc = integrate_move(s, e, n);
        break;
    case EDIT:
        if (!S_ISREG(n->mode))
            return -EINVAL;
        rc = rope_apply(&n->content, e->id, &e->edit);
        if (rc)
            return rc;
        s->edits++;
        free(n->cached_blob);
        n->cached_blob = NULL;
        /* fall through */
    case MTIME:
        if (compare(n->modified.version, e->id) < 0)
            n->modified = (Stamp){e->id, e->time};
        break;
    case CHMOD:
        if (compare(n->mode_version, e->id) < 0) {
            n->mode = (n->mode & S_IFMT) | (e->mode & 0777);
            n->mode_version = e->id;
        }
        break;
    default:
        return -EINVAL;
    }
    if (!rc && compare(s->last, e->id) < 0)
        s->last = e->id;
    return rc;
}
