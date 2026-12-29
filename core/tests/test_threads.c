// SPDX-License-Identifier: GPL-2.0
/*
 * test_threads.c - several things at once on one volume.
 *
 * FSKit calls the core from several threads. Two programs that copy, the Finder
 * showing a folder while something is copied into it, an editor that replaces a
 * file while the system syncs the volume: each of these hung, or took the volume
 * read-only over damage that was not there. All other tests have one thread at
 * work at a time, apart from four cases in test_names.c, and saw none of it.
 *
 * Each case runs for a fixed time on a volume of its own, in a child process, so
 * that a hang or a crash is a failed check and not the end of the suite. Without
 * the fix it is there for, a case fails in most runs (docs/UPSTREAM-BUGS.md has
 * the numbers). That it passes proves less: it is luck what meets what.
 *
 * The cases for finding 63 need more files than the driver keeps in memory, and
 * three of the four get by with one thread.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"

static int failures, checks;

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

#define RUN_SECONDS	2.0	/* the threads of a case work this long */
#define HANG_SECONDS	20	/* and then have this long to finish */

#define FOUR_K		-4096	/* in place of a cluster size: 4096-byte sectors */

static char image[1024];
static bool four_k;		/* the disk of this case takes 4096-byte blocks only */

static const char *env_or(const char *env, const char *fallback)
{
	const char *p = getenv(env);

	return p && *p ? p : fallback;
}

static int run_quiet(const char *cmd)
{
	char full[3000];
	int rc;

	snprintf(full, sizeof(full), "%s >/dev/null 2>&1", cmd);
	rc = system(full);
	return rc != -1 && WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

/* ---- the volume of a case, and its threads ---------------------------- */

static struct {
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *dir;
	struct ntfs_bdev *dev;
	atomic_bool stop;
	atomic_int errors;		/* that the driver logged */
	atomic_int running;
	atomic_long done[8];		/* by each thread */
} t;

/* The volume is thrown away: spare the disk the F_FULLFSYNC of every flush. */
static int no_flush(struct ntfs_bdev *dev)
{
	(void)dev;
	return 0;
}

static void logger(int level, const char *msg, void *ctx)
{
	(void)ctx;
	/* A WARN_ON() is a warning to the platform, and a bug here. */
	if ((level == 0 || !strncmp(msg, "WARN at", 7)) && t.errors++ < 3)
		fprintf(stderr, "    | %s\n", msg);
}

static int mount_image(void)
{
	struct ntfs_mount_options o = { .fmask = 022, .dmask = 022 };
	static struct ntfs_bdev_ops ops;
	int err;

	t.dev = ntfs_bdev_open_path(image, false);
	if (!t.dev)
		return -EIO;
	if (four_k)
		ntfs_bdev_file_set_alignment(t.dev, 4096);
	ops = *t.dev->ops;
	ops.flush = no_flush;
	t.dev->ops = &ops;
	err = ntfs_mount(t.dev, &o, &t.vol);
	return err ? err : ntfs_volume_root(t.vol, &t.root);
}

static void unmount_image(void)
{
	ntfs_inode_put(t.root);
	CHECK(ntfs_unmount(t.vol) == 0);
	ntfs_bdev_close(t.dev);
}

/* What is in memory goes, and comes back from the disk, where @change can change
 * it before. */
static void mount_changed(void (*change)(void))
{
	ntfs_inode_put(t.dir);
	unmount_image();
	if (change)
		change();
	if (mount_image() || ntfs_lookup(t.root, "folder", &t.dir)) {
		fprintf(stderr, "FAIL: the volume cannot be mounted again\n");
		fflush(NULL);
		_exit(1);
	}
}

static void mount_again(void)
{
	mount_changed(NULL);
}

static bool read_only(void)
{
	struct ntfs_volume_info info = { 0 };

	return ntfs_volume_get_info(t.vol, &info) || info.read_only;
}

typedef void step_fn(long me, long i, unsigned *seed);	/* over and over */

static struct job {
	step_fn *step;
	long me;
} jobs[8];

static void *work(void *arg)
{
	struct job *j = arg;
	unsigned seed = (unsigned)j->me + 1;

	for (long i = 0; !t.stop; i++) {
		j->step(j->me, i, &seed);
		t.done[j->me]++;
	}
	t.running--;
	return NULL;
}

static void start(step_fn *const step[], int n)
{
	t.stop = false;
	t.running = n;
	for (int i = 0; i < n; i++) {
		pthread_t th;

		jobs[i] = (struct job){ step[i], i };
		t.done[i] = 0;
		CHECK(pthread_create(&th, NULL, work, &jobs[i]) == 0);
		pthread_detach(th);
	}
}

/* Run the steps side by side. Each has to get something done, and stop. */
static void side_by_side(step_fn *const step[], int n)
{
	int ms = 0;

	start(step, n);
	for (; ms < RUN_SECONDS * 1000 && !failures && !read_only(); ms += 20)
		usleep(20000);
	t.stop = true;
	for (ms = 0; t.running && ms < HANG_SECONDS * 1000; ms += 10)
		usleep(10000);
	if (t.running) {
		fprintf(stderr, "    | hang; done so far:");
		for (int i = 0; i < n; i++)
			fprintf(stderr, " %ld", t.done[i]);
		fprintf(stderr, "\n");
		_exit(3);
	}
	for (int i = 0; i < n; i++)
		CHECK(t.done[i] > 0);
	CHECK(!read_only());
	CHECK(t.errors == 0);
}

/* Run one step after the other in one thread, at least @n of them. */
static void one_by_one(step_fn *step, long n)
{
	long done = 0;
	int ms = 0;

	start(&step, 1);
	while (t.running && ms < HANG_SECONDS * 1000) {
		if (t.done[0] >= n || failures || read_only())
			t.stop = true;
		usleep(10000);
		ms = t.done[0] == done ? ms + 10 : 0;
		done = t.done[0];
	}
	if (t.running) {
		fprintf(stderr, "    | hang; done so far: %ld\n", t.done[0]);
		_exit(3);
	}
	CHECK(t.done[0] >= n);
	CHECK(!read_only());
	CHECK(t.errors == 0);
}

/* A value that only this file has at this place. */
static void fill(char *buf, size_t len, long who, long what)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (char)(who * 71 + what * 13 + i / 61 + i);
}

