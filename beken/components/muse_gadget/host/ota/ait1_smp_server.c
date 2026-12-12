/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * ait1_smp_server.c: the AIT1 update path as a host "device" on the
 * conformance link (the SMP core's smp/conformance/smplink.py): the shared
 * core (mg_smp.c, unchanged) over the BK7258 engine (mg_bk_ota.c) on
 * the host flash, with the board's SMP config (MG_BK_SMP_*), a model of the
 * installed bootloader at every reset, and power cuts on demand.
 *
 * smplink.py's frame types 0x00-0x09, plus:
 *   0x0b         power cut now (no orderly anything: RAM gone, then boot)
 *   0x0c u32 LE  power cut at the n-th flash erase/program from now
 *   0x0d         the owner changed (a re-setup, Forget, unpair): what mg_bk_smp.c does on the worker; the link stays,
 *                its proof ends, and the engine's claim writes nothing more (the board port's check)
 * Status (0x07) JSON: running image, boots, memory held, engine phase, the
 * bootloader's last result, flash writes outside the allowed ranges.
 *
 * --auth unproven: a release build's gate (mg_bk_smp.c pf_may_change): only a
 * connection whose token proof matched may change the image; the link's 0x09
 * frame stands for the proof, and a disconnect or a boot ends it. Without
 * --auth, as a bench build: any connection.
 *
 *     ait1_smp_server --factory IMAGE [--port N] [--boot-ms N] [--bootloader-region FILE] [--quiet]
 *                     [--auth unproven]
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "mg_smp.h"
#include "sim.h"

static struct {
	int port, boot_ms, quiet, auth;
	const char *factory, *region;
} opt = {.port = 0, .boot_ms = 300};

static uint32_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static uint32_t t0;

