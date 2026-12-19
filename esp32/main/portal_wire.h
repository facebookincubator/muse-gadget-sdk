// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define PORTAL_ORIGIN "http://192.168.4.1"
#define PORTAL_IP "192.168.4.1"
#define PORTAL_HEADER_MAX 3072
#define PORTAL_REQUEST_MAX (PORTAL_HEADER_MAX + 97)
typedef struct {char ssid[33]; char password[65];} portal_join_t;
typedef enum { WIRE_MORE, WIRE_REDIRECT, WIRE_PAGE, WIRE_NETWORKS, WIRE_JOIN, WIRE_DENY } portal_action_t;

size_t portal_dns(uint8_t *packet, size_t n, size_t cap);
portal_action_t portal_parse(const char *buf, size_t size, const char *ticket, portal_join_t *join);
bool portal_utf8(const uint8_t *src, size_t len);
