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

/* Host checks for the camera's portable pieces (core/cam_core.c): driven by run.sh, which compares with Python. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cam_core.h"

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "luma")) {
		static uint8_t in[1 << 21];
		size_t n = fread(in, 1, sizeof(in), stdin);
		printf("%d\n", cam_jpeg_luma(in, n));
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "upload")) {
		/* stdin: a JPEG; stdout: the path (a fixed clock, then none), the Content-Type, the body as hex, the path
		 * payload */
		static uint8_t in[1 << 20], body[(1 << 20) + 1024];
		size_t n = fread(in, 1, sizeof(in), stdin);
		char path[200], path0[200], ctype[96];
		size_t pl = cam_upload_path(path, sizeof(path), "AIT1-123456", 1700000000123LL, 0);
		cam_upload_path(path0, sizeof(path0), "AIT 1/x", 0, 4242);
		size_t need = cam_upload_body(ctype, sizeof(ctype), NULL, 0, path, in, n);
		size_t got = cam_upload_body(ctype, sizeof(ctype), body, sizeof(body), path, in, n);
		printf("%s\n%s\n%s\n", pl ? path : "-", path0, ctype);
		if (got != need || cam_upload_body(ctype, sizeof(ctype), body, need - 1, path, in, n)) {
			printf("-\n");
		} else {
			for (size_t i = 0; i < got; i++) {
				printf("%02x", body[i]);
			}
			printf("\n");
		}
		char p[400];
		cam_path_payload(p, sizeof(p), path, 640, 480, n, 23);
		printf("%s\n", p);
		/* a path as the VM's answer might name it: quotes, a backslash, control characters */
		cam_path_payload(p, sizeof(p), "dir/\"a\\b\"\n\r\t\x01\x1f.jpg", 640, 480, n, -1);
		printf("%s\n", p);
		return 0;
	}
	/* stdin: a JPEG (or any bytes); stdout: the payload */
	static uint8_t in[1 << 21];
	size_t n = fread(in, 1, sizeof(in), stdin);
	uint16_t w = 640, h = 480;
	cam_jpeg_size(in, n, &w, &h);
	size_t need = cam_payload(NULL, 0, in, n, w, h);
	char *p = malloc(need);
	size_t len = cam_payload(p, need, in, n, w, h);
	if (!len || len + 1 != need || strlen(p) != len) {
		fprintf(stderr, "payload length %zu, need %zu\n", len, need);
		return 1;
	}
	printf("%s\n", p);
	free(p);
	return 0;
}
