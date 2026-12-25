/* macFUSE 5.5 disables fuse_session_custom_io. Exercise the actual inode
 * callbacks with a request recorder in the test executable only. */
#include "vfs.h"
#include <assert.h>

static Store *store;
static int result;
static fuse_ino_t created;
static size_t bytes;
static char data[64];

void *fuse_req_userdata(fuse_req_t req) {
    (void)req;
    return store;
}
int fuse_reply_err(fuse_req_t req, int err) {
    (void)req;
    result = err;
    return 0;
}
int fuse_reply_create(fuse_req_t req, const struct fuse_entry_param *entry,
                      const struct fuse_file_info *fi) {
    assert(fi->fh == entry->ino && fi->direct_io);
    created = entry->ino;
    return fuse_reply_err(req, 0);
}
int fuse_reply_write(fuse_req_t req, size_t size) {
    bytes = size;
    return fuse_reply_err(req, 0);
}
int fuse_reply_buf(fuse_req_t req, const char *buf, size_t size) {
    assert(size <= sizeof(data));
    memcpy(data, buf, size);
    bytes = size;
    return fuse_reply_err(req, 0);
}

#define CALL(op, ...) do { result = -1; inode_ops.op(NULL, __VA_ARGS__); assert(!result); } while (0)
void mac_callbacks(Store *db) {
    store = db;
    struct fuse_file_info file = {.flags = O_RDWR};
    CALL(create, 1, "wire", 0644, &file);
    assert(created > 1);
    CALL(write, created, "a\0bcd", 5, 0, &file);
    assert(bytes == 5);
    CALL(read, created, 4, 1, &file);
    assert(bytes == 4 && !memcmp(data, "\0bcd", 4));
    CALL(rename, 1, "wire", 1, "moved", 0);
    CALL(unlink, 1, "moved");
    CALL(read, created, 5, 0, &file);
    assert(bytes == 5 && !memcmp(data, "a\0bcd", 5));
    CALL(release, created, &file);
    store = NULL;
    puts("ok  macFUSE create, binary write, read, rename, unlink and open handle");
}
