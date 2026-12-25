#include "control.h"
#include "project.h"
#include <ctype.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

typedef struct {
    bool log, restore, live, undo;
    const char *target, *author, *cat;
    int64_t cutoff;
    size_t limit;
    git_oid expected;
} Options;

static bool hex(const char *s, size_t n) {
    return strlen(s) == n && strspn(s, "0123456789abcdefABCDEF") == n;
}
static int parse(int argc, char **argv, Options *o) {
    o->log = !strcmp(argv[1], "log");
    o->restore = !strcmp(argv[1], "restore");
    o->limit = SIZE_MAX;
    o->cutoff = INT64_MAX;
    int selectors = 0;
    for (int i = 2; i < argc; i++) {
        char *s = argv[i], *end;
        if (!strcmp(s, "--before") && ++i < argc) {
            s = argv[i];
            if (!isdigit((unsigned char)*s))
                return -EINVAL;
            errno = 0;
            uint64_t age = strtoull(s, &end, 10);
            unsigned factor = !strcmp(end, "s")   ? 1
                              : !strcmp(end, "m") ? 60
                              : !strcmp(end, "h") ? 3600
                              : !strcmp(end, "d") ? 86400
                                                  : 0;
            time_t now = time(NULL);
            if (errno || !factor || now < 1 || age > (uint64_t)now / factor)
                return -EINVAL;
            o->cutoff = now - age * factor;
            selectors++;
        } else if (o->log && !strcmp(s, "--author") && i + 1 < argc)
            o->author = argv[++i];
        else if (o->log && !strcmp(s, "--limit") && i + 1 < argc) {
            s = argv[++i];
            errno = 0;
            o->limit = strtoul(s, &end, 10);
            if (errno || !isdigit((unsigned char)*s) || *end || !o->limit)
                return -EINVAL;
        } else if (!o->log && !o->restore && !strcmp(s, "--cat") && i + 1 < argc) {
            o->cat = argv[++i];
            if (o->cat[0] != '/' || !o->cat[1])
                return -EINVAL;
        } else if (o->restore && !strcmp(s, "--if-tree") && i + 1 < argc) {
            s = argv[++i];
            if (!hex(s, 40) || git_oid_fromstr(&o->expected, s) ||
                git_oid_is_zero(&o->expected))
                return -EINVAL;
        } else if (!o->log && !o->restore && !strcmp(s, "--live")) {
            o->live = true;
            selectors++;
        } else if (!o->log && !strcmp(s, "--undo")) {
            o->undo = true;
            selectors++;
        } else if (!o->log && *s && *s != '-') {
            o->target = s;
            selectors++;
        } else
            return -EINVAL;
    }
    return selectors > 1 || (!o->log && !selectors) ? -EINVAL : 0;
}

static int event_at(Store *db, size_t i, git_blob **cache, Event *e) {
    Record *r = &db->ops.items[i];
    const uint8_t *data = NULL;
    int rc = op_payload(db, r, cache, &data);
    return rc ? rc : decode(e, data, r->length);
}
static int64_t when(const Event *e) {
    return e->authored ? e->authored : e->time;
}

/* A log line names an event in the shared DAG. Escape untrusted paths and
 * labels so a newline or terminal control cannot forge another log entry. */
static void quote(FILE *out, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\')
            fprintf(out, "\\%c", *p);
        else if (*p < 32 || *p == 127)
            fprintf(out, "\\x%02x", *p);
        else
            fputc(*p, out);
    }
}
static void print_path(FILE *f, Node *n) {
    char path[4096];
    char *p = path + sizeof(path) - 1;
    *p = 0;
    while (n && !zero(n->id)) {
        size_t len = strlen(n->visible);
        if ((size_t)(p - path) <= len || !n->parent) {
            n = NULL;
            break;
        }
        p -= len;
        memcpy(p, n->visible, len);
        *--p = '/';
        n = n->parent;
    }
    fputc('"', f);
    if (!n)
        fputs("<detached>", f);
    quote(f, p);
    fputc('"', f);
}

typedef struct {
    FILE *out;
    State *state;
} LogSteps;
static int log_step(Event *step, void *arg) {
    LogSteps *log = arg;
    fputc(' ', log->out);
    if (step->kind == REMOVE || step->kind == MOVE)
        print_path(log->out, find_id(log->state, step->target));
    if (step->kind == MOVE)
        fputs("->", log->out);
    int rc = apply(log->state, step);
    if (!rc && step->kind != REMOVE)
        print_path(log->out, find_id(log->state, step->target));
    return rc;
}