static bool holds(ntfs_inode_t *f, size_t len, long who, long what)
{
	static _Thread_local char got[40000], want[40000];
	struct ntfs_attr at;

	fill(want, len, who, what);
	return ntfs_getattr(f, &at) == 0 && at.size == len &&
	       ntfs_read(f, got, len, 0) == (ssize_t)len && !memcmp(got, want, len);
}

/* ---- two programs that copy, and a folder on the screen ---------------- */

enum { FLUSH = 1, ATTRIBUTES = 2 };
static int copy_kind;
static int names_each;	/* how many names a copy has, over and over; 0: no end */

static size_t copy_name(char *name, size_t size, long me, long i)
{
	snprintf(name, size, "file %ld of copy %ld.txt",
		 names_each ? i % names_each : i, me);
	return 1 + (size_t)(i * 2654435761u % 5000);
}

/* One file, the way the Finder and cp -p leave one behind. */
static void copy_a_file(long me, long i, unsigned *seed)
{
	static _Thread_local char data[8192];
	ntfs_inode_t *f;
	char name[64];
	size_t len = copy_name(name, sizeof(name), me, i);
	int err;

	(void)seed;
	fill(data, len, me, i);
	err = names_each && i >= names_each ? ntfs_unlink(t.dir, name) : 0;
	if (!err)
		err = ntfs_create(t.dir, name, 0100644, &f);
	if (!err) {
		if (ntfs_write(f, data, len, 0) != (ssize_t)len)
			err = -EIO;
		if (!err && (copy_kind & ATTRIBUTES)) {
			err = ntfs_setxattr(f, "com.apple.FinderInfo", data, 32, 0);
			if (!err)
				err = ntfs_setxattr(f, "com.apple.quarantine", data,
						    len % 700, 0);
		}
		if (!err && (copy_kind & FLUSH))
			err = ntfs_fsync(f, false);
		ntfs_inode_put(f);
	}
	/* The first error is the interesting one. */
	if (err && !t.stop) {
		t.stop = true;
		fprintf(stderr, "FAIL: copy %ld, file %ld: %d\n", me, i, err);
		failures++;
	}
}

static void check_copies(int copies)
{
	long bad = 0;

	for (long me = 0; me < copies; me++) {
		long i = names_each && t.done[me] > names_each ?
			 t.done[me] - names_each : 0;

		for (; i < t.done[me]; i++) {
			ntfs_inode_t *f;
			char name[64];
			size_t len = copy_name(name, sizeof(name), me, i);

			if (ntfs_lookup(t.dir, name, &f)) {
				bad++;
				continue;
			}
			bad += !holds(f, len, me, i);
			ntfs_inode_put(f);
		}
	}
	CHECK(bad == 0);
}

#define OLD_FILES	300
static int nr_old;		/* files that are there all the time */

struct seen {
	int old[OLD_FILES], entries, no_attr;
};

static int see(const struct ntfs_dirent *e, void *ctx)
{
	struct seen *s = ctx;
	char name[64];
	int n;

	snprintf(name, sizeof(name), "%.*s", (int)e->name_len, e->name);
	if (sscanf(name, "old %d.txt", &n) == 1 && n >= 0 && n < nr_old)
		s->old[n]++;
	s->entries++;
	s->no_attr += !e->has_attr;
	return 0;
}

/* What the Finder does with an open folder. Each of the old files has to come
 * once, no matter what else happens. */
static void list_with_details(long me, long i, unsigned *seed)
{
	static _Thread_local struct seen s;
	uint64_t cookie = 0;
	bool eof = false;
	int bad = 0;

	(void)me; (void)i; (void)seed;
	memset(&s, 0, sizeof(s));
	while (!eof)
		if (ntfs_readdir(t.dir, &cookie, true, see, &s, &eof))
			break;
	for (int n = 0; n < nr_old; n++)
		bad += s.old[n] != 1;
	if (bad || !eof || s.no_attr) {
		if (!t.stop)
			fprintf(stderr, "FAIL: listing: %d entries, %d old files not once, %d without details\n",
				s.entries, bad, s.no_attr);
		t.stop = true;
		failures++;
	}
}

static void old_files(int n)
{
	char name[32];

	nr_old = n;
	for (int i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "old %d.txt", i);
		CHECK(ntfs_create(t.dir, name, 0100644, NULL) == 0);
	}
}

/* Finding 47: hung after a few hundred files, in the write-back of $MFT. It takes
 * files with a second record, and these next to records that are written. */
static void two_copies(void)
{
	step_fn *const step[] = { copy_a_file, copy_a_file };

	copy_kind = FLUSH | ATTRIBUTES;
	names_each = 200;
	side_by_side(step, 2);
	check_copies(2);
}

/* Finding 45: hung. The flush of a file has the file and wants its folder, the
 * listing had the folder and wanted the file. */
static void copy_into_an_open_folder(void)
{
	step_fn *const step[] = { copy_a_file, list_with_details };

	old_files(OLD_FILES);
	copy_kind = FLUSH;
	side_by_side(step, 2);
	check_copies(1);
}

/* Finding 44: read-only. The value of an attribute was written without the lock
 * of the file, and the listing read the file's record in the middle of it. In a
 * small folder it comes by often. */
static void attributes_in_an_open_folder(void)
{
	step_fn *const step[] = { copy_a_file, list_with_details };

	old_files(3);
	copy_kind = ATTRIBUTES;
	names_each = 5;
	side_by_side(step, 2);
	check_copies(1);
}

/* All of it, as when two programs copy into a folder on the screen. */
static void two_copies_into_an_open_folder(void)
{
	step_fn *const step[] = { copy_a_file, copy_a_file, list_with_details };

	old_files(OLD_FILES);
	copy_kind = FLUSH | ATTRIBUTES;
	side_by_side(step, 3);
	check_copies(2);
}

/* ---- a file is replaced while the volume is synced --------------------- */

