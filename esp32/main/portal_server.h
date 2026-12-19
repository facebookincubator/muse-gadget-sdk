// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "portal_wire.h"

typedef struct {
    int dns, http;
    char request[PORTAL_REQUEST_MAX];
    uint8_t packet[512];
} portal_server_t;

bool portal_listen(portal_server_t *s, const char *address, unsigned http_port, unsigned dns_port);
void portal_shutdown(portal_server_t *s);
// One bounded poll. Returns 1 on a valid submission, 0 while waiting and -1 on error.
int portal_poll(portal_server_t *s, const char *page, const char *networks, const char *ticket, portal_join_t *join);