static int log_event(Store *db, size_t index, State *state, Event *e, const Options *o,
                     char **out) {
    if (e->kind == CANCEL) {
        int err = replay_cancel(db, state, index, NULL, e);
        if (err)
            return err;
    }
    static const char *names[] = {"",      "create", "move",        "remove", "edit",
                                  "chmod", "mtime",  "transaction", "undo"};
    char id[33], writer[17], date[48] = "unknown";
    format_id(id, e->id);
    snprintf(writer, sizeof(writer), "%016" PRIx64, e->id.replica);
    const char *label = e->id.replica == 1 ? "import" : *e->author ? e->author : writer;
    if ((o->author && strcmp(o->author, writer) && strcmp(o->author, label)) ||
        when(e) > o->cutoff)
        return e->kind == CANCEL ? 0 : apply(state, e);
    time_t t = when(e);
    struct tm tm;
    if (e->id.replica == 1)
        strcpy(date, "base");
    else if (gmtime_r(&t, &tm))
        strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", &tm);
    size_t length;
    FILE *f = open_memstream(out, &length);
    if (!f)
        return -errno;
    fprintf(f, "%s %s %s \"", id, date, writer);
    quote(f, label);
    fprintf(f, "\" %s ", names[e->kind]);
    if (e->kind == MOVE || e->kind == REMOVE)
        print_path(f, find_id(state, e->target));
    if (e->kind == MOVE)
        fputs(" -> ", f);
    int rc = e->kind == TXN || e->kind == CANCEL ? 0 : apply(state, e);
    if (e->kind == CANCEL) {
        char ref[33];
        format_id(ref, e->target);
        fprintf(f, "undo=%s", ref);
    } else if (e->kind == TXN) {
        fprintf(f, "%s steps=%u", e->name, e->mode);
        if (!zero(e->target)) {
            char ref[33];
            format_id(ref, e->target);
            fprintf(f, " undo=%s", ref);
        }
        LogSteps log = {f, state};
        rc = txn_visit(e, log_step, &log);
    } else if (!rc && e->kind != REMOVE)
        print_path(f, find_id(state, e->target));
    if (e->kind == EDIT) {
        uint64_t removed = 0;
        for (uint32_t i = 0; i < e->edit.count; i++)
            removed += e->edit.deleted[i].length;
        fprintf(f, " +%u -%" PRIu64, e->edit.length, removed);
    }
    if (e->kind == CHMOD || e->kind == CREATE)
        fprintf(f, " %04o", e->mode & 0777);
    git_oid restore;
    memcpy(restore.id, e->restore, 20);
    if (!git_oid_is_zero(&restore))
        fprintf(f, " restore=%s", git_oid_tostr_s(&restore));
    if (fclose(f))
        return -EIO;
    return rc;
}

static int show_log(Store *db, const Options *o) {
    State state = {0};
    git_blob *cache = NULL;
    size_t n = db->ops.count;
    char **lines = calloc(n + 1, sizeof(char *));
    if (!lines)
        return -ENOMEM;
    size_t start = 0;
    int rc = (!o->author && o->cutoff == INT64_MAX && o->limit < n)
                 ? history_cache(db, &state, NULL, n - o->limit, &start)
                 : state_init(&state);
    if (rc)
        goto done;
    for (size_t i = start; i < n; i++) {
        op_scan(&db->ops, i);
        Event e;
        TRY(event_at(db, i, &cache, &e));
        rc = log_event(db, i, &state, &e, o, &lines[i]);
        event_free(&e);
        if (rc)
            goto done;
    }
    size_t printed = 0;
    for (size_t i = n; i && printed < o->limit; i--) {
        if (!lines[i - 1])
            continue;
        if (puts(lines[i - 1]) < 0) {
            rc = -EIO;
            break;
        }
        printed++;
    }
done:
    for (size_t i = 0; i < n; i++)
        free(lines[i]);
    free(lines);
    state_free(&state);
    git_blob_free(cache);
    return rc;
}

/* Seed the chosen operation(s), then walk backwards to include all their
 * causal parents. A late concurrent operation with a smaller Lamport clock
 * must never change a snapshot addressed by an existing operation ID. */
