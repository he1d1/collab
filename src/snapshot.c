#include "internal.h"

struct BlobCache {
    git_oid id;
};

/* A rename, chmod or sibling edit never needs to rehash this file.
 * Stream dirty ropes to Git without allocating a second file-sized buffer. */
int file_blob(git_oid *out, git_odb *odb, Node *n) {
    if (n->cached_blob) {
        *out = n->cached_blob->id;
        return 0;
    }
    int rc = 0;
    git_odb_stream *stream = NULL;
    size_t length = rope_size(&n->content);
    GIT(git_odb_open_wstream(&stream, odb, length, GIT_OBJECT_BLOB));
    char chunk[65536];
    for (size_t offset = 0; offset < length;) {
        size_t size = rope_read(&n->content, offset, chunk, sizeof(chunk));
        if (!size) {
            rc = -EIO;
            goto done;
        }
        GIT(git_odb_stream_write(stream, chunk, size));
        offset += size;
    }
    GIT(git_odb_stream_finalize_write(out, stream));
    n->cached_blob = malloc(sizeof(*n->cached_blob));
    if (n->cached_blob)
        n->cached_blob->id = *out;
done:
    if (stream)
        git_odb_stream_free(stream);
    return rc;
}

/* Form child lists and traverse from root. Reversing this order gives a
 * bottom-up build without recursion or materializing trashed subtrees. */
typedef struct {
    git_treebuilder *builder;
    size_t first, next;
    size_t order;
} Work;

int view_tree(Store *db, git_oid *out) {
    State *s = &db->state;
    git_repository *repo = db->repo;
    if (db->failed)
        return -EIO;
    Work *work = calloc(s->count, sizeof(*work));
    if (!work)
        return -ENOMEM;
    git_odb *odb = NULL;
    int rc = 0;
    GIT(git_repository_odb(&odb, repo));
    for (size_t i = 1; i < s->count; i++) {
        Node *p = s->nodes[i]->parent;
        if (!p)
            continue;
        Work *parent = &work[p->ino - 1];
        work[i].next = parent->first;
        parent->first = i;
    }
    size_t end = 1; /* root index 0 is initially queued */
    for (size_t j = 0; j < end; j++) {
        size_t i = work[j].order;
        if (!S_ISDIR(s->nodes[i]->mode))
            continue;
        GIT(git_treebuilder_new(&work[i].builder, repo, NULL));
        for (size_t k = work[i].first; k; k = work[k].next)
            work[end++].order = k;
    }
    while (end > 1) {
        size_t i = work[--end].order;
        Node *n = s->nodes[i];
        git_oid oid;
        git_filemode_t mode = GIT_FILEMODE_TREE;
        if (S_ISDIR(n->mode)) {
            GIT(git_treebuilder_write(&oid, work[i].builder));
        } else {
            mode = n->mode & 0111 ? GIT_FILEMODE_BLOB_EXECUTABLE : GIT_FILEMODE_BLOB;
            TRY(file_blob(&oid, odb, n));
        }
        Work *parent = &work[n->parent->ino - 1];
        GIT(git_treebuilder_insert(NULL, parent->builder, n->visible, &oid, mode));
    }
    GIT(git_treebuilder_write(out, work[0].builder));
done:
    for (size_t i = 0; i < s->count; i++)
        git_treebuilder_free(work[i].builder);
    git_odb_free(odb);
    free(work);
    return rc;
}
