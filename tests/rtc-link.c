/* Test build only. Bind ICE to one loopback port and advertise the test
 * network's loopback port before signing. DTLS, SCTP, signaling and all
 * verification use the ordinary connector. No machine network settings. */
#include <rtc/rtc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int port(const char *key) {
    const char *s = getenv(key);
    int n = s ? atoi(s) : 0;
    if (n < 1024 || n > 65535)
        exit(2);
    return n;
}

static int local_peer(const rtcConfiguration *config) {
    rtcConfiguration cfg = *config;
    cfg.bindAddress = "127.0.0.1";
    cfg.portRangeBegin = cfg.portRangeEnd = port("TEST_ICE_PORT");
    return rtcCreatePeerConnection(&cfg);
}

static int local_description(int pc, char *sdp, int size) {
    if (rtcGetLocalDescription(pc, sdp, size) < 0)
        return -1;
    char *candidate = strstr(sdp, "a=candidate:");
    char *addr = candidate ? strstr(candidate, " 127.0.0.1 ") : NULL;
    if (!addr || strstr(candidate + 1, "a=candidate:"))
        return -1;
    char *start = addr + strlen(" 127.0.0.1 ");
    char *end = strchr(start, ' ');
    char number[8];
    int n = snprintf(number, sizeof(number), "%d", port("TEST_LINK_PORT"));
    if (!end || atoi(start) != port("TEST_ICE_PORT") ||
        start - sdp + n + strlen(end) >= (size_t)size)
        return -1;
    memmove(start + n, end, strlen(end) + 1);
    memcpy(start, number, n);
    return strlen(sdp) + 1;
}

#define rtcCreatePeerConnection local_peer
#define rtcGetLocalDescription local_description
#include "../src/rtc.c"