static int replay(Store *db, const Options *o, git_oid *out) {
    OpGraph *graph = &db->ops;
    size_t count = graph->count;
    bool *use = calloc(count + 1, sizeof(bool));
    if (!use)
        return -ENOMEM;
    Store past = {.repo = db->repo};
    git_blob *cache = NULL;
    int rc = 0;
    if (o->target) {
        char half[17] = {0};
        memcpy(half, o->target, 16);
        Id id = {strtoull(half, NULL, 16), strtoull(o->target + 16, NULL, 16)};
        Record *r = op_lookup(graph, id);
        if (!r) {
            rc = -ENOENT;
            goto done;
        }
        use[r - graph->items] = true;
    }
    for (size_t i = count; i > 0;) {
        i--;
        op_reverse_scan(graph, i);
        if (!use[i] && o->target)
            continue;
        Record *r = graph->items + i;
        if (!o->target && (r->id.replica == 1 || r->authored <= o->cutoff))
            use[i] = true;
        if (!use[i] || !r->parents)
            continue;
        Event e = {0};
        if (r->parents > 1)
            TRY(event_at(db, i, &cache, &e));
        for (size_t j = 0; j < r->parents; j++) {
            Record *parent = op_lookup(graph, r->parents > 1 ? e.parents[j] : r->parent);
            if (!parent || parent >= r) {
                rc = -EBADMSG;
                break;
            }
            use[parent - graph->items] = true;
        }
        event_free(&e);
        if (rc)
            goto done;
    }
    size_t start = 0;
    TRY(history_cache(db, &past.state, use, count, &start));
    if (getenv("GIT_COLLAB_TRACE"))
        fprintf(stderr, "snapshot prefix=%zu operations=%zu\n", start, count);
    /* A cancellation can reach behind the checkpoint. Rebuild the chosen
     * cut once, even when it contains many independent cancellations. */
    for (size_t i = start; i < count; i++) {
        op_scan(graph, i);
        if (use[i] && !zero(graph->items[i].cancels)) {
            state_free(&past.state);
            TRY(rebuild(db, &past.state, count, use, (Id){0}, false));
            rc = view_tree(&past, out);
            goto done;
        }
    }
    for (size_t i = start; i < count; i++) {
        op_scan(graph, i);
        if (!use[i])
            continue;
        Event e;
        TRY(event_at(db, i, &cache, &e));
        rc = apply(&past.state, &e);
        event_free(&e);
        if (rc)
            goto done;
    }
    rc = view_tree(&past, out);
done:
    git_blob_free(cache);
    state_free(&past.state);
    free(use);
    return rc;
}

/* Native Git selectors mean the exact committed tree. Copy only regular
 * blobs and directories into the private object database. No filters,
 * checkout, hooks, metadata files or symbolic links. */
