#include "background.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

int background = -1;

int bg_open(const char *gitdir, bool owner) {
    struct stat st;
    if (stat(gitdir, &st))
        return -errno;
    char base[80], key[80];
    snprintf(base, sizeof(base), "/tmp/collab-sessions-%u", (unsigned)geteuid());
    snprintf(key, sizeof(key), "%llx-%llx", (unsigned long long)st.st_dev,
             (unsigned long long)st.st_ino);
    if (owner && mkdir(base, 0700) && errno != EEXIST)
        return -errno;
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int root = open(base, flags);
    if (root < 0)
        return -errno;
    if (fstat(root, &st) || st.st_uid != geteuid() || (st.st_mode & 077)) {
        close(root);
        return -EACCES;
    }
    if (owner && mkdirat(root, key, 0700) && errno != EEXIST) {
        int rc = -errno;
        close(root);
        return rc;
    }
    int fd = openat(root, key, flags);
    int rc = -errno;
    close(root);
    if (fd < 0)
        return rc;
    if (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 077))
        rc = -EACCES;
    else if (flock(fd, (owner ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) {
        if (owner)
            return fd;
        rc = -ENOENT;
    } else if (errno == EWOULDBLOCK) {
        if (!owner)
            return fd;
        rc = -EBUSY;
    } else
        rc = -errno;
    close(fd);
    return rc;
}

int bg_put(int dir, const char *name, const char *text) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), ".%s.%ld", name, (long)getpid());
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    size_t len = strlen(text);
    int rc = write(fd, text, len) == (ssize_t)len ? 0 : -EIO;
    close(fd);
    if (!rc && renameat(dir, tmp, dir, name))
        rc = -errno;
    if (rc)
        unlinkat(dir, tmp, 0);
    return rc;
}

int bg_get(int dir, const char *name, char *data, size_t size) {
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat st;
    int rc = -EINVAL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        !(st.st_mode & 077) && st.st_size >= 0 && (size_t)st.st_size < size &&
        read(fd, data, st.st_size) == st.st_size) {
        data[st.st_size] = 0;
        rc = 0;
    }
    close(fd);
    return rc;
}