/* What an editor does when it saves. */
static void replace(long me, long i, unsigned *seed)
{
	ntfs_inode_t *f;
	char data[100];

	(void)me; (void)seed;
	fill(data, sizeof(data), 1, i);
	if (ntfs_create(t.dir, "new.tmp", 0100644, &f) ||
	    ntfs_write(f, data, sizeof(data), 0) != sizeof(data) ||
	    ntfs_setxattr(f, "com.apple.TextEncoding", "utf-8;134217984", 15, 0) ||
	    ntfs_rename(t.dir, "new.tmp", t.dir, "document.txt")) {
		if (!t.stop)
			fprintf(stderr, "FAIL: save %ld\n", i);
		t.stop = true;
		failures++;
		return;
	}
	ntfs_inode_put(f);
}

static void sync_volume(long me, long i, unsigned *seed)
{
	(void)me; (void)i; (void)seed;
	ntfs_volume_sync(t.vol);
}

/* Finding 45: hung. The rename waited, with all its locks, for the sync to let
 * go of the attributes of the file it had just replaced. */
static void replaced_during_a_sync(void)
{
	step_fn *const step[] = { replace, sync_volume };
	ntfs_inode_t *f;

	side_by_side(step, 2);
	CHECK(ntfs_lookup(t.dir, "document.txt", &f) == 0);
	CHECK(holds(f, 100, 1, t.done[0] - 1));
	ntfs_inode_put(f);
}

/* ---- a file grows while the volume is synced --------------------------- */

static ntfs_inode_t *log_file;
static uint64_t log_size;
static size_t mark_len;		/* of its attribute */
static long mark;

/* What is at a place in the file only depends on the place. */
static void log_text(char *buf, size_t len, uint64_t at)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (char)((at + i) * 2654435761u >> 24);
}

/* A program that writes a log: small pieces at the end, and now and then it
 * throws away a part. The file has an attribute that grows and shrinks too. */
static void write_log(long me, long i, unsigned *seed)
{
	char piece[300], value[8000];
	size_t len = 1 + rand_r(seed) % sizeof(piece);
	int err = 0;

	(void)me;
	if (i % 4 == 0) {
		mark = i;
		mark_len = 1 + rand_r(seed) % sizeof(value);
		log_text(value, mark_len, i);
		err = ntfs_setxattr(log_file, "mark", value, mark_len, 0);
	}
	if (log_size > 4 << 20 || rand_r(seed) % 30 == 0) {
		uint64_t cut = rand_r(seed) % (rand_r(seed) % 100 ? 6000 : 6 << 20);

		log_size -= cut < log_size ? cut : log_size;
		if (!err)
			err = ntfs_truncate(log_file, log_size);
	}
	log_text(piece, len, log_size);
	if (!err && ntfs_write(log_file, piece, len, log_size) != (ssize_t)len)
		err = -EIO;
	if (err) {
		if (!t.stop)
			fprintf(stderr, "FAIL: write %ld to the log: %d\n", i, err);
		t.stop = true;
		failures++;
	}
	log_size += len;
}

static void check_log(void)
{
	static char got[65536], want[65536];
	struct ntfs_attr at;
	uint64_t done = 0;
	size_t n;

	log_text(want, mark_len, mark);
	CHECK(ntfs_getxattr(log_file, "mark", got, sizeof(got), &n) == 0 &&
	      n == mark_len && !memcmp(got, want, n));
	CHECK(ntfs_getattr(log_file, &at) == 0 && at.size == log_size);
	while (done < log_size) {
		size_t len = log_size - done < sizeof(got) ? log_size - done : sizeof(got);

		log_text(want, len, done);
		if (ntfs_read(log_file, got, len, done) != (ssize_t)len ||
		    memcmp(got, want, len))
			break;
		done += len;
	}
	CHECK(done == log_size);
}

/* Finding 48: read-only. The map of the file's clusters was replaced without its
 * lock, and the sync looked for a cluster in the middle of it. */
static void growing_during_a_sync(void)
{
	step_fn *const step[] = { write_log, sync_volume };

	CHECK(ntfs_create(t.dir, "today.log", 0100644, &log_file) == 0);
	side_by_side(step, 2);
	check_log();

	/* And the same from the disk. */
	ntfs_inode_put(log_file);
	mount_again();
	CHECK(ntfs_lookup(t.dir, "today.log", &log_file) == 0);
	if (failures)
		return;
	check_log();
	ntfs_inode_put(log_file);
}

/* ---- links in a folder on the screen ----------------------------------- */

static void change_a_link(long me, long i, unsigned *seed)
{
	static const char value[900];
	ntfs_inode_t *l;
	char name[32], new_name[32];

	(void)me;
	snprintf(name, sizeof(name), "link %ld", i % 40);
	snprintf(new_name, sizeof(new_name), "renamed link %ld", i % 40);
	ntfs_unlink(t.dir, new_name);
	if (ntfs_symlink(t.dir, name, "where/ever", &l))
		return;
	/* The new name does not say what kind of file it is, so the listing has
	 * to ask the file. */
	ntfs_rename(t.dir, name, t.dir, new_name);
	for (int k = 0; k < 6; k++)
		ntfs_setxattr(l, k & 1 ? "one" : "two", value, rand_r(seed) % 900, 0);
	ntfs_inode_put(l);
}

static int links_only(const struct ntfs_dirent *e, void *ctx)
{
	if (memmem(e->name, e->name_len, "link", 4) && e->type != NTFS_ITEM_SYMLINK)
		(*(int *)ctx)++;
	return 0;
}

static void list_links(long me, long i, unsigned *seed)
{
	uint64_t cookie = 0;
	bool eof = false;
	int bad = 0;

	(void)me; (void)i; (void)seed;
	while (!eof)
		if (ntfs_readdir(t.dir, &cookie, false, links_only, &bad, &eof))
			break;
	if (bad) {
		if (!t.stop)
			fprintf(stderr, "FAIL: %d links listed as something else\n", bad);
		t.stop = true;
		failures++;
	}
}

/* Finding 44 once more: the listing read the link itself, without its lock. */
static void links_in_an_open_folder(void)
{
	step_fn *const step[] = { change_a_link, list_links };

	side_by_side(step, 2);
}

/* ---- a compressed file is changed in an open folder -------------------- */

static ntfs_inode_t *packed;
static uint64_t packed_size;