static void logf_(const char *fmt, ...)
{
	if (opt.quiet) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[%7.3f] ", (now_ms() - t0) / 1000.0);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

/* ---- the link ---- */
static int sock = -1;
static struct sockaddr_in peer;
static bool have_peer, connected, down, proven;
static uint16_t mtu = 23;
static int drop_next;
static uint32_t up_at, reset_at, boots, sends;
static int bl_last = -1;

static void link_send(uint8_t type, const uint8_t *b, size_t n)
{
	uint8_t d[1 + 2048];
	if (!have_peer || n > sizeof(d) - 1) {
		return;
	}
	d[0] = type;
	if (n) {
		memcpy(d + 1, b, n);
	}
	sendto(sock, d, n + 1, 0, (struct sockaddr *)&peer, sizeof(peer));
}

/* ---- the platform the board's glue provides (mg_bk_smp.c), on the host ---- */
static int pf_send(void *ctx, const uint8_t *buf, uint16_t n)
{
	(void)ctx;
	if (!connected || sim_dead()) {
		return -1;
	}
	if (n > mtu - 3 || n > 512) {
		logf_("BUG: notification of %u bytes over min(MTU-3, 512) at MTU %u", n, mtu);
		abort();
	}
	sends++;
	link_send(0x00, buf, n);
	return 0;
}

static uint16_t pf_mtu(void *ctx)
{
	(void)ctx;
	return mtu > 515 ? 515 : mtu;
}

static void pf_reset(void *ctx)
{
	(void)ctx;
	if (!reset_at) {
		reset_at = now_ms() + 50;
		logf_("reset: scheduled (disconnect, then reboot)");
	}
}

static bool claimed, media_stopped;

static bool pf_claim(void *ctx, bool c)
{
	(void)ctx;
	claimed = sim_claim_held = c;
	sim_claim_gen = sim_owner_gen;
	return true;
}

static void pf_media_stop(void *ctx)
{
	(void)ctx;
	media_stopped = true;
}

static void *mem_block[2];
static uint32_t mem_size[2];
static unsigned mem_fail_next, mem_allocs;

static void *pf_mem_get(void *ctx, uint8_t kind, uint32_t size)
{
	(void)ctx;
	if (kind > 1 || mem_block[kind]) {
		logf_("BUG: mem_get kind %u while one is out", kind);
		abort();
	}
	if (mem_fail_next) {
		mem_fail_next--;
		return NULL;
	}
	mem_block[kind] = malloc(size);
	memset(mem_block[kind], 0xA5, size);
	mem_size[kind] = size;
	mem_allocs++;
	return mem_block[kind];
}

static void pf_mem_put(void *ctx, uint8_t kind, void *block)
{
	(void)ctx;
	if (kind > 1 || block != mem_block[kind]) {
		logf_("BUG: mem_put of a block that isn't out");
		abort();
	}
	free(block);
	mem_block[kind] = NULL;
	mem_size[kind] = 0;
}

static uint32_t pf_now(void *ctx)
{
	(void)ctx;
	return now_ms();
}

static void pf_log(void *ctx, const char *line)
{
	(void)ctx;
	logf_("%s", line);
}

/* --auth: a release build's gate, this connection's token proof (the link's 0x09 frame). */
static bool pf_may_change(void *ctx, uint8_t op)
{
	(void)ctx;
	(void)op;
	return proven;
}

static const mg_smp_config_t cfg = {
	.slot_size = MG_BK_SMP_SLOT,
	.buf_size = MG_BK_SMP_BUF,
	.rx_slots = 1,
	.buf_count = MG_BK_SMP_BUF_COUNT,
	.max_writes = MG_BK_SMP_MAX_WRITES,
	.inline_rx = 1,
	.resume_hold_s = MG_BK_SMP_RESUME_S,
};

static mg_smp_platform_t platform = {
	.send = pf_send,
	.mtu = pf_mtu,
	.record_get = mg_bk_ota_record_get,
	.record_put = mg_bk_ota_record_put,
	.running_id = mg_bk_ota_running_id,
	.reset = pf_reset,
	.ota_claim = pf_claim,
	.media_stop = pf_media_stop,
	.mem_get = pf_mem_get,
	.mem_put = pf_mem_put,
	.now_ms = pf_now,
	.log = pf_log,
};

static const mg_smp_env_t env = {&cfg, &platform, &mg_bk_ota_backend};

/* ---- boot ---- */
static void boot(void)
{
	sim_power_on();
	boots++;
	int r = sim_bootloader(-1);
	while (r == BL_CUT) {
		r = sim_bootloader(-1);
	}
	bl_last = r;
	for (int k = 0; k < 2; k++) {
		free(mem_block[k]);
		mem_block[k] = NULL;
		mem_size[k] = 0;
	}
	sim_free_all();
	mg_smp_test_reboot();
	claimed = media_stopped = proven = sim_claim_held = false;
	const mg_bk_image_id_t *run = sim_running();
	logf_("boot %u: bootloader %s, running %.8s %.16s build %08x", boots, sim_bl_name(r), run->model, run->version,
	      (unsigned)run->build_id);
}

static void power_cut(void)
{
	logf_("POWER CUT");
	if (connected) {
		link_send(0x02, NULL, 0);
		connected = false;
	}
	down = true;
	reset_at = 0;
	up_at = now_ms() + (uint32_t)opt.boot_ms;
}

static void status(void)
{
	const mg_bk_image_id_t *run = sim_running();
	mg_bk_ota_status_t st;
	mg_bk_ota_status(&st);
	char j[1024];
	int n = snprintf(j, sizeof(j),
			 "{\"model\":\"%.8s\",\"version\":\"%.16s\",\"build_id\":%u,\"boots\":%u,\"bl\":\"%s\","
			 "\"app_len\":%u,\"app_fnv\":%u,\"held\":%u,\"core_held\":%u,\"engine_held\":%u,\"idle\":%s,"
			 "\"phase\":%u,\"done\":%u,\"total\":%u,\"claimed\":%s,\"media_stopped\":%s,\"violations\":%u,"
			 "\"bad_programs\":%u,\"flash_ops\":%ld,\"upload_active\":%s}",
			 run->model, run->version, (unsigned)run->build_id, boots, bl_last < 0 ? "-" : sim_bl_name(bl_last),
			 (unsigned)sim_app_len, (unsigned)sim_fnv(sim_app, sim_app_len), mem_size[0] + mem_size[1] + sim_held(),
			 mg_smp_held(&env), sim_held(), mg_smp_idle() ? "true" : "false", st.phase, (unsigned)st.done,
			 (unsigned)st.total, claimed ? "true" : "false", media_stopped ? "true" : "false", sim_violations(),
			 sim_bad_programs(), sim_ops(), mg_smp_upload_active() ? "true" : "false");
	link_send(0x07, (const uint8_t *)j, (size_t)n);
}

static uint8_t *read_file(const char *path, uint32_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		perror(path);
		exit(2);
	}
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc((size_t)len + 1);
	if (fread(b, 1, (size_t)len, f) != (size_t)len) {
		exit(2);
	}
	fclose(f);
	*n = (uint32_t)len;
	return b;
}

