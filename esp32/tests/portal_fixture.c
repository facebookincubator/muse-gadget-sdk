// SPDX-License-Identifier: Apache-2.0
// Loopback fixture for the actual firmware HTTP and DNS handlers.
#include "portal_server.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned port(int fd) {
    struct sockaddr_in addr;
    socklen_t n = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &n)) exit(2);
    return ntohs(addr.sin_port);
}

int main(void) {
    static portal_server_t server;
    portal_join_t join = {0};
    if (!portal_listen(&server, "127.0.0.1", 0, 0)) return 2;
    printf("%u %u\n", port(server.http), port(server.dns));
    fflush(stdout);
    int rc;
    do {
        rc = portal_poll(&server, "phone page", "{\"ticket\":\"test\",\"aps\":[]}", "test", &join);
    } while (!rc);
    portal_shutdown(&server);
    if (rc != 1) return 3;
    for (size_t i = 0; i < sizeof(server.request); i++) if (server.request[i]) return 4;
    return strcmp(join.ssid, getenv("TEST_SSID")) || strcmp(join.password, getenv("TEST_KEY"));
}