static void change_compressed(long me, long i, unsigned *seed)
{
	static char data[65536];
	uint64_t at = rand_r(seed) % (packed_size / sizeof(data)) * sizeof(data);

	(void)me;
	for (size_t k = 0; k < sizeof(data); k++)
		data[k] = i % 3 == 0 ? (char)rand_r(seed) : i % 3 == 1 ? (char)(k / 700) : 0;
	if (ntfs_write(packed, data, sizeof(data), at) != sizeof(data) && !t.stop) {
		fprintf(stderr, "FAIL: write %ld to the compressed file\n", i);
		t.stop = true;
		failures++;
	}
}

static int nothing(const struct ntfs_dirent *e, void *ctx)
{
	(void)e; (void)ctx;
	return 0;
}

static void list_only(long me, long i, unsigned *seed)
{
	uint64_t cookie = 0;
	bool eof = false;

	(void)me; (void)i; (void)seed;
	while (!eof)
		if (ntfs_readdir(t.dir, &cookie, true, nothing, NULL, &eof))
			break;
}

/* Finding 44 again. A block of a compressed file moves when it is written, and
 * the file's record was changed for that without its lock. */
static void compressed_in_an_open_folder(void)
{
	step_fn *const step[] = { change_compressed, list_only };
	struct ntfs_attr at;

	CHECK(ntfs_lookup(t.dir, "mixed-2m.bin", &packed) == 0);
	if (failures)
		return;
	CHECK(ntfs_getattr(packed, &at) == 0 && at.compressed);
	packed_size = at.size;
	side_by_side(step, 2);
	ntfs_inode_put(packed);
}

/* ---- a folder is flushed while it is listed and changed ----------------- */

static atomic_long listing;	/* the number of the listing at work, or 0 */

static int slow(const struct ntfs_dirent *e, void *ctx)
{
	(void)e;
	listing = *(long *)ctx;
	usleep(300);
	listing = 0;
	return 1;
}

static void list_slowly(long me, long i, unsigned *seed)
{
	uint64_t cookie = 0;
	bool eof;

	(void)me; (void)seed;
	i++;
	ntfs_readdir(t.dir, &cookie, false, slow, &i, &eof);
}

static void flush_folder(long me, long i, unsigned *seed)
{
	(void)me; (void)i; (void)seed;
	ntfs_fsync(t.dir, false);
}

/* A name cannot come or go during a listing. The listing has the folder. */
static void change_names(long me, long i, unsigned *seed)
{
	long before = listing;
	int err = i & 1 ? ntfs_unlink(t.dir, "comes and goes") :
			  ntfs_create(t.dir, "comes and goes", 0100644, NULL);

	(void)me; (void)seed;
	if (err || (before && before == listing)) {
		if (!t.stop)
			fprintf(stderr, "FAIL: %s, change %ld during listing %ld: %d\n",
				err ? "error" : "not kept apart", i, before, err);
		t.stop = true;
		failures++;
	}
}

/* Finding 52: a flush of a folder locked it twice and unlocked it twice, and the
 * second time let go of the lock of whoever had it by then. */
static void folder_flushed_in_use(void)
{
	step_fn *const step[] = { flush_folder, list_slowly, change_names };

	old_files(OLD_FILES);
	side_by_side(step, 3);
}

/* ---- many attributes, read by several threads at once ------------------ */

#define READERS		4
#define ATTRS		30	/* more than one MFT record has room for */
static ntfs_inode_t *shared;
static atomic_long turn;

static void read_attributes(long me, long i, unsigned *seed)
{
	char name[16], got[512];
	size_t len;
	int bad = 0;

	(void)seed;
	while (turn <= i && !t.stop)
		;		/* all of them at the same moment */
	if (t.stop)
		return;
	for (int k = 0; k < ATTRS; k++) {
		int n = (int)(k + me * 7) % ATTRS;

		snprintf(name, sizeof(name), "attr%d", n);
		bad += ntfs_getxattr(shared, name, got, sizeof(got), &len) ||
		       len != 300 + (size_t)n || got[0] != 'a' + n % 26 ||
		       got[len - 1] != 'a' + n % 26;
	}
	if (bad) {
		fprintf(stderr, "FAIL: %d attributes wrong\n", bad);
		failures++;
	}
}

/* U35: the records with the rest of the attributes are read when they are first
 * asked for. Two threads that did this for the same file crashed the driver. */
static void attributes_read_at_once(void)
{
	step_fn *const step[READERS] = { read_attributes, read_attributes,
					 read_attributes, read_attributes };
	char name[16], value[400];

	for (int f = 0; f < 200; f++) {
		snprintf(name, sizeof(name), "f%d", f);
		CHECK(ntfs_create(t.dir, name, 0100644, &shared) == 0);
		for (int k = 0; k < ATTRS; k++) {
			snprintf(name, sizeof(name), "attr%d", k);
			memset(value, 'a' + k % 26, sizeof(value));
			CHECK(ntfs_setxattr(shared, name, value, 300 + (size_t)k, 0) == 0);
		}
		ntfs_inode_put(shared);
	}
	for (int round = 0; round < 20 && !failures; round++) {
		/* Only what is not in memory yet can be read for the first time. */
		mount_again();
		turn = 0;
		start(step, READERS);
		for (int f = 0; f < 200; f++) {
			snprintf(name, sizeof(name), "f%d", f);
			CHECK(ntfs_lookup(t.dir, name, &shared) == 0);
			turn = f + 1;
			for (int i = 0; i < READERS; i++)
				while (t.done[i] <= f)
					;
			ntfs_inode_put(shared);
		}
		t.stop = true;
		while (t.running)
			usleep(100);
	}
	CHECK(!read_only());
	CHECK(t.errors == 0);
}

/* ---- one attribute, asked for by several threads at once ---------------- */

#define NOTED		500

static bool note_is(ntfs_inode_t *f, char c, size_t len)
{
	char got[1000], want[1000];
	size_t n;

	memset(want, c, len);
	return !ntfs_getxattr(f, "note", got, sizeof(got), &n) && n == len &&
	       !memcmp(got, want, len);
}

static void read_note(long me, long i, unsigned *seed)
{
	(void)me; (void)seed;
	while (turn <= i && !t.stop)
		;		/* all of them at the same moment */
	if (!t.stop && !note_is(shared, 'a', 40)) {
		fprintf(stderr, "FAIL: attribute of file %ld wrong\n", i);
		failures++;
	}
}

/* Finding 56: each of them got a copy of the attribute to itself. What was then
 * done to the attribute was done to one of the copies, and the next one to ask
 * for it could get another. */
