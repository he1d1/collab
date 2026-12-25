#include "fsrpc.h"
#include "control.h"
#include "project.h"

static Node *slot(State *s, uint64_t id) {
    return id && id <= s->count ? s->nodes[id - 1] : NULL;
}
static int describe(Node *n, FsEntry *entry) {
    VfsFile f = {.fh = n->ino};
    struct stat st;
    int rc = operations.getattr(NULL, &st, &f);
    if (rc)
        return rc;
    *entry = (FsEntry){.ino = n->ino,
                       .parent = n->parent ? n->parent->ino : 0,
                       .mode = st.st_mode,
                       .links = st.st_nlink,
                       .size = st.st_size,
                       .mtime = st.st_mtime};
    strlcpy(entry->name, n->visible, sizeof(entry->name));
    return 0;
}
/* Background macOS services must not populate a shared Git checkout. */
static bool service_path(Node *parent, const char *name) {
    return !strcmp(name, ".DS_Store") || !strncmp(name, "._", 2) ||
           (parent->ino == 1 && (!strcmp(name, ".fseventsd") ||
            !strcmp(name, ".Spotlight-V100") || !strcmp(name, ".Trashes") ||
            !strcmp(name, ".TemporaryItems")));
}
static int directory(Node *n) {
    if (!n || (n->ino != 1 && !n->parent))
        return -ESTALE;
    return S_ISDIR(n->mode) ? 0 : -ENOTDIR;
}
static int change(Store *db, const FsCall *c, Node *n, VfsFile *file) {
    if (c->mask & ~(FS_SIZE | FS_MODE | FS_MTIME))
        return -EINVAL;
    if ((c->mask & FS_SIZE) && c->length > MAX_INSERT)
        return -EFBIG;
    if (n->ino == 1 && (c->mask & FS_MODE))
        return -EPERM;
    int rc = 0;
    if ((c->mask & FS_SIZE) && !S_ISREG(n->mode))
        return -EISDIR;
    if (c->mask & FS_SIZE)
        rc = operations.truncate(NULL, c->length, file);
    if (!rc && (c->mask & FS_MODE))
        rc = operations.chmod(NULL, c->mode & 0777, file);
    if (!rc && (c->mask & FS_MTIME)) {
        struct timespec ts[2] = {{0}, {.tv_sec = c->mtime}};
        rc = operations.utimens(NULL, ts, file);
    }
    return rc ? rc : project_sync(db);
}

/* Runs on the daemon's existing single writer. Recheck names and inode
 * identities together so a stale Finder request cannot replace a new file. */
int fs_dispatch(Store *db, const void *data, size_t len, uint8_t **out, uint64_t *size) {
    if (!db->project || db->project->joining || db->failed)
        return -EBUSY;
    const FsCall *c = data;
    if (len < sizeof(*c) || c->version != FS_VERSION || !memchr(c->name, 0, sizeof(c->name)) ||
        !memchr(c->dest, 0, sizeof(c->dest)) ||
        len - sizeof(*c) != (c->op == FS_WRITE ? c->length : 0))
        return -EINVAL;
    if (c->op == FS_SYNC || c->op == FS_UNMOUNT) {
        db->project->scan_after = 0;
        if (c->op == FS_UNMOUNT)
            db->project->fs_active = false;
        return operations.fsync(NULL, 0, NULL);
    }
    int rc = project_sync(db);
    if (rc)
        return rc;
    if (c->op == FS_MOUNT) {
        if (db->project->fs_active)
            return -EBUSY;
        db->project->fs_active = true;
        return 0;
    }
    if (c->op == FS_SPACE) {
        struct statvfs st;
        rc = operations.statfs(NULL, &st);
        if (rc)
            return rc;
        FsSpace *space = malloc(sizeof(*space));
        if (!space)
            return -ENOMEM;
        *space = (FsSpace){st.f_frsize, st.f_blocks, st.f_bavail,
                           st.f_bfree,  st.f_files,  st.f_ffree};
        *out = (uint8_t *)space;
        *size = sizeof(*space);
        return 0;
    }
    State *s = &db->state;
    Node *n = slot(s, c->ino), *parent = slot(s, c->parent);
    if (c->op == FS_CREATE || c->op == FS_LOOKUP || c->op == FS_RENAME || c->op == FS_REMOVE) {
        if ((rc = directory(parent)))
            return rc;
        if (!valid_name(c->name))
            return c->op == FS_LOOKUP ? -ENOENT : -EPERM;
        Node *current = child(s, parent, c->name);
        if (c->op == FS_CREATE && service_path(parent, c->name))
            return -EPERM;
        if (c->op == FS_LOOKUP) {
            if (!current)
                return -ENOENT;
            n = current;
        } else if (c->op != FS_CREATE && (!n || n != current))
            return -ESTALE;
    }
    if (!n && c->op != FS_CREATE)
        return -ESTALE;
    VfsFile f = {.fh = c->ino};
    if (c->op == FS_LIST) {
        if ((rc = directory(n)))
            return rc;
        if (c->offset > s->count)
            return -EINVAL;
        FsEntry *page = calloc(FS_PAGE, sizeof(*page));
        if (!page)
            return -ENOMEM;
        *out = (uint8_t *)page;
        size_t used = 0;
        for (size_t i = c->offset; i < s->count && used < FS_PAGE; i++) {
            Node *entry = s->nodes[i];
            if (entry->parent != n)
                continue;
            if ((rc = describe(entry, &page[used])))
                return rc;
            page[used++].cookie = i + 1;
        }
        *size = used * sizeof(*page);
        return 0;
    }
    if (c->op == FS_READ || c->op == FS_WRITE) {
        if (c->length > FS_CHUNK || c->offset > INT64_MAX ||
            (c->op == FS_WRITE && c->offset > MAX_INSERT - c->length))
            return -EFBIG;
        if (c->op == FS_READ) {
            *out = malloc(c->length ? c->length : 1);
            if (!*out)
                return -ENOMEM;
            rc = operations.read(NULL, (char *)*out, c->length, c->offset, &f);
            if (rc < 0)
                return rc;
            *size = rc;
            return 0;
        }
        rc = operations.write(NULL, (const char *)(c + 1), c->length, c->offset, &f);
        return rc < 0 ? rc : project_sync(db);
    }
    if (c->op == FS_REMOVE) {
        rc = remove_at(n, S_ISDIR(n->mode));
        return rc ? rc : project_sync(db);
    }
    if (c->op == FS_RENAME) {
        Node *target = slot(s, c->target);
        if ((rc = directory(target)))
            return rc;
        Node *old = child(s, target, c->dest);
        if (service_path(target, c->dest))
            return -EPERM;
        if ((old ? old->ino : 0) != c->replaced)
            return -ESTALE;
        rc = rename_at(n, target, c->dest, 0);
        return rc ? rc : project_sync(db);
    }
    FsEntry *entry = calloc(1, sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    *out = (uint8_t *)entry;
    *size = sizeof(*entry);
    if (c->op == FS_CREATE) {
        if (!S_ISDIR(c->mode) && !S_ISREG(c->mode))
            return -ENOTSUP;
        rc = create_at(parent, c->name, c->mode & (S_IFMT | 0777), &f);
        if (!rc)
            rc = project_sync(db);
        n = slot(s, f.fh);
    } else if (c->op == FS_SET)
        rc = change(db, c, n, &f);
    else if (c->op != FS_STAT && c->op != FS_LOOKUP)
        return -EINVAL;
    return rc ? rc : n ? describe(n, entry) : -ESTALE;
}
