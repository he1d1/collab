#include "invite.h"
#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* One local Ed25519 identity per bare repo. Never store the seed in the
 * replicated tree, Git objects, command line, or signaling messages. */
static int seed_file(int dir, unsigned char seed[KEY_BYTES]) {
    const char *name = "gitrope.rtc.key";
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        if (RAND_priv_bytes(seed, KEY_BYTES) != 1)
            return -EIO;
        fd = openat(dir, name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0)
            return -errno;
        int rc = 0;
        if (write(fd, seed, KEY_BYTES) != KEY_BYTES || fsync(fd) || fsync(dir))
            rc = -EIO;
        if (close(fd))
            rc = -EIO;
        return rc;
    }
    if (fd < 0)
        return -errno;
    struct stat st;
    int rc = 0;
    if (fstat(fd, &st) < 0)
        rc = -errno;
    else if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) ||
             st.st_nlink != 1)
        rc = -EACCES;
    else if (st.st_size != KEY_BYTES || read(fd, seed, KEY_BYTES) != KEY_BYTES)
        rc = -EBADMSG;
    close(fd);
    return rc;
}

int identity_load(Identity *id, const char *repo) {
    int dir = open(repo, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0)
        return -errno;
    /* Refuse a mountpoint or ordinary working directory. A seed created
     * there could otherwise become a replicated file. */
    struct stat st;
    if (fstatat(dir, "HEAD", &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
        fstatat(dir, "objects", &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode) ||
        fstatat(dir, "refs", &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode)) {
        close(dir);
        return -ENOTDIR;
    }
    unsigned char seed[KEY_BYTES];
    /* Concurrent "id" and "connect" must never observe a partial seed. */
    int lock = openat(dir, "gitrope.rtc.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    int rc = lock < 0 || flock(lock, LOCK_EX) ? -errno : seed_file(dir, seed);
    if (lock >= 0)
        close(lock);
    close(dir);
    if (!rc)
        rc = identity_seed(id, seed);
    OPENSSL_cleanse(seed, sizeof(seed));
    return rc;
}

void identity_hex(char out[65], const unsigned char *key) {
    const char hex[] = "0123456789abcdef";
    for (int i = 0; i < KEY_BYTES; i++) {
        out[i * 2] = hex[key[i] >> 4];
        out[i * 2 + 1] = hex[key[i] & 15];
    }
    out[64] = 0;
}

int identity_seed(Identity *id, const unsigned char *seed) {
    id->key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, KEY_BYTES);
    size_t n = KEY_BYTES;
    return id->key && EVP_PKEY_get_raw_public_key(id->key, id->pub, &n) == 1 && n == KEY_BYTES
               ? 0
               : -EIO;
}

int identity_pin(Identity *id, const char *hex) {
    if (strlen(hex) != KEY_BYTES * 2)
        return -EINVAL;
    for (int i = 0; i < KEY_BYTES; i++) {
        int a = OPENSSL_hexchar2int(hex[2 * i]), b = OPENSSL_hexchar2int(hex[2 * i + 1]);
        if (a < 0 || b < 0)
            return -EINVAL;
        id->other[i] = a * 16 + b;
    }
    int order = memcmp(id->pub, id->other, KEY_BYTES);
    if (!order)
        return -EINVAL;
    id->offer = order < 0;
    id->remote = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, id->other, KEY_BYTES);
    unsigned char pair[KEY_BYTES * 2];
    memcpy(pair, id->offer ? id->pub : id->other, KEY_BYTES);
    memcpy(pair + KEY_BYTES, id->offer ? id->other : id->pub, KEY_BYTES);
    return id->remote && EVP_Digest(pair, sizeof(pair), id->room, NULL, EVP_sha256(), NULL) == 1
               ? 0
               : -EIO;
}

/* Authenticate the entire SDP, including the DTLS fingerprint and ICE
 * candidates. Bind it to both keys and both fresh challenges so an old
 * offer or answer cannot be replayed by the introduction service. */
bool identity_auth(const Identity *id, const Challenges *c, bool sign, const char *sdp,
                   size_t length, unsigned char *signature) {
    if (length > SDP_LIMIT)
        return false;
    unsigned char message[5 + 4 * KEY_BYTES + SDP_LIMIT];
    unsigned char *p = message;
    memcpy(p, "GRTC1", 5);
    p += 5;
    memcpy(p, sign ? id->pub : id->other, KEY_BYTES);
    p += KEY_BYTES;
    memcpy(p, sign ? id->other : id->pub, KEY_BYTES);
    p += KEY_BYTES;
    memcpy(p, sign ? c->ours : c->theirs, KEY_BYTES);
    p += KEY_BYTES;
    memcpy(p, sign ? c->theirs : c->ours, KEY_BYTES);
    p += KEY_BYTES;
    memcpy(p, sdp, length);
    size_t n = p - message + length, bytes = SIGNATURE_BYTES;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx)
        return false;
    bool ok;
    if (sign)
        ok = EVP_DigestSignInit(ctx, NULL, NULL, NULL, id->key) == 1 &&
             EVP_DigestSign(ctx, signature, &bytes, message, n) == 1 &&
             bytes == SIGNATURE_BYTES;
    else
        ok = EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, id->remote) == 1 &&
             EVP_DigestVerify(ctx, signature, bytes, message, n) == 1;
    EVP_MD_CTX_free(ctx);
    return ok;
}
