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
 * test_eyes: `eyes?` across an owner change (ait_eyes.c, included whole). A play is stamped with the owner it was
 * admitted for, taken in the owner lock that checked it and took the card: an owner change that lands right after
 * that lock never stamps the play as the new owner's, so `eyes?` names the file only while its owner holds. The
 * still path runs (a raw face from a temporary directory); the AVI player isn't reached. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <os/mem.h>
#include <os/os.h>

#define psram_malloc malloc
#define psram_free free
bk_err_t rtos_delete_thread(beken_thread_t *t);

#include "../ait_eyes.c"

static int fails, checks;
#define CHECK(c, what)                                                        \
	do {                                                                  \
		checks++;                                                     \
		if (!(c)) {                                                   \
			fails++;                                              \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                             \
	} while (0)

void host_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (getenv("V")) {
		vprintf(fmt, ap);
	}
	va_end(ap);
}

/* ---- one task: the OS layer as no-ops ---- */
struct host_mutex {
	int held;
};
struct host_sem {
	int count;
};

bk_err_t rtos_init_mutex(beken_mutex_t *m)
{
	*m = calloc(1, sizeof(**m));
	return *m ? BK_OK : -1;
}

bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	CHECK(!(*m)->held++, "a lock isn't taken twice");
	return BK_OK;
}

bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	(*m)->held--;
	return BK_OK;
}

bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max)
{
	(void)max;
	*s = calloc(1, sizeof(**s));
	return *s ? BK_OK : -1;
}

bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms)
{
	(void)ms;
	return (*s)->count ? ((*s)->count--, BK_OK) : -1;
}

bk_err_t rtos_set_semaphore(beken_semaphore_t *s)
{
	(*s)->count = 1;
	return BK_OK;
}

bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)t, (void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	return -1;   /* the AVI task: not here */
}

bk_err_t rtos_delete_thread(beken_thread_t *t)
{
	(void)t;
	return BK_OK;
}

void rtos_delay_milliseconds(uint32_t ms)
{
	(void)ms;
}

uint32_t rtos_get_time(void)
{
	return 0;
}

/* ---- the owner: a generation, its lock, and a change that can land as the lock is let go ---- */
static uint32_t owner_gen = 1;
static int owner_held;
static bool change_at_unlock;   /* an owner change waiting for the lock: it lands the moment it's free */
static bool gen_read_unlocked;  /* the generation was read outside the lock */

void mg_bk_setup_owner_lock(void)
{
	owner_held++;
}

void mg_bk_setup_owner_unlock(void)
{
	if (--owner_held == 0 && change_at_unlock) {
		change_at_unlock = false;
		owner_gen++;
	}
}

uint32_t mg_bk_setup_owner_gen(void)
{
	gen_read_unlocked |= owner_held == 0;
	return owner_gen;
}

bool ait_job_owner_ok(void)
{
	return true;
}

bool ait_owner_log_ok(void)
{
	return true;
}

/* ---- the card: files in a temporary directory ---- */
static char root[64];
static int card_users;

bool aitoy_sd_acquire(const char *who)
{
	(void)who;
	card_users++;
	return true;
}

void aitoy_sd_release(const char *who)
{
	(void)who;
	card_users--;
}

bool aitoy_sd_path(const char *in, char *out, size_t cap)
{
	return (size_t)snprintf(out, cap, "%s/%s", root, in) < cap;
}

int ait_sd_stat(const char *vfs_path, uint64_t *size, bool *dir)
{
	struct stat st;
	if (stat(vfs_path, &st) != 0) {
		return -1;
	}
	*size = (uint64_t)st.st_size;
	*dir = S_ISDIR(st.st_mode);
	return 0;
}

/* ---- the UI's face source and the AVI player: not reached by a still ---- */
static aitoy_ui_face_fn face;

void aitoy_ui_set_face_source(aitoy_ui_face_fn fn, void *arg)
{
	(void)arg;
	face = fn;
}

void aitoy_ui_clear_face_source(aitoy_ui_face_fn fn)
{
	if (face == fn) {
		face = NULL;
	}
}

avi_t *AVI_open_input_file(const char *path, int getindex, int mem)
{
	(void)path, (void)getindex, (void)mem;
	return NULL;
}
int AVI_close(avi_t *a) { (void)a; return 0; }
char *AVI_video_compressor(avi_t *a) { (void)a; return NULL; }
long AVI_video_frames(avi_t *a) { (void)a; return 0; }
int AVI_video_width(avi_t *a) { (void)a; return 0; }
int AVI_video_height(avi_t *a) { (void)a; return 0; }
double AVI_video_frame_rate(avi_t *a) { (void)a; return 0; }
int AVI_set_video_read_index(avi_t *a, long frame, long *len) { (void)a, (void)frame, (void)len; return -1; }
long AVI_read_next_video_frame(avi_t *a, char *buf, long len) { (void)a, (void)buf, (void)len; return -1; }
int avi_player_jpeg_hw_decode_init(int format, uint32_t width) { (void)format, (void)width; return -1; }
int avi_player_jpeg_hw_decode_start(bk_avi_player_t *h) { (void)h; return -1; }
int avi_player_jpeg_hw_decode_deinit(int format) { (void)format; return 0; }

static bool names_file(void)
{
	char line[200];
	CHECK(aitoy_eyes_status(line, sizeof(line)), "a face is showing");
	CHECK(owner_held == 0, "the owner lock let go after the status");
	return strstr(line, "fox.rgb") != NULL && !strstr(line, "earlier owner");
}

int main(void)
{
	snprintf(root, sizeof(root), "/tmp/test_eyes.XXXXXX");
	if (!mkdtemp(root)) {
		printf("FAIL no temporary directory\n");
		return 1;
	}
	char path[128];
	snprintf(path, sizeof(path), "%s/fox.rgb", root);
	FILE *f = fopen(path, "wb");
	static uint16_t px[EYE_W * EYE_H];
	CHECK(f && fwrite(px, 1, sizeof(px), f) == sizeof(px), "a raw face written");
	if (f) {
		fclose(f);
	}
	ait_eyes_init();

	/* shown for its owner: named; after an owner change: not */
	CHECK(aitoy_eyes_play("fox.rgb", false) == 0 && face && card_users == 1, "the face shows");
	CHECK(names_file(), "named to its own owner");
	owner_gen++;
	CHECK(!names_file(), "not named after an owner change");
	CHECK(aitoy_eyes_stop() && !face && card_users == 0, "stopped");

	/* an owner change waiting on the lock lands right as the play's check lets it go: the play is the owner's it
	 * was admitted for, never the new one's */
	gen_read_unlocked = false;
	change_at_unlock = true;
	uint32_t before = owner_gen;
	CHECK(aitoy_eyes_play("fox.rgb", false) == 0 && owner_gen == before + 1, "played, the change landed after it");
	CHECK(!names_file(), "not named to the owner that came in after its check");
	CHECK(!gen_read_unlocked, "the owner read only inside the owner lock");
	CHECK(aitoy_eyes_stop(), "stopped");

	remove(path);
	rmdir(root);
	printf("%s eyes? across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
