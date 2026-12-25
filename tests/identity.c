#include "identity.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    assert(argc == 3);
    Identity a = {0}, b = {0};
    assert(!identity_load(&a, argv[1]) && !identity_load(&b, argv[2]));
    char hex_a[65], hex_b[65];
    for (int i = 0; i < KEY_BYTES; i++) {
        sprintf(hex_a + 2 * i, "%02x", a.pub[i]);
        sprintf(hex_b + 2 * i, "%02x", b.pub[i]);
    }
    assert(!identity_pin(&a, hex_b) && !identity_pin(&b, hex_a));
    assert(a.offer != b.offer && !memcmp(a.room, b.room, KEY_BYTES));
    Challenges ca = {.ours = {1}, .theirs = {2}}, cb = {.ours = {2}, .theirs = {1}};
    unsigned char sig[SIGNATURE_BYTES];
    const char *sdp = "a=fingerprint:sha-256 test\r\n";
    size_t n = strlen(sdp);
    assert(identity_auth(&a, &ca, true, sdp, n, sig));
    assert(identity_auth(&b, &cb, false, sdp, n, sig));
    assert(!identity_auth(&b, &cb, false, sdp, n - 1, sig));
    assert(!identity_auth(&a, &ca, false, sdp, n, sig));
    cb.ours[0]++;
    assert(!identity_auth(&b, &cb, false, sdp, n, sig));
    cb.ours[0]--;
    cb.theirs[0]++;
    assert(!identity_auth(&b, &cb, false, sdp, n, sig));
    EVP_PKEY_free(a.key);
    EVP_PKEY_free(a.remote);
    EVP_PKEY_free(b.key);
    EVP_PKEY_free(b.remote);
    puts("ok  signed WebRTC description, changed payload, wrong signer and stale challenges");
}
