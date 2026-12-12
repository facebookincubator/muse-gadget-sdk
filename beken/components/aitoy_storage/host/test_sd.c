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
 * test_sd: ait_sd.c's request slot, with its own SD task on a host thread. A request a Nordic UART line or a Muse call
 * made runs only while the owner it came under holds, checked again as the SD task starts it: one admitted while the
 * task still waits (its first mount at boot, the owner lock another task holds) never formats or unmounts the card
 * after an owner change. A wired console's request isn't bound to an owner. The card's owner (mg_bk_setup.c's record
 * of whose files the card holds, against the set that stands): a change is queued at once from under the owner lock,
 * nobody takes or lends the card from then on, and the SD task formats it once its face, a holder or a loan has let
 * go of it, or once a card that didn't answer does, then records the owner; a call with no change formats nothing; a
 * change of the set nobody told it of holds the card for a check of its own.
 * "test_sd owed" boots with another owner's card (a change a restart cut short): formatted before it is first
 * mounted, nobody takes or lends it until the owner is recorded too (again without another format; the card left
 * unused after a bounded number of tries), and a change during a format is checked again. "test_sd unknown" boots
 * with a set that can't be read: the card stays unused, unformatted, until it reads, and settled as its owner it's
 * mounted with no request, the first mount and after a loan the check ended. "test_sd race": a change that
 * lands while the storage starts, after its own check, is taken all the same. The file under test is included whole
 * (its state is static); the card and FatFs answer as a healthy card does, unless a check makes the card silent. V=1
 * shows the log.
 */
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../ait_sd.c"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- the OS layer over POSIX threads ---- */
struct host_mutex {
	pthread_mutex_t m;
};
struct host_sem {
	pthread_mutex_t m;
	pthread_cond_t c;
	int count, max;
};
struct host_thread {
	pthread_t t;
	beken_thread_function_t fn;
	beken_thread_arg_t arg;
};

bk_err_t rtos_init_mutex(beken_mutex_t *m)
{
	*m = calloc(1, sizeof(**m));
	return *m && !pthread_mutex_init(&(*m)->m, NULL) ? BK_OK : -1;
}

bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	return pthread_mutex_lock(&(*m)->m);
}

bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	return pthread_mutex_unlock(&(*m)->m);
}

bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max)
{
	*s = calloc(1, sizeof(**s));
	if (!*s) {
		return -1;
	}
	(*s)->max = max;
	pthread_mutex_init(&(*s)->m, NULL);
	pthread_cond_init(&(*s)->c, NULL);
	return BK_OK;
}

bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms)
{
	struct host_sem *p = *s;
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += ms / 1000;
	until.tv_nsec += (long)(ms % 1000) * 1000000L;
	if (until.tv_nsec >= 1000000000L) {
		until.tv_sec++;
		until.tv_nsec -= 1000000000L;
	}
	int rc = 0;
	pthread_mutex_lock(&p->m);
	while (!p->count && rc != ETIMEDOUT) {
		rc = ms == BEKEN_WAIT_FOREVER ? pthread_cond_wait(&p->c, &p->m) : pthread_cond_timedwait(&p->c, &p->m, &until);
	}
	bool got = p->count > 0;
	if (got) {
		p->count--;
	}
	pthread_mutex_unlock(&p->m);
	return got ? BK_OK : -1;
}

bk_err_t rtos_set_semaphore(beken_semaphore_t *s)
{
	struct host_sem *p = *s;
	pthread_mutex_lock(&p->m);
	if (p->count < p->max) {
		p->count++;
	}
	pthread_cond_signal(&p->c);
	pthread_mutex_unlock(&p->m);
	return BK_OK;
}

static void *trampoline(void *arg)
{
	struct host_thread *t = arg;
	t->fn(t->arg);
	return NULL;
}

bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)prio;
	(void)name;
	(void)stack;
	*t = calloc(1, sizeof(**t));
	(*t)->fn = fn;
	(*t)->arg = arg;
	return pthread_create(&(*t)->t, NULL, trampoline, *t) ? -1 : BK_OK;
}

