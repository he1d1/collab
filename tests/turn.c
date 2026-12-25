#include <juice/juice.h>
#include <stdio.h>
#include <unistd.h>

/* A loopback host can otherwise learn a direct peer-reflexive route.
 * Simulate two restrictive NATs by accepting only allocation-to-allocation
 * datagrams at the relay ports. Keep libjuice's own permission checks. */
#include "server.h"
#include "udp.h"

static int receive(juice_server_t *s, socket_t fd, char *buf, size_t size, addr_record_t *from) {
    for (;;) {
        int n = udp_recvfrom(fd, buf, size, from);
        if (n < 0 || fd == s->sock)
            return n;
        for (int i = 0; i < s->allocs_count; i++) {
            server_turn_alloc_t *a = s->allocs + i;
            if (a->state == SERVER_TURN_ALLOC_FULL &&
                udp_get_port(a->sock) == addr_get_port((struct sockaddr *)&from->addr))
                return n;
        }
    }
}
#define udp_recvfrom(...) receive(server, __VA_ARGS__)
#include "server.c"
#undef udp_recvfrom

int main(void) {
    char password[65];
    if (scanf("%64s", password) != 1)
        return 1;
    juice_server_credentials_t cred = {"test", password, 8};
    juice_server_config_t cfg = {.credentials = &cred, .credentials_count = 1,
        .max_allocations = 8, .max_peers = 8, .bind_address = "127.0.0.1",
        .external_address = "127.0.0.1", .realm = "collab.test"};
    juice_server_t *server = juice_server_create(&cfg);
    if (!server)
        return 1;
    printf("%u\n", juice_server_get_port(server));
    fflush(stdout);
    while (getchar() != EOF) {}
    juice_server_destroy(server);
    return 0;
}
