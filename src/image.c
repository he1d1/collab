#include "internal.h"
#include <arpa/inet.h>
#include <openssl/evp.h>
#include <sys/mman.h>
#include <zlib.h>

/* GS01 has a single zlib member preceded by magic, the raw byte count
 * and the Git blob ID of the entire unpacked image. */
enum { PREFIX = 28, CHUNK = 65536 };

static EVP_MD_CTX *blob_digest(size_t len) {
    char header[40];
    int n = snprintf(header, sizeof(header), "blob %zu", len);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha1(), NULL) != 1 ||
        EVP_DigestUpdate(ctx, header, n + 1) != 1) {
        EVP_MD_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}

typedef struct {
    z_stream z;
    EVP_MD_CTX *hash;
    SeedImage image;
    size_t length;
    int error;
} Encoder;

void image_free(SeedImage *image) {
    if (image->capacity)
        munmap(image->data, image->capacity);
    *image = (SeedImage){0};
}

/* Grow only the compressed packet. The control protocol transfers
 * ownership of this buffer to the caller on successful completion. */
static int pump(Encoder *e, int flush) {
    z_stream *z = &e->z;
    do {
        size_t pos = PREFIX + z->total_out;
        if (pos >= e->image.capacity) {
            if (pos >= PACKET_LIMIT)
                return -EFBIG;
            size_t cap = e->image.capacity ? e->image.capacity * 2 : CHUNK;
            if (cap > PACKET_LIMIT)
                cap = PACKET_LIMIT;
#ifdef __APPLE__
            uint8_t *p = mmap(NULL, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p != MAP_FAILED && e->image.capacity) {
                memcpy(p, e->image.data, pos);
                munmap(e->image.data, e->image.capacity);
            }
#else
            uint8_t *p = e->image.capacity
                             ? mremap(e->image.data, e->image.capacity, cap, MREMAP_MAYMOVE)
                             : mmap(NULL, cap, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
            if (p == MAP_FAILED)
                return -errno;
            e->image.data = p;
            e->image.capacity = cap;
        }
        z->next_out = e->image.data + pos;
        z->avail_out = e->image.capacity - pos;
        int status = deflate(z, flush);
        if (status == Z_STREAM_END && flush == Z_FINISH)
            return 0;
        if (status != Z_OK)
            return -EIO;
    } while (z->avail_in || flush == Z_FINISH);
    return 0;
}

static CookieResult encode_chunk(void *ctx, const char *buf, CookieSize size) {
    Encoder *e = ctx;
    if (e->error)
        return 0;
    if ((size_t)size > e->length - e->z.total_in || EVP_DigestUpdate(e->hash, buf, size) != 1) {
        e->error = -EIO;
        return 0;
    }
    e->z.next_in = (Bytef *)buf;
    e->z.avail_in = size;
    e->error = pump(e, Z_NO_FLUSH);
    return e->error ? 0 : (ssize_t)size;
}

int image_pack(SeedImage *out, size_t length, int (*emit)(FILE *, void *), void *ctx) {
    if (length > MAX_IMAGE)
        return -EFBIG;
    Encoder e = {.length = length};
    if (deflateInit(&e.z, 1) != Z_OK)
        return -ENOMEM;
    int rc = -EIO;
    e.hash = blob_digest(length);
    if (!e.hash)
        goto done;
#ifdef __APPLE__
    FILE *f = funopen(&e, NULL, encode_chunk, NULL, NULL);
#else
    FILE *f = fopencookie(&e, "w", (cookie_io_functions_t){.write = encode_chunk});
#endif
    if (!f) {
        rc = -errno;
        goto done;
    }
    rc = emit(f, ctx);
    if (fclose(f) && !rc)
        rc = -EIO;
    if (e.error)
        rc = e.error;
    if (rc)
        goto done;
    if (e.z.total_in != length) {
        rc = -EIO;
        goto done;
    }
    TRY(pump(&e, Z_FINISH));
    uint32_t len = htonl(length);
    memcpy(e.image.data, "GS01", 4);
    memcpy(e.image.data + 4, &len, sizeof(len));
    if (EVP_DigestFinal_ex(e.hash, e.image.data + 8, NULL) != 1) {
        rc = -EIO;
        goto done;
    }
    e.image.size = PREFIX + e.z.total_out;
    *out = e.image;
    e.image = (SeedImage){0};
done:
    EVP_MD_CTX_free(e.hash);
    deflateEnd(&e.z);
    image_free(&e.image);
    return rc;
}

typedef struct {
    z_stream z;
    size_t length;
    bool ended;
} Decoder;

static CookieResult decode_chunk(void *ctx, char *buf, CookieSize size) {
    Decoder *d = ctx;
    if (d->ended || !size)
        return 0;
    z_stream *z = &d->z;
    z->next_out = (Bytef *)buf;
    z->avail_out = size > CHUNK ? CHUNK : size;
    size_t before = z->total_out;
    int status = inflate(z, Z_NO_FLUSH);
    d->ended = status == Z_STREAM_END;
    if (z->total_out > d->length || (d->ended ? z->avail_in != 0 || z->total_out != d->length
                                              : status != Z_OK || z->total_out == before)) {
        errno = EBADMSG;
        return -1;
    }
    return z->total_out - before;
}

static int close_decoder(void *ctx) {
    Decoder *d = ctx;
    inflateEnd(&d->z);
    free(d);
    return 0;
}

/* Verify before parsing any counts or creating Git objects. A second
 * pass over the same immutable packet costs an extra inflate but avoids
 * storing the unpacked history in memory or a staging file. */
int image_open(FILE **out, size_t *length, const uint8_t *packet, size_t size) {
    if (!packet || size <= PREFIX || size > PACKET_LIMIT || memcmp(packet, "GS01", 4))
        return -EBADMSG;
    uint32_t n;
    memcpy(&n, packet + 4, 4);
    n = ntohl(n);
    if (n < 48 || n > MAX_IMAGE)
        return -EFBIG;
    Decoder *d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    d->length = n;
    if (inflateInit(&d->z) != Z_OK) {
        free(d);
        return -ENOMEM;
    }
    int rc = -EIO;
    EVP_MD_CTX *hash = blob_digest(n);
    if (!hash)
        goto done;
    d->z.next_in = (Bytef *)(packet + PREFIX);
    d->z.avail_in = size - PREFIX;
    char buf[CHUNK];
    while (!d->ended) {
        ssize_t got = decode_chunk(d, buf, sizeof(buf));
        if (got < 0) {
            rc = -EBADMSG;
            goto done;
        }
        if (EVP_DigestUpdate(hash, buf, got) != 1)
            goto done;
    }
    uint8_t digest[EVP_MAX_MD_SIZE];
    if (EVP_DigestFinal_ex(hash, digest, NULL) != 1)
        goto done;
    if (memcmp(digest, packet + 8, 20)) {
        rc = -EBADMSG;
        goto done;
    }
    if (inflateReset(&d->z) != Z_OK)
        goto done;
    d->ended = false;
    d->z.next_in = (Bytef *)(packet + PREFIX);
    d->z.avail_in = size - PREFIX;
#ifdef __APPLE__
    *out = funopen(d, decode_chunk, NULL, NULL, close_decoder);
#else
    *out = fopencookie(d, "r",
                       (cookie_io_functions_t){.read = decode_chunk, .close = close_decoder});
#endif
    if (!*out) {
        rc = -errno;
        goto done;
    }
    *length = n;
    d = NULL;
    rc = 0;
done:
    if (d)
        close_decoder(d);
    EVP_MD_CTX_free(hash);
    return rc;
}