/* The SD task's wait before its first mount: until the test lets it go (boot_over). */
static pthread_mutex_t boot_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t boot_c = PTHREAD_COND_INITIALIZER;
static bool boot_done;

void rtos_delay_milliseconds(uint32_t ms)
{
	(void)ms;
	pthread_mutex_lock(&boot_m);
	while (!boot_done) {
		pthread_cond_wait(&boot_c, &boot_m);
	}
	pthread_mutex_unlock(&boot_m);
}

static void boot_over(void)
{
	pthread_mutex_lock(&boot_m);
	boot_done = true;
	pthread_cond_broadcast(&boot_c);
	pthread_mutex_unlock(&boot_m);
}

uint32_t rtos_get_time(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

/* ---- the card, its volume and the VFS: all answer, unless the card is made silent ---- */
static int formats, formats_at_first_mount = -1;
static bool card_silent, forget_in_format;   /* the latter: the set changes during the next format */
static int new_owner(void);

int bk_pm_module_vote_ctrl_external_ldo(uint32_t module, uint32_t gpio, uint32_t state)
{
	(void)module;
	(void)gpio;
	(void)state;
	return 0;
}

int bk_sd_card_init(void)
{
	return card_silent ? -1 : BK_OK;
}

int bk_sd_card_get_card_info(sd_card_info_t *info)
{
	memset(info, 0, sizeof(*info));
	return BK_OK;
}

uint32_t bk_sd_card_get_card_size(void)
{
	return 2048u * 128u;
}

int bk_sd_card_read_blocks(uint8_t *buf, uint32_t lba, uint32_t n)
{
	(void)lba;
	memset(buf, 0, (size_t)n * 512u);
	return BK_OK;
}

int bk_sd_card_write_blocks(const uint8_t *buf, uint32_t lba, uint32_t n)
{
	(void)buf;
	(void)lba;
	(void)n;
	return BK_OK;
}

int bk_sd_card_rw_sync(void)
{
	return BK_OK;
}

int bk_vfs_mount(const char *source, const char *target, const char *fs_type, unsigned long mount_flags, const void *data)
{
	(void)source;
	(void)target;
	(void)fs_type;
	(void)mount_flags;
	(void)data;
	if (formats_at_first_mount < 0) {
		formats_at_first_mount = formats;
	}
	return 0;
}

int bk_vfs_umount(const char *target)
{
	(void)target;
	return 0;
}

FRESULT f_getfree(const TCHAR *path, DWORD *nclst, FATFS **fatfs)
{
	static FATFS fs = {FS_FAT32, 8, 32768};
	(void)path;
	*nclst = 1000;
	*fatfs = &fs;
	return FR_OK;
}

FRESULT f_mkfs(const TCHAR *path, BYTE opt, DWORD au, void *work, UINT len)
{
	(void)path;
	(void)opt;
	(void)au;
	(void)work;
	(void)len;
	formats++;
	if (forget_in_format) {
		forget_in_format = false;
		new_owner();
	}
	return FR_OK;
}

FRESULT f_opendir(DIR *dp, const TCHAR *path)
{
	(void)dp;
	(void)path;
	return FR_NO_FILE;
}

FRESULT f_readdir(DIR *dp, FILINFO *fno)
{
	(void)dp;
	(void)fno;
	return FR_NO_FILE;
}

FRESULT f_closedir(DIR *dp)
{
	(void)dp;
	return FR_OK;
}

FRESULT f_stat(const TCHAR *path, FILINFO *fno)
{
	(void)path;
	(void)fno;
	return FR_NO_FILE;
}

/* ---- the owner: its generation and lock (mg_bk_setup.c's), the work in hand (ait_storage_cmd.c's) ---- */
static pthread_mutex_t owner_m;
static uint32_t owner_gen = 1;
static bool job_bound;    /* a Nordic UART line or a Muse call, else a wired console's line */
static uint32_t job_gen;  /* the owner it came under */

void mg_bk_setup_owner_lock(void)
{
	pthread_mutex_lock(&owner_m);
}

void mg_bk_setup_owner_unlock(void)
{
	pthread_mutex_unlock(&owner_m);
}

uint32_t mg_bk_setup_owner_gen(void)
{
	return __atomic_load_n(&owner_gen, __ATOMIC_ACQUIRE);
}

/* A change of the set, the storage told of it as the setup tells it (owner_sync). */
static void owner_change(void)
{
	mg_bk_setup_owner_lock();
	__atomic_fetch_add(&owner_gen, 1, __ATOMIC_ACQ_REL);
	aitoy_storage_forget_owner();
	mg_bk_setup_owner_unlock();
}

/* Waits (10 s at most) until cond holds, as the SD task's own work makes it: a check settled, a loan ended. */
static bool wait_until(bool (*cond)(void))
{
	const struct timespec ms = {0, 1000000L};
	for (int i = 0; i < 10000 && !cond(); i++) {
		nanosleep(&ms, NULL);
	}
	return cond();
}

static bool is_settled(void)
{
	lock();
	bool s = !D.forget;
	unlock();
	return s;
}

/* The SD task's last check found the card didn't answer (a mount that failed). */
static bool no_card_checked(void)
{
	lock();
	bool u = D.forget_rc == -1;
	unlock();
	return u;
}

/* The SD task's last check found whose card it is unreadable (its loan, if any, ended before). */
static bool unknown_checked(void)
{
	lock();
	bool u = D.forget_rc == -7;
	unlock();
	return u;
}

bool ait_job_owner_ok(void)
{
	return !job_bound || job_gen == mg_bk_setup_owner_gen();
}

bool ait_job_owner_bound(void)
{
	return job_bound;
}

/* ---- the card's owner (mg_bk_setup.c's record) and the set that stands (-1: can't be read); the record's write fails
 * while record_fails; race_change: the set changes right after the start's own check ---- */
static bool race_change;
static int card_owner = 1, set_owner = 1, records, record_calls, record_fails, race_rc = 1;

int mg_bk_setup_card_due(void)
{
	int due = set_owner < 0 ? -1 : card_owner != set_owner;
	if (race_change) {
		race_change = false;
		set_owner++;
		race_rc = aitoy_storage_forget_owner();
	}
	return due;
}

int mg_bk_setup_card_formatted(void)
{
	record_calls++;
	if (record_fails || set_owner < 0) {
		record_fails -= record_fails > 0;
		return -1;
	}
	records++;
	card_owner = set_owner;
	return 0;
}

/* ---- the card's other users: the eyes' player (its stop lets go of the card) and the USB disk ---- */
static int eyes_stops, usb_drops;

bool aitoy_eyes_stop(void)
{
	eyes_stops++;
	aitoy_sd_release("eyes");
	return true;
}

void ait_usb_disk_drop(void)
{
	usb_drops++;
}

void ait_nfc_forget_owner(void)
{
}

/* The request the SD task took last has ended: its result. */
static int ended(void)
{
	CHECK(rtos_get_semaphore(&D.done, 10000) == BK_OK, "the SD task ended the request");
	lock();
	int rc = D.req_rc;
	bool free_slot = D.req == REQ_NONE;
	unlock();
	CHECK(free_slot, "and freed the slot");
	return rc;
}

static void line(bool bound)
{
	job_bound = bound;
	job_gen = mg_bk_setup_owner_gen();
}

/* A change of the set: the setup's call. */
static int new_owner(void)
{
	set_owner++;
	return aitoy_storage_forget_owner();
}

/* A boot with another owner's card (a change a restart cut short): formatted before it is first mounted, nobody takes
 * or lends it until the owner is recorded (again on the next try, without another format; a record that won't take is
 * tried FORGET_TRIES times, then the card stays unused), and a change during a format is checked again. */
static void boot_owed(void)
{
	set_owner = 2;
	record_fails = 1;
	ait_sd_start();
	CHECK(ait_sd_request("lend", 0) == 0, "a loan asked for while the SD task waits to mount");
	boot_over();
	CHECK(ended() == -3 && !ait_sd_lent() && formats == 1 && formats_at_first_mount == 1,
	      "formatted before it was first mounted; the loan refused");
	CHECK(aitoy_sd_mounted() && card_owner == 1 && !aitoy_sd_acquire("stat"),
	      "mounted, the owner not recorded: nobody's");
	CHECK(ait_sd_request("mount", 10000) == 0 && formats == 1 && records == 1 && card_owner == 2 &&
		      aitoy_sd_acquire("stat"),
	      "recorded on the next try, without another format: everyone's");
	aitoy_sd_release("stat");

	record_fails = 1000;
	CHECK(new_owner() == 0, "another owner");
	int calls = record_calls;
	for (int i = 0; i < FORGET_TRIES + 4; i++) {
		CHECK(ait_sd_request("mount", 10000) == 0, "a request wakes the SD task");
	}
	CHECK(record_calls - calls == FORGET_TRIES && formats == 2 && !aitoy_sd_acquire("stat"),
	      "a record that won't take: one format, a bounded number of tries, the card unused");
	record_fails = 0;

	forget_in_format = true;
	CHECK(new_owner() == 0, "another owner, and another during its format");
	CHECK(ait_sd_request("mount", 10000) == 0 && ait_sd_request("mount", 10000) == 0, "two requests");
	CHECK(formats == 3 && card_owner == set_owner && aitoy_sd_acquire("stat"),
	      "the change during the format checked again: nobody used the card since, so it's the set's: everyone's");
	aitoy_sd_release("stat");
	CHECK(ait_sd_request("lend", 10000) == 0 && ait_sd_lent(), "and lent to the USB host");
}

/* A boot whose set can't be read: whose card it is isn't known, so nobody uses it and nothing formats it (the first
 * mount put off), tried again for as long as it takes; it reads as the card's owner, and the SD task's own check
 * settles it and does the mount it put off, with no request. Then, lent, the owner can't be read again: the eyes let
 * go and the loan ends at once, nothing is formatted, and once it reads as the card's owner the card is mounted and
 * everyone's again, again with no request. Another owner's then: formatted. */
static void boot_unknown(void)
{
	set_owner = -1;
	ait_sd_start();
	boot_over();
	for (int i = 0; i < FORGET_TRIES + 2; i++) {
		CHECK(ait_sd_request("lend", 10000) == -3, "a loan, refused, wakes the SD task");
	}
	CHECK(!aitoy_sd_mounted() && formats == 0 && !aitoy_sd_acquire("stat") && !ait_sd_lent(),
	      "not known: never mounted, formatted, taken or lent");
	set_owner = 1;   /* the card's owner */
	card_silent = true;
	CHECK(aitoy_storage_forget_owner() == 0 && wait_until(no_card_checked),
	      "the set reads as the card's owner, but the card doesn't answer the mount put off");
	CHECK(!aitoy_sd_mounted() && !aitoy_sd_acquire("stat") && !is_settled(), "still held, the mount still owed");
	card_silent = false;
	CHECK(aitoy_storage_forget_owner() == 0 && wait_until(is_settled), "the card answers: the SD task's next check");
	CHECK(aitoy_sd_mounted() && formats == 0 && aitoy_sd_acquire("stat"),
	      "the same owner's card: the mount put off is done, nothing formatted, everyone's");
	aitoy_sd_release("stat");

	CHECK(ait_sd_request("lend", 10000) == 0 && ait_sd_lent(), "lent to the USB host");
	int stops = eyes_stops;
	set_owner = -1;
	CHECK(aitoy_storage_forget_owner() == 0 && wait_until(unknown_checked), "the owner can't be read");
	CHECK(!ait_sd_lent() && usb_drops == 1 && eyes_stops > stops && !aitoy_sd_acquire("stat") && formats == 0,
	      "the loan ended, the eyes let go, nobody takes the card, nothing formatted");
	set_owner = 1;
	CHECK(aitoy_storage_forget_owner() == 0 && wait_until(is_settled), "it reads as the card's owner");
	CHECK(aitoy_sd_mounted() && formats == 0 && aitoy_sd_acquire("stat"),
	      "mounted again with no request, not formatted, everyone's");
	aitoy_sd_release("stat");

	set_owner = 6;
	CHECK(aitoy_storage_forget_owner() == 0 && wait_until(is_settled), "another owner's set");
	CHECK(formats == 1 && card_owner == 6 && aitoy_sd_acquire("stat"), "formatted, its owner recorded: everyone's");
	aitoy_sd_release("stat");
}

/* A change that lands while the storage starts, after its own check: taken all the same, the card formatted before
 * its first mount. */
static void boot_race(void)
{
	race_change = true;
	ait_sd_start();
	CHECK(race_rc == 0, "a change right after the start's own check is taken");
	boot_over();
	CHECK(ait_sd_request("mount", 10000) == 0 && formats == 1 && formats_at_first_mount == 1 && records == 1,
	      "the card formatted before it was first mounted");
}

int main(int argc, char **argv)
{
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);   /* mg_lock is recursive */
	pthread_mutex_init(&owner_m, &a);

	if (argc > 1 && !strcmp(argv[1], "owed")) {
		boot_owed();
		printf("%s sd boot with another owner's card: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
		return fails ? 1 : 0;
	}
	if (argc > 1 && !strcmp(argv[1], "unknown")) {
		boot_unknown();
		printf("%s sd boot with a set that can't be read: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks,
		       fails);
		return fails ? 1 : 0;
	}
	if (argc > 1 && !strcmp(argv[1], "race")) {
		boot_race();
		printf("%s sd owner change while the storage starts: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks,
		       fails);
		return fails ? 1 : 0;
	}

	CHECK(new_owner() == -1, "no SD task: the check can't be queued");
	set_owner = card_owner;   /* (the start's own check sees it) */

	/* At boot the slot opens before the first mount: a line's "sd format yes" admitted then, the owner changed (a
	 * Forget), then the SD task mounts and takes it: refused, the card not formatted. */
	ait_sd_start();
	line(true);
	CHECK(ait_sd_request_owned("format", 0) == 0, "a line's format admitted while the SD task waits to mount");
	owner_change();
	boot_over();
	CHECK(ended() == -20 && formats == 0, "the owner changed before it started: refused, nothing formatted");
	CHECK(aitoy_sd_mounted(), "the card stays mounted");

	/* A line's unmount admitted while another task holds the owner lock (the SD task waits for it), an owner change
	 * in that hold: refused. */
	line(true);
	mg_bk_setup_owner_lock();
	CHECK(ait_sd_request_owned("umount", 0) == 0, "a line's umount admitted");
	__atomic_fetch_add(&owner_gen, 1, __ATOMIC_ACQ_REL);
	mg_bk_setup_owner_unlock();
	CHECK(ended() == -20 && aitoy_sd_mounted(), "the owner changed before the SD task took it: refused, still mounted");

	/* The same for a wired console's line: bound to no owner, it runs. */
	line(false);
	mg_bk_setup_owner_lock();
	CHECK(ait_sd_request_owned("format", 0) == 0, "a wired console's format admitted");
	__atomic_fetch_add(&owner_gen, 1, __ATOMIC_ACQ_REL);
	mg_bk_setup_owner_unlock();
	CHECK(ended() == 0 && formats == 1 && aitoy_sd_mounted(), "a wired console's format runs after an owner change");

	/* A line whose owner still holds: its waited request runs; one whose owner changed before it came is refused at
	 * once, nothing handed to the SD task. */
	line(true);
	CHECK(ait_sd_request_owned("format", 10000) == 0 && formats == 2, "the current owner's format runs");
	line(true);
	owner_change();
	CHECK(ait_sd_request_owned("format", 0) == -20 && formats == 2, "a line from before an owner change: refused");
	CHECK(wait_until(is_settled), "the SD task's check of the change: the same owner's card");

	/* The owner's files while the eyes play from the card and a listing holds it: queued at once from under the owner
	 * lock (the key task holds mg_lock), and from then on nobody takes the card. The SD task stops the face (it lets go
	 * of the card), the listing still holds it: no format, no loan, until it lets go. A waited request runs after each
	 * of the SD task's tries. */
	CHECK(aitoy_sd_acquire("eyes") && aitoy_sd_acquire("list"), "the eyes and a listing hold the card");
	mg_bk_setup_owner_lock();
	CHECK(new_owner() == 0, "the change queued under the owner lock");
	CHECK(!aitoy_sd_acquire("stat"), "nobody takes the card once it's queued");
	mg_bk_setup_owner_unlock();
	CHECK(ait_sd_request("mount", 10000) == 0 && eyes_stops >= 1 && formats == 2, "still held: not formatted yet");
	CHECK(ait_sd_request("lend", 10000) == -3 && !ait_sd_lent(), "nor lent to the USB host meanwhile");
	aitoy_sd_release("list");
	CHECK(ait_sd_request("mount", 10000) == 0 && formats == 3 && aitoy_sd_mounted(), "let go: formatted, mounted");
	CHECK(aitoy_sd_acquire("stat"), "and the card is everyone's again");
	aitoy_sd_release("stat");

	/* Lent to the USB host: the loan ends (the disk's I/O stops first), then the format. */
	CHECK(aitoy_storage_forget_owner() == 0 && ait_sd_request("mount", 10000) == 0 && formats == 3 &&
		      aitoy_sd_acquire("stat"),
	      "a call with no change: nothing formatted, the card everyone's");
	aitoy_sd_release("stat");
	CHECK(ait_sd_request("lend", 10000) == 0 && ait_sd_lent(), "lent to the USB host");
	CHECK(new_owner() == 0, "a change queued");
	CHECK(ait_sd_request("mount", 10000) == 0 && usb_drops == 1 && formats == 4 && aitoy_sd_mounted(),
	      "the loan ended, then the format");

	/* A card that doesn't answer: the wipe stays queued; once it answers it's formatted before anyone reads it. */
	CHECK(ait_sd_request("umount", 10000) == 0, "unmounted");
	card_silent = true;
	CHECK(new_owner() == 0, "a change queued");
	CHECK(ait_sd_request("mount", 10000) == -1 && formats == 4 && !aitoy_sd_mounted(), "no card: nothing to format");
	card_silent = false;
	CHECK(ait_sd_request("mount", 10000) == 0 && formats == 5 && aitoy_sd_mounted() && aitoy_sd_acquire("stat"),
	      "the card answers: formatted, then everyone's again");
	aitoy_sd_release("stat");

	/* a loan is decided in the same hold as the card's hold: a change of the set nobody told the storage of refuses it
	 * there (the SD task idle, called as its loan request calls it) */
	__atomic_fetch_add(&owner_gen, 1, __ATOMIC_ACQ_REL);
	CHECK(take(AITOY_SD_LENT) == -3 && !ait_sd_lent(), "a loan after a change of the set: refused in its own hold");
	CHECK(wait_until(is_settled) && aitoy_sd_mounted(), "the SD task's check: the same owner's card, still mounted");

	/* the set changes and nobody tells the storage: the next taker finds the card held for a check of its own, which
	 * the SD task runs at once */
	__atomic_fetch_add(&owner_gen, 1, __ATOMIC_ACQ_REL);
	CHECK(!aitoy_sd_acquire("stat"), "a change of the set the storage wasn't told of: the card held");
	CHECK(wait_until(is_settled) && aitoy_sd_acquire("stat"),
	      "its own check: still this owner's card, everyone's again");
	aitoy_sd_release("stat");

	printf("%s sd requests: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