static void attribute_opened_at_once(void)
{
	step_fn *const step[READERS] = { read_note, read_note, read_note, read_note };
	char name[16], value[1000];
	size_t len;

	for (int f = 0; f < NOTED; f++) {
		snprintf(name, sizeof(name), "f%d", f);
		memset(value, 'a', sizeof(value));
		CHECK(ntfs_create(t.dir, name, 0100644, &shared) == 0);
		CHECK(ntfs_setxattr(shared, "note", value, 40, 0) == 0);
		ntfs_inode_put(shared);
	}
	mount_again();
	turn = 0;
	start(step, READERS);
	for (int f = 0; f < NOTED && !failures; f++) {
		snprintf(name, sizeof(name), "f%d", f);
		CHECK(ntfs_lookup(t.dir, name, &shared) == 0);
		turn = f + 1;
		for (int i = 0; i < READERS; i++)
			while (t.done[i] <= f)
				;
		CHECK(ntfs_removexattr(shared, "note") == 0);
		CHECK(ntfs_getxattr(shared, "note", value, sizeof(value), &len) == -ENOATTR);
		memset(value, 'b', sizeof(value));
		CHECK(ntfs_setxattr(shared, "note", value, 900, 0) == 0);
		CHECK(note_is(shared, 'b', 900));
		ntfs_inode_put(shared);
	}
	t.stop = true;
	while (t.running)
		usleep(100);
	CHECK(!read_only());
	CHECK(t.errors == 0);
}

/* ---- files come into memory while $MFT is written ----------------------- */

#define PAGES		900	/* of $MFT, with four records each */
static int first;		/* the first file whose record starts a page */

static ntfs_inode_t *file_number(int n)
{
	ntfs_inode_t *f = NULL;
	char name[16];

	snprintf(name, sizeof(name), "f%d", n);
	CHECK(ntfs_lookup(t.dir, name, &f) == 0);
	return f;
}

static void load_neighbours(long me, long i, unsigned *seed)
{
	(void)me;
	while (turn <= i && !t.stop)
		;
	if (t.stop)
		return;
	for (volatile int wait = rand_r(seed) % 5000; wait; wait--)
		;
	for (int k = 1; k < 4; k++)
		ntfs_inode_put(file_number(first + 4 * (int)i + k));
}

/* Finding 55: the locks of a file were set up when it could be found already.
 * The write-back of $MFT, which looks for the owners of all four records of a
 * page, found it and took them just before. This lasted for some nanoseconds, so
 * the case does not see it every time. */
static void loaded_while_mft_is_written(void)
{
	step_fn *const step[] = { load_neighbours };
	struct ntfs_attr at;
	ntfs_inode_t *f;

	for (int n = 0; n < 4 * (PAGES + 1); n++) {
		char name[16];

		snprintf(name, sizeof(name), "f%d", n);
		CHECK(ntfs_create(t.dir, name, 0100644, NULL) == 0);
	}
	f = file_number(0);
	CHECK(ntfs_getattr(f, &at) == 0);
	first = (int)(-at.inode_no & 3);
	ntfs_inode_put(f);

	for (int round = 0; round < 16 && !failures; round++) {
		mount_again();
		turn = 0;
		start(step, 1);
		for (int p = 0; p < PAGES && !failures; p++) {
			char name[16];

			/* A new file gets the record of the old one, and its
			 * page of $MFT has to be written. */
			snprintf(name, sizeof(name), "f%d", first + 4 * p);
			CHECK(ntfs_unlink(t.dir, name) == 0);
			CHECK(ntfs_create(t.dir, name, 0100644, &f) == 0);
			turn = p + 1;
			CHECK(ntfs_fsync(f, false) == 0);
			while (t.done[0] <= p)
				;
			ntfs_inode_put(f);
		}
		t.stop = true;
		while (t.running)
			usleep(100);
		CHECK(!read_only());
		CHECK(t.errors == 0);
	}
	/* What was damaged shows when the file leaves the memory. */
	mount_again();
	CHECK(t.errors == 0);
}

/* ---- more files than the driver keeps in memory -------------------------- */

/*
 * Finding 63. The driver keeps 4096 files and attributes that nobody uses any
 * more. When there was one more, it dropped the oldest right there, in the middle
 * of a call.
 */
#define MANY		5000
static long made;

static void went_wrong(const char *what, long i, int err)
{
	if (!t.stop)
		fprintf(stderr, "FAIL: %s %ld: %d\n", what, i, err);
	t.stop = true;
	failures++;
}

static void make_a_link(long me, long i, unsigned *seed)
{
	char name[32], target[64];
	int err;

	(void)me; (void)seed;
	snprintf(name, sizeof(name), "link %ld", i);
	snprintf(target, sizeof(target), "where/ever/%ld", i);
	err = ntfs_symlink(t.dir, name, target, NULL);
	if (err)
		went_wrong("making link", i, err);
}

static void read_a_link(long me, long i, unsigned *seed)
{
	char name[32], target[64], got[64];
	ntfs_inode_t *l;
	size_t len;
	int err;

	(void)me; (void)seed;
	if (i >= made)
		return;
	snprintf(name, sizeof(name), "link %ld", i);
	snprintf(target, sizeof(target), "where/ever/%ld", i);
	err = ntfs_lookup(t.dir, name, &l);
	if (!err) {
		err = ntfs_readlink(l, got, sizeof(got), &len);
		if (!err && (len != strlen(target) || memcmp(got, target, len)))
			err = -EILSEQ;
		ntfs_inode_put(l);
	}
	if (err)
		went_wrong("reading link", i, err);
}

/*
 * Crashed. The target of a link is in an attribute, which keeps its file in
 * memory. To drop the one was to let go of the other, which was then one too many
 * and dropped the next one, further and further down on the stack. A thread has
 * 512 KB of it here, like those of the extension.
 */
static void many_links(void)
{
	one_by_one(make_a_link, MANY);
	made = t.done[0];
	mount_again();
	one_by_one(read_a_link, made);
}