static int copy_tree(git_repository *src, git_repository *dst, const git_oid *id,
                     unsigned depth) {
    if (depth > 256)
        return -ENAMETOOLONG;
    git_tree *tree = NULL;
    git_blob *blob = NULL;
    git_treebuilder *builder = NULL;
    int rc = 0;
    GIT(git_tree_lookup(&tree, src, id));
    GIT(git_treebuilder_new(&builder, dst, NULL));
    for (size_t i = 0; i < git_tree_entrycount(tree); i++) {
        const git_tree_entry *e = git_tree_entry_byindex(tree, i);
        git_filemode_t mode = git_tree_entry_filemode(e);
        const git_oid *oid = git_tree_entry_id(e);
        if (!valid_name(git_tree_entry_name(e))) {
            rc = -EINVAL;
            goto done;
        }
        if (mode == GIT_FILEMODE_TREE)
            TRY(copy_tree(src, dst, oid, depth + 1));
        else if (mode == GIT_FILEMODE_BLOB || mode == GIT_FILEMODE_BLOB_EXECUTABLE) {
            GIT(git_blob_lookup(&blob, src, oid));
            size_t size = git_blob_rawsize(blob);
            if (size > MAX_INSERT) {
                rc = -EFBIG;
                goto done;
            }
            git_oid saved;
            GIT(git_blob_create_from_buffer(&saved, dst, git_blob_rawcontent(blob), size));
            git_blob_free(blob);
            blob = NULL;
        } else {
            rc = -ENOTSUP;
            goto done;
        }
        GIT(git_treebuilder_insert(NULL, builder, git_tree_entry_name(e), oid, mode));
    }
    git_oid saved;
    GIT(git_treebuilder_write(&saved, builder));
    if (!git_oid_equal(&saved, id))
        rc = -EIO;
done:
    git_treebuilder_free(builder);
    git_blob_free(blob);
    git_tree_free(tree);
    return rc;
}
static int resolve_snapshot(Store *db, git_repository *git, const Options *o, git_oid *out) {
    if (o->live)
        return view_tree(db, out);
    if (o->undo) {
        git_oid pair, live;
        git_tree *tree = NULL;
        if (git_reference_name_to_id(&pair, db->repo, "refs/collab/undo"))
            return -ENOENT;
        int result = view_tree(db, &live);
        if (result)
            return result;
        if (git_tree_lookup(&tree, db->repo, &pair))
            return -EIO;
        const git_tree_entry *before = git_tree_entry_byname(tree, "before"),
                             *after = git_tree_entry_byname(tree, "after");
        if (!before || !after)
            result = -EBADMSG;
        else {
            *out = *git_tree_entry_id(before);
            if (o->restore && !git_oid_equal(&live, git_tree_entry_id(after))) {
                fprintf(stderr, "The live tree changed after the restore. Inspect the backup "
                                "with git collab travel --undo.\n");
                result = -ESTALE;
            }
        }
        git_tree_free(tree);
        return result;
    }
    if (!o->target || hex(o->target, 32))
        return replay(db, o, out);
    if (!strncmp(o->target, "snapshot:", 9)) {
        const char *id = o->target + 9;
        if (!hex(id, 40) || git_oid_fromstr(out, id))
            return -EINVAL;
        char name[96];
        git_oid pinned;
        snprintf(name, sizeof(name), "refs/collab/snapshots/%s", git_oid_tostr_s(out));
        if (git_reference_name_to_id(&pinned, db->repo, name) || !git_oid_equal(out, &pinned))
            return -ENOENT;
        return 0;
    }
    git_object *rev = NULL, *commit = NULL;
    int rc = 0;
    GIT(git_revparse_single(&rev, git, o->target));
    GIT(git_object_peel(&commit, rev, GIT_OBJECT_COMMIT));
    *out = *git_commit_tree_id((git_commit *)commit);
    TRY(copy_tree(git, db->repo, out, 0));
done:
    git_object_free(commit);
    git_object_free(rev);
    return rc;
}

static int materialize(git_repository *repo, const git_oid *id, int dir, unsigned depth) {
    if (depth > 256)
        return -ENAMETOOLONG;
    git_tree *tree = NULL;
    git_blob *blob = NULL;
    int rc = 0, fd = -1;
    GIT(git_tree_lookup(&tree, repo, id));
    for (size_t i = 0; i < git_tree_entrycount(tree); i++) {
        const git_tree_entry *entry = git_tree_entry_byindex(tree, i);
        const char *name = git_tree_entry_name(entry);
        const git_oid *oid = git_tree_entry_id(entry);
        git_filemode_t mode = git_tree_entry_filemode(entry);
        if (!valid_name(name)) {
            rc = -EINVAL;
            goto done;
        }
        if (mode == GIT_FILEMODE_TREE) {
            if (mkdirat(dir, name, 0700)) {
                rc = -errno;
                goto done;
            }
            fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
            if (fd < 0) {
                rc = -errno;
                goto done;
            }
            TRY(materialize(repo, oid, fd, depth + 1));
        } else if (mode == GIT_FILEMODE_BLOB || mode == GIT_FILEMODE_BLOB_EXECUTABLE) {
            GIT(git_blob_lookup(&blob, repo, oid));
            fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                        mode == GIT_FILEMODE_BLOB ? 0400 : 0500);
            if (fd < 0) {
                rc = -errno;
                goto done;
            }
            const uint8_t *data = git_blob_rawcontent(blob);
            size_t n = git_blob_rawsize(blob);
            while (n) {
                ssize_t k = write(fd, data, n);
                if (k < 0 && errno == EINTR)
                    continue;
                if (k <= 0) {
                    rc = k ? -errno : -EIO;
                    goto done;
                }
                data += k;
                n -= k;
            }
            git_blob_free(blob);
            blob = NULL;
        } else {
            rc = -ENOTSUP;
            goto done;
        }
        int status = close(fd);
        fd = -1;
        if (status) {
            rc = -errno;
            goto done;
        }
    }
done:
    if (fd >= 0)
        close(fd);
    git_blob_free(blob);
    git_tree_free(tree);
    return rc;
}

