#pragma once
#include <openssl/evp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { KEY_BYTES = 32, SIGNATURE_BYTES = 64, SDP_LIMIT = 65536 };
typedef struct {
    EVP_PKEY *key, *remote;
    unsigned char pub[KEY_BYTES], other[KEY_BYTES], room[KEY_BYTES];
    bool offer;
} Identity;
typedef struct {
    unsigned char ours[KEY_BYTES], theirs[KEY_BYTES];
} Challenges;

int identity_load(Identity *, const char *repo);
int identity_pin(Identity *, const char *hex);
bool identity_auth(const Identity *, const Challenges *, bool sign, const char *sdp,
                   size_t length, unsigned char *signature);
