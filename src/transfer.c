#include "internal.h"

typedef struct {
    git_oid id;
    bool expanded;
} Item;
typedef struct {
    Item *items;
    size_t n, capacity;
} Stack;
static int push(Stack *s, const git_oid *id, bool expanded) {
    if (s->n == s->capacity) {
        size_t cap = s->capacity ? s->capacity * 2 : 64;
        Item *items = reallocarray(s->items, cap, sizeof(Item));
        if (!items)
            return -ENOMEM;
        s->items = items;
        s->capacity = cap;
    }
    s->items[s->n++] = (Item){*id, expanded};
    return 0;
}

/* Local full repositories only. Write children first so a retry after
 * interruption can stop at an object already in the destination ODB. */
int copy_objects(git_repository *dst, git_repository *src, const git_oid *tips, size_t count) {
    git_odb *from = NULL, *to = NULL;
    git_odb_object *raw = NULL;
    git_object *obj = NULL;
    Stack s = {0};
    int rc = 0;
    GIT(git_repository_odb(&from, src));
    GIT(git_repository_odb(&to, dst));
    for (size_t i = 0; i < count; i++)
        TRY(push(&s, &tips[i], false));
    while (s.n) {
        Item cur = s.items[--s.n];
        if (git_odb_exists(to, &cur.id))
            continue;
        if (!cur.expanded) {
            GIT(git_object_lookup(&obj, src, &cur.id, GIT_OBJECT_ANY));
            git_object_t type = git_object_type(obj);
            if (type == GIT_OBJECT_COMMIT) {
                git_commit *c = (git_commit *)obj;
                TRY(push(&s, &cur.id, true));
                TRY(push(&s, git_commit_tree_id(c), false));
                for (unsigned i = 0; i < git_commit_parentcount(c); i++)
                    TRY(push(&s, git_commit_parent_id(c, i), false));
            } else if (type == GIT_OBJECT_TREE) {
                git_tree *t = (git_tree *)obj;
                TRY(push(&s, &cur.id, true));
                for (size_t i = 0; i < git_tree_entrycount(t); i++)
                    TRY(push(&s, git_tree_entry_id(git_tree_entry_byindex(t, i)), false));
            } else if (type != GIT_OBJECT_BLOB) {
                rc = -EINVAL;
                goto done;
            }
            git_object_free(obj);
            obj = NULL;
            if (type != GIT_OBJECT_BLOB)
                continue;
        }
        git_oid id;
        GIT(git_odb_read(&raw, from, &cur.id));
        GIT(git_odb_write(&id, to, git_odb_object_data(raw), git_odb_object_size(raw),
                          git_odb_object_type(raw)));
        git_odb_object_free(raw);
        raw = NULL;
        if (!git_oid_equal(&cur.id, &id)) {
            rc = -EIO;
            goto done;
        }
    }
done:
    free(s.items);
    git_object_free(obj);
    git_odb_object_free(raw);
    git_odb_free(from);
    git_odb_free(to);
    return rc;
}