/* Folder @n of a tree with 20 folders in each. 0 is the one it is in. */
static int tree_folder(long n, ntfs_inode_t **f)
{
	ntfs_inode_t *up;
	char name[32];
	int err;

	if (!n) {
		ntfs_inode_ref(t.dir);
		*f = t.dir;
		return 0;
	}
	err = tree_folder((n - 1) / 20, &up);
	if (err)
		return err;
	snprintf(name, sizeof(name), "folder %ld", n);
	err = ntfs_lookup(up, name, f);
	ntfs_inode_put(up);
	return err;
}

/* One more folder, with two files. They get their old time last, as cp does it. */
static void grow_a_tree(long me, long i, unsigned *seed)
{
	struct ntfs_attr at = { .mtime = { .sec = 1700000000 + i } };
	ntfs_inode_t *up, *folder, *f;
	char name[32], data[600];
	int err;

	(void)me; (void)seed;
	err = tree_folder(i / 20, &up);
	if (!err) {
		snprintf(name, sizeof(name), "folder %ld", i + 1);
		err = ntfs_mkdir(up, name, 0755, &folder);
		ntfs_inode_put(up);
	}
	if (!err) {
		for (int k = 0; k < 2 && !err; k++) {
			fill(data, sizeof(data), k, i);
			err = ntfs_create(folder, k ? "one" : "two", 0100644, &f);
			if (err)
				break;
			if (ntfs_write(f, data, sizeof(data), 0) != sizeof(data))
				err = -EIO;
			if (!err)
				err = ntfs_setxattr(f, "com.apple.provenance", data, 11, 0);
			if (!err)
				err = ntfs_fsync(f, false);
			if (!err)
				err = ntfs_setattr(f, &at, NTFS_SETATTR_MTIME);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(folder);
	}
	if (err)
		went_wrong("folder", i, err);
}

static void look_at_a_folder(long me, long i, unsigned *seed)
{
	ntfs_inode_t *folder, *f;
	int err;

	(void)me; (void)seed;
	if (i >= made)
		return;
	err = tree_folder(i + 1, &folder);
	if (!err) {
		for (int k = 0; k < 2 && !err; k++) {
			err = ntfs_lookup(folder, k ? "one" : "two", &f);
			if (err)
				break;
			if (!holds(f, 600, k, i))
				err = -EILSEQ;
			ntfs_inode_put(f);
		}
		ntfs_inode_put(folder);
	}
	if (err)
		went_wrong("looking at folder", i, err);
}

/* Hung. A changed file or folder was written when it was dropped, which takes the
 * lock of the folder it is in, and that folder was the one being worked on. */
static void many_folders(void)
{
	one_by_one(grow_a_tree, MANY / 3);
	made = t.done[0];
	mount_again();
	one_by_one(look_at_a_folder, made);
}

static void change_a_time(long me, long i, unsigned *seed)
{
	struct ntfs_attr at = { .mtime = { .sec = 1700000000 + i } };
	ntfs_inode_t *f;
	char name[32];
	int err;

	(void)me;
	snprintf(name, sizeof(name), "old %d.txt", rand_r(seed) % MANY);
	err = ntfs_lookup(t.dir, name, &f);
	if (!err) {
		err = ntfs_setattr(f, &at, NTFS_SETATTR_MTIME);
		ntfs_inode_put(f);
	}
	if (err)
		went_wrong("changing time", i, err);
}

/* An entry is opened during the listing, as the extension does. */
static int look_inside(const struct ntfs_dirent *e, void *ctx)
{
	ntfs_inode_t *f;
	char got[16];
	size_t len;
	int err;

	if (e->name[0] == '.')
		return 0;
	err = ntfs_inode_get(t.vol, e->inode_no, &f);
	if (!err) {
		if (ntfs_getxattr(f, "not there", got, sizeof(got), &len) != -ENOATTR)
			err = -EILSEQ;
		ntfs_inode_put(f);
	}
	if (err)
		*(int *)ctx = err;
	return t.stop || err;
}

static void list_and_look_inside(long me, long i, unsigned *seed)
{
	uint64_t cookie = 0;
	bool eof = false;
	int err = 0;

	(void)me; (void)seed;
	while (!eof && !err && !t.stop)
		err = ntfs_readdir(t.dir, &cookie, true, look_inside, &err, &eof);
	if (err)
		went_wrong("listing", i, err);
}

/* Hung, within about a second. */
static void many_files_in_an_open_folder(void)
{
	step_fn *const step[] = { list_and_look_inside, change_a_time, sync_volume };

	old_files(MANY);
	side_by_side(step, 3);
}

/* As in <linux/fs.h>, which does not go with ntfscore.h. */
#define NTFS_INODE_CACHE_MAX	4096
unsigned long inode_cache_count(void);

/* The index has a copy of what kind of reparse point an entry is. Clear those of
 * the links, as they are for some that were made by other drivers: a listing then
 * has to look at the file. */
static void forget_kinds(void)
{
	static const uint8_t name[] = { 'l', 0, 'i', 0, 'n', 0, 'k', 0, ' ', 0 };
	static const uint8_t link[] = { 0x0c, 0, 0, 0xa0 };	/* IO_REPARSE_TAG_SYMLINK */
	int fd = open(image, O_RDWR);
	uint8_t *map, *at, *end;
	struct stat st;
	long n = 0;

	CHECK(fd >= 0 && fstat(fd, &st) == 0);
	map = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(map != MAP_FAILED);
	if (map == MAP_FAILED)
		return;
	end = map + st.st_size;
	for (at = map + 0x42; (at = memmem(at, end - at, name, sizeof(name))); at++) {
		uint8_t *tag = at - 0x42 + 0x3c;	/* both in a $FILE_NAME */

		/* The last two bytes of a sector are kept somewhere else. */
		if (memcmp(tag, link, 4) || (tag - map) % 512 > 506)
			continue;
		memset(tag, 0, 4);
		n++;
	}
	munmap(map, st.st_size);
	close(fd);
	CHECK(n > made);
}

static struct {
	unsigned long most;	/* that nobody uses, but that are in memory */
	long links;
} seen;

static int count_cached(const struct ntfs_dirent *e, void *ctx)
{
	unsigned long n = inode_cache_count();

	(void)ctx;
	if (n > seen.most)
		seen.most = n;
	seen.links += e->type == NTFS_ITEM_SYMLINK;
	return 0;
}

static void list_in_one_call(bool details)
{
	uint64_t cookie = 0;
	bool eof = false;

	memset(&seen, 0, sizeof(seen));
	CHECK(ntfs_readdir(t.dir, &cookie, details, count_cached, NULL, &eof) == 0);
	CHECK(eof && seen.links == made);
	CHECK(seen.most > 0 && seen.most <= NTFS_INODE_CACHE_MAX);
}

/* The other half of finding 63: files do go, at the end of a call, and during a
 * listing after each. */
static void memory_has_a_limit(void)
{
	static ntfs_inode_t *held[MANY];
	char name[32];

	one_by_one(make_a_link, MANY);
	made = t.done[0];
	CHECK(inode_cache_count() == NTFS_INODE_CACHE_MAX);

	/* As when macOS makes room for others. The last one stays, and is one too
	 * many until the next call. */
	for (int i = 0; i < MANY; i++) {
		snprintf(name, sizeof(name), "link %d", i);
		CHECK(ntfs_lookup(t.dir, name, &held[i]) == 0);
	}
	for (int i = 0; i < MANY; i++)
		ntfs_inode_put(held[i]);
	CHECK(inode_cache_count() == NTFS_INODE_CACHE_MAX + 1);
	CHECK(ntfs_volume_sync(t.vol) == 0);
	CHECK(inode_cache_count() == NTFS_INODE_CACHE_MAX);

	mount_again();
	list_in_one_call(true);
	mount_changed(forget_kinds);
	list_in_one_call(false);
}

/* ---- everything at once ------------------------------------------------- */

/*
 * Three threads, each with files of its own in the same three folders. A thread
 * knows what is in its files and attributes, whatever the others do next to them.
 */
#define WORKERS		3
#define MINE		12

static struct mine {
	bool there;
	int dir;
	size_t len;
	long what;		/* what fill() put into it */
	size_t attr_len;
	long attr;
} mine[WORKERS][MINE];
static ntfs_inode_t *place[3];

static void mine_name(char *name, size_t size, long me, int n)
{
	snprintf(name, size, n & 1 ? "%ld.%d" : "file %2$d, the one with the long name, of worker %1$ld.txt",
		 me, n);
}

static void anything(long me, long i, unsigned *seed)
{
	static _Thread_local char data[40000], got[2000];
	int n = rand_r(seed) % MINE, op = rand_r(seed) % 14, err = 0, to;
	struct mine *m = &mine[me][n];
	ntfs_inode_t *f = NULL;
	const char *what = "?";
	char name[80], other[80];
	uint64_t cookie = 0;
	bool eof = false;
	size_t len;

	mine_name(name, sizeof(name), me, n);
	if (!m->there) {
		what = "create";
		m->dir = rand_r(seed) % 3;
		err = ntfs_create(place[m->dir], name, 0100644, &f);
		m->there = !err;
		m->len = m->attr_len = 0;
	} else {
		what = "lookup";
		err = ntfs_lookup(place[m->dir], name, &f);
	}
	if (err)
		goto out;

	switch (op) {
	case 0: case 1: case 2:
		what = "write";
		len = 1 + rand_r(seed) % (op ? 3000 : sizeof(data));
		fill(data, len, me, i);
		err = ntfs_truncate(f, 0);
		if (!err && ntfs_write(f, data, len, 0) != (ssize_t)len)
			err = -EIO;
		m->len = len;
		m->what = i;
		break;
	case 3: case 4:
		what = "read";
		err = holds(f, m->len, me, m->what) ? 0 : -EILSEQ;
		break;
	case 5: case 6:
		what = "set attribute";
		len = 1 + rand_r(seed) % 1500;
		fill(data, len, me, i);
		err = ntfs_setxattr(f, "note", data, len, 0);
		m->attr_len = len;
		m->attr = i;
		break;
	case 7:
		what = "get attribute";
		if (!m->attr_len)
			break;
		err = ntfs_getxattr(f, "note", got, sizeof(got), &len);
		fill(data, m->attr_len, me, m->attr);
		if (!err && (len != m->attr_len || memcmp(got, data, len)))
			err = -EILSEQ;
		break;
	case 8:
		what = "remove attribute";
		if (m->attr_len)
			err = ntfs_removexattr(f, "note");
		m->attr_len = 0;
		break;
	case 9: case 10:
		what = "rename";
		to = rand_r(seed) % 3;
		mine_name(other, sizeof(other), me, n);
		err = ntfs_rename(place[m->dir], name, place[to], other);
		if (!err)
			m->dir = to;
		break;
	case 11:
		what = "delete";
		err = ntfs_unlink(place[m->dir], name);
		m->there = false;
		break;
	case 12:
		what = "list";
		while (!eof && !err)
			err = ntfs_readdir(place[rand_r(seed) % 3], &cookie, true,
					   nothing, NULL, &eof);
		break;
	case 13:
		what = "flush";
		err = ntfs_fsync(f, rand_r(seed) & 1);
		break;
	}
out:
	if (f)
		ntfs_inode_put(f);
	if (err) {
		if (!t.stop)
			fprintf(stderr, "FAIL: worker %ld, step %ld, %s: %d\n", me, i, what, err);
		t.stop = true;
		failures++;
	}
}

static void check_mine(void)
{
	long bad = 0;

	for (long me = 0; me < WORKERS; me++) {
		for (int n = 0; n < MINE; n++) {
			ntfs_inode_t *f;
			char name[80];

			if (!mine[me][n].there)
				continue;
			mine_name(name, sizeof(name), me, n);
			if (ntfs_lookup(place[mine[me][n].dir], name, &f)) {
				bad++;
				continue;
			}
			bad += !holds(f, mine[me][n].len, me, mine[me][n].what);
			ntfs_inode_put(f);
		}
	}
	CHECK(bad == 0);
}

static void find_places(void)
{
	place[0] = t.dir;
	CHECK(ntfs_lookup(t.dir, "inner", &place[1]) == 0);
	CHECK(ntfs_lookup(place[1], "innermost", &place[2]) == 0);
}

static void everything_at_once(void)
{
	step_fn *const step[WORKERS] = { anything, anything, anything };

	CHECK(ntfs_mkdir(t.dir, "inner", 0755, &place[1]) == 0);
	CHECK(ntfs_mkdir(place[1], "innermost", 0755, &place[2]) == 0);
	place[0] = t.dir;
	side_by_side(step, WORKERS);
	check_mine();

	/* And the same from the disk. */
	ntfs_inode_put(place[2]);
	ntfs_inode_put(place[1]);
	mount_again();
	find_places();
	check_mine();
	ntfs_inode_put(place[2]);
	ntfs_inode_put(place[1]);
}

/* ---- each case in a child, on a volume of its own ----------------------- */

/* The boot sector of a volume with 512-byte sectors then says 4096. That puts four
 * file records into one sector, and the disk refuses to write less than all four
 * (finding 66). mkntfs does not make such a volume. */
static bool to_4096_byte_sectors(void)
{
	int fd = open(image, O_RDWR), i;
	uint64_t sectors = 0;
	unsigned char b[512];
	bool ok;

	if (fd < 0)
		return false;
	ok = pread(fd, b, sizeof(b), 0) == (ssize_t)sizeof(b) &&
	     b[0x0b] == 0 && b[0x0c] == 2 && b[0x0d] == 8;
	for (i = 7; i >= 0; i--)
		sectors = sectors << 8 | b[0x28 + i];
	sectors /= 8;
	b[0x0c] = 0x10;
	b[0x0d] = 1;
	for (i = 0; i < 8; i++)
		b[0x28 + i] = (unsigned char)(sectors >> 8 * i);
	ok = ok && pwrite(fd, b, sizeof(b), 0) == (ssize_t)sizeof(b) &&
	     pwrite(fd, b, sizeof(b), (off_t)(sectors * 4096)) == (ssize_t)sizeof(b);
	close(fd);
	return ok;
}

static bool make_image(const char *fixture, int cluster)
{
	char cmd[2600];

	snprintf(image, sizeof(image), "/tmp/ttntfs-threads-%d.img", (int)getpid());
	four_k = cluster == FOUR_K;
	if (fixture)
		snprintf(cmd, sizeof(cmd), "cp -c '%s/%s' '%s' || cp '%s/%s' '%s'",
			 env_or("NTFS_IMAGES", "tools/images"), fixture, image,
			 env_or("NTFS_IMAGES", "tools/images"), fixture, image);
	else
		snprintf(cmd, sizeof(cmd),
			 "rm -f '%s' && mkfile -n 512m '%s' && '%s' -F -Q -c %d '%s'",
			 image, image, env_or("NTFS_MKNTFS", "tools/.local/sbin/mkntfs"),
			 cluster > 0 ? cluster : 4096, image);
	return run_quiet(cmd) == 0 && (!four_k || to_4096_byte_sectors());
}

static void in_child(const char *what, void (*fn)(void), const char *fixture,
		     int cluster)
{
	const char *ntfsck = env_or("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck");
	char cmd[2600];
	pid_t pid;
	int st = 0;

	if (!make_image(fixture, cluster)) {
		fprintf(stderr, "SKIP %s: no volume to run it on\n", what);
		unlink(image);
		return;
	}
	fflush(NULL);
	pid = fork();
	if (pid == 0) {
		alarm(120);
		ntfs_set_logger(logger, NULL);
		if (mount_image() ||
		    (fixture ? ntfs_lookup(t.root, "compressed", &t.dir) :
			       ntfs_mkdir(t.root, "folder", 0755, &t.dir)))
			_exit(4);
		fn();
		ntfs_inode_put(t.dir);
		unmount_image();
		fflush(NULL);
		_exit(failures ? 1 : 0);
	}
	checks++;
	if (pid < 0 || waitpid(pid, &st, 0) != pid || st != 0) {
		failures++;
		fprintf(stderr, "FAIL %s: %s\n", what,
			WIFSIGNALED(st) ? strsignal(WTERMSIG(st)) : "see above");
	}
	if (access(ntfsck, X_OK) == 0) {
		snprintf(cmd, sizeof(cmd), "'%s' -n '%s'", ntfsck, image);
		checks++;
		if (run_quiet(cmd) != 0) {
			failures++;
			fprintf(stderr, "FAIL: ntfsck -n after %s\n", what);
		}
	} else {
		fprintf(stderr, "SKIP structural check after %s: no ntfsck\n", what);
	}
	unlink(image);
	printf("%s\n", what);
}

int main(int argc, char **argv)
{
	static const struct {
		const char *what;
		void (*fn)(void);
		const char *fixture;	/* or a new volume... */
		int cluster;		/* ...with this cluster size, or 4096, or FOUR_K */
	} cases[] = {
		{ "two copies into one folder", two_copies, NULL, 0 },
		{ "a copy into an open folder", copy_into_an_open_folder, NULL, 0 },
		{ "new files with attributes in an open folder", attributes_in_an_open_folder, NULL, 0 },
		{ "two copies into an open folder", two_copies_into_an_open_folder, NULL, 0 },
		{ "a file replaced during a sync", replaced_during_a_sync, NULL, 0 },
		{ "a file that grows during a sync", growing_during_a_sync, NULL, 0 },
		{ "the same with clusters of 512 bytes", growing_during_a_sync, NULL, 512 },
		{ "links in an open folder", links_in_an_open_folder, NULL, 0 },
		{ "a compressed file in an open folder", compressed_in_an_open_folder,
		  "compressed-sparse.img", 0 },
		{ "a folder flushed while it is in use", folder_flushed_in_use, NULL, 0 },
		{ "attributes read by several threads", attributes_read_at_once, NULL, 0 },
		{ "an attribute opened by several threads", attribute_opened_at_once, NULL, 0 },
		{ "files loaded while $MFT is written", loaded_while_mft_is_written, NULL, 0 },
		{ "everything at once", everything_at_once, NULL, 0 },
		{ "more links than fit in memory", many_links, NULL, 0 },
		{ "a tree of more folders than fit in memory", many_folders, NULL, 0 },
		{ "an open folder with more files than fit in memory",
		  many_files_in_an_open_folder, NULL, 0 },
		{ "the memory for files has a limit", memory_has_a_limit, NULL, 0 },
		{ "everything at once on a disk with 4096-byte sectors", everything_at_once,
		  NULL, FOUR_K },
	};

	/* The number of a case runs only that one. */
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		if (argc < 2 || atoi(argv[1]) == (int)i)
			in_child(cases[i].what, cases[i].fn, cases[i].fixture,
				 cases[i].cluster);
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
