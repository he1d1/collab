#include "project.h"
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <limits.h>
#include <stdatomic.h>

/* Never pass repository state to the callback. Each pipe record is one
 * atomic write. An empty name or a dropped record requests a full audit. */
typedef struct MacWatch {
    FSEventStreamRef stream;
    dispatch_queue_t queue;
    int writer;
    atomic_bool overflow;
    size_t prefix;
    char root[PATH_MAX];
} MacWatch;

static void events(ConstFSEventStreamRef stream, void *context, size_t count, void *paths,
                   const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)stream;
    (void)ids;
    MacWatch *m = context;
    char **names = paths;
    for (size_t i = 0; i < count; i++) {
        char hint[PIPE_BUF] = {0};
        const char *path = names[i];
        if (!(flags[i] & (kFSEventStreamEventFlagMustScanSubDirs |
                          kFSEventStreamEventFlagRootChanged |
                          kFSEventStreamEventFlagUserDropped |
                          kFSEventStreamEventFlagKernelDropped)) &&
            !strncmp(path, m->root, m->prefix) && path[m->prefix] == '/') {
            path += m->prefix + 1;
            if (!strncmp(path, ".git/", 5)) {
                if (strcmp(path, ".git/index"))
                    continue;
            } else if (!(flags[i] & kFSEventStreamEventFlagItemIsDir) &&
                       strlen(path) < sizeof(hint))
                strcpy(hint, path);
        }
        if (write(m->writer, hint, sizeof(hint)) != sizeof(hint)) {
            atomic_store(&m->overflow, true);
            return;
        }
        if (!hint[0])
            return;
    }
}

static void drained(void *unused) { (void)unused; }

void mac_watch_stop(Project *p) {
    MacWatch *m = p->mac;
    if (!m)
        return;
    FSEventStreamStop(m->stream);
    FSEventStreamInvalidate(m->stream);
    dispatch_sync_f(m->queue, NULL, drained);
    FSEventStreamRelease(m->stream);
    dispatch_release(m->queue);
    close(m->writer);
    free(m);
    p->mac = NULL;
}

void mac_watch_start(Project *p) {
    if (p->root < 0 || p->untracked || p->mac)
        return;
    MacWatch *m = calloc(1, sizeof(*m));
    if (!m)
        return;
    atomic_init(&m->overflow, false);
    int pipefd[2];
    if (fcntl(p->root, F_GETPATH, m->root) || mac_pipe(pipefd)) {
        free(m);
        return;
    }
    m->prefix = strlen(m->root);
    m->writer = pipefd[1];
    CFStringRef root = CFStringCreateWithFileSystemRepresentation(NULL, m->root);
    if (!root)
        goto failed;
    CFArrayRef roots = CFArrayCreate(NULL, (const void **)&root, 1, &kCFTypeArrayCallBacks);
    CFRelease(root);
    if (!roots)
        goto failed;
    FSEventStreamContext context = {.info = m};
    m->stream = FSEventStreamCreate(NULL, events, &context, roots,
                                    kFSEventStreamEventIdSinceNow, .02,
                                    kFSEventStreamCreateFlagFileEvents |
                                    kFSEventStreamCreateFlagNoDefer |
                                    kFSEventStreamCreateFlagWatchRoot);
    CFRelease(roots);
    if (!m->stream)
        goto failed;
    m->queue = dispatch_queue_create("git-collab.checkout", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(m->stream, m->queue);
    if (!FSEventStreamStart(m->stream)) {
        FSEventStreamInvalidate(m->stream);
        FSEventStreamRelease(m->stream);
        dispatch_release(m->queue);
        goto failed;
    }
    p->mac = m;
    p->watch = pipefd[0] + 1;
    p->scan_after = 0; /* close the gap between import and registration */
    return;
failed:
    close(pipefd[0]);
    close(pipefd[1]);
    free(m);
}

bool mac_watch_overflow(Project *p) {
    return atomic_exchange(&p->mac->overflow, false);
}
