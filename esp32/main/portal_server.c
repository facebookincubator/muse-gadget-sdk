// SPDX-License-Identifier: Apache-2.0
#include "portal_server.h"
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

static int listener(const char *address, unsigned port, int type) {
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (inet_pton(AF_INET, address, &addr.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (fd >= FD_SETSIZE || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        (type == SOCK_STREAM && listen(fd, 3))) {
        close(fd);
        return -1;
    }
    return fd;
}

void portal_shutdown(portal_server_t *s) {
    if (s->http >= 0) close(s->http);
    if (s->dns >= 0) close(s->dns);
    s->http = s->dns = -1;
}

bool portal_listen(portal_server_t *s, const char *address, unsigned http_port, unsigned dns_port) {
    s->http = listener(address, http_port, SOCK_STREAM);
    s->dns = listener(address, dns_port, SOCK_DGRAM);
    if (s->http >= 0 && s->dns >= 0) return true;
    portal_shutdown(s);
    return false;
}

static bool send_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t sent = send(fd, p, n, 0);
        if (sent <= 0) return false;
        p += sent;
        n -= sent;
    }
    return true;
}

static void reply(int fd, const char *status, const char *type, const char *body) {
    char header[512];
    size_t len = strlen(body);
    int n = snprintf(header,sizeof(header),
        "HTTP/1.1 %s\r\nConnection: close\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'none'; connect-src 'self'; style-src 'unsafe-inline'; "
        "script-src 'unsafe-inline'; form-action 'none'; frame-ancestors 'none'; base-uri 'none'\r\n"
        "Content-Type: %s; charset=utf-8\r\nContent-Length: %u\r\n\r\n",status,type,(unsigned)len);
    if (n > 0 && n < (int)sizeof(header) && send_all(fd,header,n)) send_all(fd,body,len);
}

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

static bool handle(int fd, char *buf, const char *page, const char *networks, const char *ticket, portal_join_t *join) {
    struct timeval t = {.tv_usec = 500000};
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t))) return false;
    size_t used = 0;
    // Bound both stalled and slowly dribbled requests, including preconnected
    // browser sockets. A new page load can retry without restarting the AP.
    int64_t deadline = monotonic_ms() + 4000;
    while (used < PORTAL_REQUEST_MAX) {
        int64_t left = deadline - monotonic_ms();
        if (left <= 0) return false;
        t.tv_usec = (left < 500 ? left : 500) * 1000;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t))) return false;
        ssize_t got = recv(fd, buf+used, PORTAL_REQUEST_MAX-used, 0);
        if (got <= 0 || monotonic_ms() >= deadline) return false;
        used += got;
        switch (portal_parse(buf,used,ticket,join)) {
        case WIRE_MORE: continue;
        case WIRE_PAGE: reply(fd,"200 OK","text/html",page); return false;
        case WIRE_NETWORKS: reply(fd,"200 OK","application/json",networks); return false;
        case WIRE_JOIN: reply(fd,"202 Accepted","text/plain","Confirm on gadget"); return true;
        case WIRE_REDIRECT:
            reply(fd,"302 Found\r\nLocation: " PORTAL_ORIGIN "/","text/plain","Open " PORTAL_ORIGIN);
            return false;
        default: reply(fd,"400 Bad Request","text/plain","Check connection and details"); return false;
        }
    }
    return false;
}

int portal_poll(portal_server_t *s, const char *page, const char *networks, const char *ticket, portal_join_t *join) {
    fd_set inputs;
    FD_ZERO(&inputs);
    FD_SET(s->http, &inputs);
    FD_SET(s->dns, &inputs);
    struct timeval wait = {.tv_usec=200000};
    int rc = select((s->http > s->dns ? s->http : s->dns)+1, &inputs, NULL, NULL, &wait);
    if (rc < 0) return errno == EINTR ? 0 : -1;
    if (!rc) return 0;
    if (FD_ISSET(s->dns,&inputs)) {
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        ssize_t n = recvfrom(s->dns,s->packet,sizeof(s->packet),0,(struct sockaddr *)&from,&size);
        size_t len = n > 0 ? portal_dns(s->packet,n,sizeof(s->packet)) : 0;
        if (len) sendto(s->dns,s->packet,len,0,(struct sockaddr *)&from,size);
    }
    if (!FD_ISSET(s->http,&inputs)) return 0;
    int client = accept(s->http,NULL,NULL);
    if (client < 0) return 0;
    bool joined = handle(client,s->request,page,networks,ticket,join);
    close(client);
    volatile char *p = s->request;
    for (size_t i = 0; i < sizeof(s->request); ++i) p[i] = 0;
    return joined ? 1 : 0;
}