static int preview(Store *db, const git_oid *oid, const char *cat) {
    int rc = 0;
    if (!cat) {
        char temp[] = "/tmp/git-collab-XXXXXX";
        if (!mkdtemp(temp))
            return -errno;
        int fd = open(temp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        rc = fd < 0 ? -errno : materialize(db->repo, oid, fd, 0);
        if (fd >= 0)
            close(fd);
        if (!rc)
            puts(temp);
        else
            fprintf(stderr, "Incomplete preview at %s\n", temp);
        return rc;
    }
    git_tree *tree = NULL;
    git_tree_entry *entry = NULL;
    git_blob *blob = NULL;
    GIT(git_tree_lookup(&tree, db->repo, oid));
    GIT(git_tree_entry_bypath(&entry, tree, cat + 1));
    if (git_tree_entry_type(entry) != GIT_OBJECT_BLOB) {
        rc = -EISDIR;
        goto done;
    }
    GIT(git_blob_lookup(&blob, db->repo, git_tree_entry_id(entry)));
    size_t n = git_blob_rawsize(blob);
    if (n && fwrite(git_blob_rawcontent(blob), 1, n, stdout) != n)
        rc = -EIO;
done:
    git_blob_free(blob);
    git_tree_entry_free(entry);
    git_tree_free(tree);
    return rc;
}

int history_command(int argc, char **argv, const char *dir) {
    Options o = {0};
    int rc = parse(argc, argv, &o);
    if (rc)
        return rc;
    Export head = {0}, reply = {0};
    git_repository *git = NULL;
    git_reference *branch = NULL;
    char *path = NULL;
    Store db = {0};
    int reader = open(dir, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (reader < 0)
        return -errno;
    if (flock(reader, LOCK_SH)) {
        rc = -errno;
        goto done;
    }
    GIT(git_repository_open(&git, dir));
    int status = call_mount(dir, HISTORY, NULL, &head);
    bool offline = status == -ECONNREFUSED || status == -ENOENT;
    const char *name = head.header.branch;
    if (offline && !o.restore) {
        GIT(git_reference_lookup(&branch, git, "HEAD"));
        name = git_reference_symbolic_target(branch);
        if (!name || strncmp(name, "refs/heads/", 11)) {
            rc = -ESTALE;
            goto done;
        }
        name += 11;
    } else if (status) {
        rc = status;
        goto done;
    }
    git_oid key;
    TRY(project_selected(reader, name, &key, NULL));
    if (asprintf(&path, "%scollab/%s.git", dir, git_oid_tostr_s(&key)) < 0) {
        path = NULL;
        rc = -ENOMEM;
        goto done;
    }
    if (offline) {
        /* Recover the private WAL if needed, without scanning the checkout. */
        TRY(store_open(&db, path));
        TRY(store_claim_mount(&db));
        TRY(finish_undo(&db));
        TRY(view_tree(&db, &head.header.staged));
    } else {
        TRY(store_history(&db, path, head.heads, head.header.heads));
    }
    if (getenv("GIT_COLLAB_TRACE"))
        fprintf(stderr, "archive prefix=%zu operations=%zu\n", db.cached, db.ops.count);
    if (o.log) {
        rc = show_log(&db, &o);
        goto done;
    }
    git_oid target;
    TRY(resolve_snapshot(&db, git, &o, &target));
    TRY(pin_snapshot(db.repo, &target, NULL));
    if (o.restore) {
        Request req = {.op = RESTORE, .tip = head.header.staged, .legacy = target};
        if (!git_oid_is_zero(&o.expected) && !git_oid_equal(&o.expected, &req.tip)) {
            rc = -ESTALE;
            goto done;
        }
        TRY(request_mount(dir, req, NULL, &reply));
        printf("restored=snapshot:%s\n", git_oid_tostr_s(&target));
        printf("previous=snapshot:%s\n", git_oid_tostr_s(&req.tip));
    } else {
        if (!o.cat) {
            fprintf(stderr, "snapshot:%s\n", git_oid_tostr_s(&target));
            fprintf(stderr, "live=%s\n", git_oid_tostr_s(&head.header.staged));
        }
        rc = preview(&db, &target, o.cat);
    }
done:
    close(reader);
    free(path);
    export_free(&head);
    export_free(&reply);
    if (db.repo)
        store_close(&db);
    git_reference_free(branch);
    git_repository_free(git);
    return rc;
}