static volatile sig_atomic_t stop;
static void on_sig(int s)
{
	(void)s;
	stop = 1;
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";
		if (!strcmp(a, "--port")) {
			opt.port = atoi(v), i++;
		} else if (!strcmp(a, "--boot-ms")) {
			opt.boot_ms = atoi(v), i++;
		} else if (!strcmp(a, "--factory")) {
			opt.factory = v, i++;
		} else if (!strcmp(a, "--bootloader-region")) {
			opt.region = v, i++;
		} else if (!strcmp(a, "--quiet")) {
			opt.quiet = 1;
		} else if (!strcmp(a, "--auth") && !strcmp(v, "unproven")) {
			opt.auth = 1, i++;
		} else {
			fprintf(stderr, "unknown option %s\n", a);
			return 2;
		}
	}
	if (!opt.factory) {
		fprintf(stderr, "usage: ait1_smp_server --factory IMAGE [--port N] [--boot-ms N] [--bootloader-region F]\n");
		return 2;
	}
	t0 = now_ms();
	sim_quiet(opt.quiet);
	sim_flash_erase_all();
	if (opt.region) {
		uint32_t n;
		uint8_t *b = read_file(opt.region, &n);
		sim_bootloader_region(b, n);
		free(b);
	} else {
		sim_bootloader_synthetic(CONFIG_OTA_PARTITION_OFFSET, false);
	}
	uint32_t fn;
	uint8_t *fb = read_file(opt.factory, &fn);
	sim_install(fb, fn);
	free(fb);
	if (opt.auth) {
		platform.may_change = pf_may_change;
	}
	if (mg_smp_check(&env)) {
		fprintf(stderr, "mg_smp_check refused the board's config\n");
		return 2;
	}
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons((uint16_t)opt.port);
	int big = 1 << 22;
	setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
	setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
	if (bind(sock, (struct sockaddr *)&a, sizeof(a))) {
		perror("bind");
		return 2;
	}
	socklen_t al = sizeof(a);
	getsockname(sock, (struct sockaddr *)&a, &al);
	boot();
	printf("PORT %d\n", ntohs(a.sin_port));
	fflush(stdout);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);
	uint8_t d[70000];
	while (!stop) {
		struct pollfd p = {sock, POLLIN, 0};
		poll(&p, 1, 2);
		uint32_t now = now_ms();
		if (reset_at && (int32_t)(now - reset_at) >= 0) {
			reset_at = 0;
			if (connected) {
				link_send(0x02, NULL, 0);
				connected = false;
			}
			down = true;
			up_at = now + (uint32_t)opt.boot_ms;
			logf_("reset: the device is down");
		}
		if (down && (int32_t)(now - up_at) >= 0) {
			down = false;
			boot();
		}
		while (p.revents & POLLIN) {
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(sock, d, sizeof(d), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
			if (n <= 0) {
				break;
			}
			peer = from;
			have_peer = true;
			if (down && d[0] != 0x07) {
				continue;
			}
			switch (d[0]) {
			case 0x00:
				if (!connected) {
					break;
				}
				if (drop_next > 0) {
					drop_next--;
					break;
				}
				if (n - 1 > mtu - 3 || n - 1 > 512) {
					logf_("link: write of %zd refused at MTU %u", n - 1, mtu);
					break;
				}
				mg_smp_rx(&env, d + 1, (uint16_t)(n - 1));
				break;
			case 0x01:
				mtu = n >= 3 ? (uint16_t)(d[1] | d[2] << 8) : 23;
				if (mtu < 23) {
					mtu = 23;
				}
				connected = true;
				proven = false;   /* a new connection proves itself again */
				logf_("link: connected, MTU %u", mtu);
				link_send(0x04, NULL, 0);
				break;
			case 0x02:
				if (connected) {
					connected = false;
					proven = false;
					logf_("link: dropped by the client");
					mg_smp_disconnect(&env);
				}
				break;
			case 0x05:
				drop_next = n >= 2 ? d[1] : 1;
				break;
			case 0x06:
				mg_smp_abort(&env);
				break;
			case 0x07:
				status();
				break;
			case 0x08:
				mem_fail_next = n >= 2 ? d[1] : 1;
				break;
			case 0x09:
				proven = n >= 2 && d[1];
				break;
			case 0x0b:
				power_cut();
				break;
			case 0x0d:
				proven = false;
				sim_owner_gen++;
				mg_bk_smp_owner_changed(&env);
				break;
			case 0x0c:
				if (n >= 5) {
					uint32_t k = (uint32_t)d[1] | (uint32_t)d[2] << 8 | (uint32_t)d[3] << 16 | (uint32_t)d[4] << 24;
					sim_cut_at((long)k);
					logf_("power cut armed at flash op +%u", (unsigned)k);
				}
				break;
			default:
				break;
			}
			if (sim_dead()) {
				power_cut();
				sim_power_on();   /* the flash is back at the boot; the cut is spent */
			}
		}
		if (!down) {
			mg_bk_ota_service();
			if (sim_dead()) {
				power_cut();
				sim_power_on();
				continue;
			}
			mg_smp_poll(&env);
			if (sim_dead()) {
				power_cut();
				sim_power_on();
			}
		}
	}
	status();
	return 0;
}
