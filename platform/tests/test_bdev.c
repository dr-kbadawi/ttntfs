/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 TechTag GmbH */
/*
 * Tests for platform/src/bdev_file.c, bdev_blocks.c and bio.c over a temporary
 * image file and hand-made devices.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/bio.h>
#include <linux/pagemap.h>
#include <ntfsport/bdev.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define IMG_SIZE (1u << 20)

static char path[4096];

static void make_image(void)
{
	const char *tmp = getenv("TMPDIR");
	int fd;
	unsigned char *buf = malloc(IMG_SIZE);
	unsigned i;

	snprintf(path, sizeof(path), "%s/ntfs_test_bdev_XXXXXX", tmp ? tmp : "/tmp");
	fd = mkstemp(path);
	CHECK(fd >= 0);
	for (i = 0; i < IMG_SIZE; i++)
		buf[i] = (unsigned char)(i * 7 + (i >> 8));
	CHECK(write(fd, buf, IMG_SIZE) == IMG_SIZE);
	close(fd);
	free(buf);
}

static unsigned char expect(unsigned i) { return (unsigned char)(i * 7 + (i >> 8)); }

static void test_rw(void)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	unsigned char buf[8192], pat[777];
	unsigned i;

	CHECK(dev != NULL);
	if (!dev)
		return;
	CHECK(bdev_nr_bytes(dev) == IMG_SIZE);
	CHECK(bdev_logical_block_size(dev) == 512);
	CHECK(!dev->read_only);
	CHECK(dev->bd_mapping != NULL);

	/* Aligned and unaligned reads. */
	CHECK(ntfs_bdev_read(dev, buf, 4096, 4096) == 0);
	for (i = 0; i < 4096; i++)
		if (buf[i] != expect(4096 + i)) { CHECK(0); break; }
	CHECK(ntfs_bdev_read(dev, buf, 1234, 777) == 0);
	for (i = 0; i < 777; i++)
		if (buf[i] != expect(1234 + i)) { CHECK(0); break; }

	/* Unaligned write, read back, neighbours intact. */
	memset(pat, 0xAB, sizeof(pat));
	CHECK(ntfs_bdev_write(dev, pat, 100000, 777) == 0);
	CHECK(ntfs_bdev_read(dev, buf, 99990, 800) == 0);
	for (i = 0; i < 10; i++) CHECK(buf[i] == expect(99990 + i));
	for (i = 10; i < 787; i++) if (buf[i] != 0xAB) { CHECK(0); break; }
	for (i = 787; i < 800; i++) CHECK(buf[i] == expect(99990 + i));

	/* Bounds. */
	CHECK(ntfs_bdev_read(dev, buf, IMG_SIZE - 100, 200) == -EIO);
	CHECK(ntfs_bdev_read(dev, buf, IMG_SIZE, 1) == -EIO);
	CHECK(ntfs_bdev_write(dev, buf, IMG_SIZE - 100, 200) == -EIO);
	CHECK(ntfs_bdev_read(dev, buf, IMG_SIZE - 100, 100) == 0);
	CHECK(ntfs_bdev_read(dev, buf, 0, 0) == 0);

	CHECK(ntfs_bdev_flush(dev) == 0);
	{
		int d = ntfs_bdev_discard(dev, 65536, 65536);
		CHECK(d == 0 || d == -EOPNOTSUPP);
		CHECK(ntfs_bdev_discard(dev, IMG_SIZE, 4096) == -EINVAL);
	}

	/* bd_mapping: reads through the page cache see device bytes; the
	 * last folio beyond EOF is zero-filled. */
	{
		struct folio *f = read_mapping_folio(dev->bd_mapping, 3, NULL);
		CHECK(!IS_ERR(f));
		if (!IS_ERR(f)) {
			unsigned char *p = folio_address(f);
			for (i = 0; i < PAGE_SIZE; i++)
				if (p[i] != expect(3 * PAGE_SIZE + i)) { CHECK(0); break; }
			folio_put(f);
		}
		f = read_mapping_folio(dev->bd_mapping, IMG_SIZE / PAGE_SIZE + 5, NULL);
		CHECK(!IS_ERR(f));
		if (!IS_ERR(f)) {
			unsigned char *p = folio_address(f);
			for (i = 0; i < PAGE_SIZE; i++)
				if (p[i]) { CHECK(0); break; }
			folio_put(f);
		}
	}

	/* bio write through a standalone page invalidates bd_mapping. */
	{
		struct page *pg = alloc_page(GFP_KERNEL);
		struct bio *bio = bio_alloc(dev, 1, REQ_OP_WRITE, GFP_NOIO);
		struct folio *f;
		unsigned char *p;

		CHECK(pg && bio);
		memset(page_address(pg), 0x5C, PAGE_SIZE);
		bio->bi_iter.bi_sector = (3 * PAGE_SIZE) >> SECTOR_SHIFT;
		CHECK(bio_add_page(bio, pg, PAGE_SIZE, 0) == PAGE_SIZE);
		CHECK(submit_bio_wait(bio) == 0);
		bio_put(bio);
		put_page(pg);
		f = read_mapping_folio(dev->bd_mapping, 3, NULL);
		CHECK(!IS_ERR(f));
		if (!IS_ERR(f)) {
			p = folio_address(f);
			for (i = 0; i < PAGE_SIZE; i++)
				if (p[i] != 0x5C) { CHECK(0); break; }
			folio_put(f);
		}
		CHECK(ntfs_bdev_read(dev, buf, 3 * PAGE_SIZE, 512) == 0 && buf[0] == 0x5C && buf[511] == 0x5C);
	}

	/* vmap/vunmap: contiguous copy, write-back on unmap. */
	{
		struct page *pgs[3];
		char *v;
		int k;
		for (k = 0; k < 3; k++) {
			pgs[k] = alloc_page(GFP_KERNEL | __GFP_ZERO);
			memset(page_address(pgs[k]), 'a' + k, PAGE_SIZE);
		}
		v = vmap(pgs, 3, VM_MAP, PAGE_KERNEL);
		CHECK(v && v[0] == 'a' && v[PAGE_SIZE] == 'b' && v[2 * PAGE_SIZE + 5] == 'c');
		v[PAGE_SIZE + 1] = 'Z';
		vunmap(v);
		CHECK(((char *)page_address(pgs[1]))[1] == 'Z');
		for (k = 0; k < 3; k++)
			__free_page(pgs[k]);
	}

	ntfs_bdev_close(dev);
}

static void test_readonly_and_fd(void)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	unsigned char buf[512];
	int fd;

	CHECK(dev && dev->read_only);
	if (dev) {
		CHECK(ntfs_bdev_write(dev, buf, 0, 512) == -EROFS);
		CHECK(ntfs_bdev_read(dev, buf, 0, 512) == 0);
		ntfs_bdev_close(dev);
	}
	fd = open(path, O_RDWR);
	CHECK(fd >= 0);
	dev = ntfs_bdev_open_fd(fd, false, "fdtest");
	CHECK(dev && !strcmp(dev->name, "fdtest") && bdev_nr_bytes(dev) == IMG_SIZE);
	if (dev)
		ntfs_bdev_close(dev);
	CHECK(fcntl(fd, F_GETFD) != -1);	/* still open: not owned */
	close(fd);
	CHECK(ntfs_bdev_open_path("/nonexistent/ntfs/image", true) == NULL);
}

/* --- writes of part of a block, from several threads -------------------- */

/*
 * To write part of a block, bdev_blocks.c fetches the block, changes the part
 * and writes the block back. Threads that change different parts of the same
 * block must not lose each other's bytes, so this happens one after the other.
 */
struct rmw_arg { struct ntfs_bdev *dev; int lane; int iters; int fails; };

static void *rmw_main(void *arg)
{
	struct rmw_arg *a = arg;
	unsigned char pat[64], back[64];
	u64 off = 8192 + (u64)a->lane * 64;		/* all lanes in block 8192.. */
	int i;

	for (i = 0; i < a->iters; i++) {
		memset(pat, (a->lane << 4) | (i & 15), sizeof(pat));
		if (ntfs_bdev_write(a->dev, pat, off, sizeof(pat)) != 0 ||
		    ntfs_bdev_read(a->dev, back, off, sizeof(back)) != 0 ||
		    memcmp(pat, back, sizeof(pat)) != 0)
			a->fails++;
	}
	return NULL;
}

static void test_rmw_race(void)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	enum { LANES = 8 };
	pthread_t th[LANES];
	struct rmw_arg a[LANES];
	unsigned char blk[4096];
	int i;

	CHECK(dev != NULL);
	if (!dev)
		return;
	ntfs_bdev_file_set_alignment(dev, 4096);
	CHECK(bdev_logical_block_size(dev) == 4096);
	/* Any range works, also on a disk that takes whole blocks only. */
	CHECK(ntfs_bdev_read(dev, blk, 4096 + 100, 300) == 0);
	for (i = 0; i < 300; i++)
		if (blk[i] != expect(4096 + 100 + i)) { CHECK(0); break; }
	for (i = 0; i < LANES; i++) {
		a[i].dev = dev; a[i].lane = i; a[i].iters = 2000; a[i].fails = 0;
		pthread_create(&th[i], NULL, rmw_main, &a[i]);
	}
	for (i = 0; i < LANES; i++) {
		pthread_join(th[i], NULL);
		CHECK(a[i].fails == 0);
	}
	/* Final state: every lane holds its last pattern; the rest of the
	 * block is untouched. */
	CHECK(ntfs_bdev_read(dev, blk, 8192, 4096) == 0);
	for (i = 0; i < LANES; i++) {
		unsigned char want = (unsigned char)((i << 4) | ((a[i].iters - 1) & 15));
		int k;
		for (k = 0; k < 64; k++)
			if (blk[i * 64 + k] != want) { CHECK(0); break; }
	}
	for (i = LANES * 64; i < 4096; i++)
		if (blk[i] != expect(8192 + i)) { CHECK(0); break; }
	ntfs_bdev_close(dev);
}

/* --- whole blocks -------------------------------------------------------- */

/*
 * A disk as strict as the app's own device (fskit/Bridge/ntfs_bdev_fskit.m): it
 * takes whole blocks and refuses everything else.
 *
 * Finding 66: the driver asks for less than a block on a disk with 4096-byte
 * sectors. The file device used to complete such requests, the app's device
 * refused them. So no such disk could be mounted, and all tests passed.
 */
static struct {
	u8 data[64 * 1024];
	atomic_int reads, writes, refused;
	int read_err, write_err;	/* what the next requests return */
	int pause;			/* microseconds, after a read */
} disk;

static bool strict_takes(struct ntfs_bdev *d, size_t c, u64 off)
{
	if (c && !(c % d->logical_block_size) && !(off % d->logical_block_size) &&
	    off <= sizeof(disk.data) && c <= sizeof(disk.data) - off)
		return true;
	disk.refused++;
	return false;
}

static ssize_t strict_pread(struct ntfs_bdev *d, void *buf, size_t c, u64 off)
{
	if (!strict_takes(d, c, off))
		return -EINVAL;
	disk.reads++;
	if (disk.read_err)
		return disk.read_err;
	memcpy(buf, disk.data + off, c);
	if (disk.pause)
		usleep((useconds_t)disk.pause);
	return (ssize_t)c;
}

static ssize_t strict_pwrite(struct ntfs_bdev *d, const void *buf, size_t c, u64 off)
{
	if (!strict_takes(d, c, off))
		return -EINVAL;
	disk.writes++;
	if (disk.write_err)
		return disk.write_err;
	memcpy(disk.data + off, buf, c);
	return (ssize_t)c;
}

static const struct ntfs_bdev_ops strict_ops = {
	.pread = strict_pread, .pwrite = strict_pwrite,
};

static void strict_disk(struct ntfs_bdev *dev, u32 block)
{
	memset(dev, 0, sizeof(*dev));
	memset(&disk, 0, sizeof(disk));
	dev->ops = &strict_ops;
	dev->logical_block_size = block;
	dev->physical_block_size = 4096;
	dev->size_bytes = sizeof(disk.data);
	for (unsigned i = 0; i < sizeof(disk.data); i++)
		disk.data[i] = expect(i);
}

/* Any range of bytes can be read and written, the disk gets whole blocks only,
 * and nothing around the range changes. */
static void test_any_range(void)
{
	static const u64 starts[] = { 0, 1, 511, 512, 1000, 1024, 3072, 4095, 4096, 4097,
				      8192, 12288 + 512 };
	static const size_t lengths[] = { 1, 7, 511, 512, 1024, 2048, 4095, 4096, 4097,
					  8192, 9000 };
	static const u32 blocks[] = { 512, 4096 };
	static u8 model[sizeof(disk.data)], buf[16384];
	struct ntfs_bdev dev;
	u8 tag = 0;

	for (unsigned b = 0; b < sizeof(blocks) / sizeof(blocks[0]); b++) {
		strict_disk(&dev, blocks[b]);
		memcpy(model, disk.data, sizeof(model));
		for (unsigned s = 0; s < sizeof(starts) / sizeof(starts[0]); s++)
			for (unsigned l = 0; l < sizeof(lengths) / sizeof(lengths[0]); l++) {
				u64 off = starts[s];
				size_t len = lengths[l];
				bool whole = !(off % blocks[b]) && !(len % blocks[b]);

				disk.reads = disk.writes = 0;
				CHECK(ntfs_bdev_read(&dev, buf, off, len) == 0);
				CHECK(memcmp(buf, model + off, len) == 0);
				CHECK(disk.reads == 1 && disk.writes == 0);

				memset(buf, ++tag, len);
				memcpy(model + off, buf, len);
				disk.reads = disk.writes = 0;
				CHECK(ntfs_bdev_write(&dev, buf, off, len) == 0);
				CHECK(memcmp(disk.data, model, sizeof(model)) == 0);
				/* Whole blocks are written as they are, without a read. */
				CHECK(disk.reads == (whole ? 0 : 1) && disk.writes == 1);
			}
		/* Up to the last byte, and not one further. */
		CHECK(ntfs_bdev_write(&dev, "end", sizeof(disk.data) - 3, 3) == 0);
		CHECK(memcmp(disk.data + sizeof(disk.data) - 3, "end", 3) == 0);
		CHECK(ntfs_bdev_read(&dev, buf, sizeof(disk.data) - 3, 4) == -EIO);
		CHECK(ntfs_bdev_write(&dev, buf, sizeof(disk.data) - 3, 4) == -EIO);
		CHECK(disk.refused == 0);
	}
}

/* What the disk reports reaches the caller, and a write that cannot read the
 * blocks it changes writes nothing. */
static void test_part_of_a_block_fails(void)
{
	struct ntfs_bdev dev;
	u8 buf[512] = { 0 };

	strict_disk(&dev, 4096);
	disk.read_err = -ENXIO;
	CHECK(ntfs_bdev_read(&dev, buf, 512, 512) == -ENXIO);
	CHECK(dev.io_err == -ENXIO);
	dev.io_err = 0;
	CHECK(ntfs_bdev_write(&dev, buf, 512, 512) == -ENXIO);
	CHECK(dev.io_err == -ENXIO && disk.writes == 0);

	disk.read_err = 0;
	disk.write_err = -ENOSPC;
	CHECK(ntfs_bdev_write(&dev, buf, 512, 512) == -ENOSPC);
	CHECK(ntfs_bdev_write(&dev, buf, 0, 4096) == -ENOSPC);
	disk.write_err = 0;
	/* Nothing is left locked behind a failure. */
	CHECK(ntfs_bdev_write(&dev, buf, 512, 512) == 0);

	dev.read_only = true;
	disk.reads = disk.writes = 0;
	CHECK(ntfs_bdev_write(&dev, buf, 512, 512) == -EROFS);
	CHECK(disk.reads == 0 && disk.writes == 0);
}

/* A file that stands in for a disk is as strict as one. */
static void test_file_as_a_disk(void)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	unsigned char buf[4096];

	CHECK(dev != NULL);
	if (!dev)
		return;
	ntfs_bdev_file_set_alignment(dev, 4096);
	CHECK(dev->ops->pread(dev, buf, 4096, 4096) == 4096);
	CHECK(dev->ops->pread(dev, buf, 512, 4096) == -EINVAL);
	CHECK(dev->ops->pread(dev, buf, 4096, 512) == -EINVAL);
	CHECK(dev->ops->pwrite(dev, buf, 512, 4096) == -EINVAL);
	CHECK(dev->ops->pwrite(dev, buf, 4096, 512) == -EINVAL);
	ntfs_bdev_close(dev);
}

/* An image file can end in the middle of a block. All of it can be read and
 * written, and it does not grow. */
static void test_file_with_an_odd_end(void)
{
	enum { SIZE = 2 * 4096 + 700 };
	char odd[sizeof(path) + 8];
	unsigned char buf[4096], back[100];
	struct ntfs_bdev *dev;
	struct folio *f;
	int fd, i;

	snprintf(odd, sizeof(odd), "%s.odd", path);
	fd = open(odd, O_RDWR | O_CREAT | O_TRUNC, 0600);
	CHECK(fd >= 0);
	for (i = 0; i < SIZE; i++) {
		buf[0] = expect((unsigned)i);
		CHECK(write(fd, buf, 1) == 1);
	}
	close(fd);
	dev = ntfs_bdev_open_path(odd, false);
	CHECK(dev != NULL);
	if (!dev)
		return;
	CHECK(ntfs_bdev_read(dev, back, SIZE - 100, 100) == 0);
	for (i = 0; i < 100; i++)
		if (back[i] != expect((unsigned)(SIZE - 100 + i))) { CHECK(0); break; }
	f = read_mapping_folio(dev->bd_mapping, 2, NULL);
	CHECK(!IS_ERR(f));
	if (!IS_ERR(f)) {
		const unsigned char *p = folio_address(f);

		CHECK(p[0] == expect(8192) && p[699] == expect(8192 + 699) && p[700] == 0);
		folio_put(f);
	}
	memset(back, 0xEE, sizeof(back));
	CHECK(ntfs_bdev_write(dev, back, SIZE - 100, 100) == 0);
	ntfs_bdev_close(dev);
	fd = open(odd, O_RDONLY);
	CHECK(pread(fd, buf, sizeof(buf), 8192) == 700);
	CHECK(buf[599] == expect(8192 + 599) && buf[600] == 0xEE && buf[699] == 0xEE);
	close(fd);
	unlink(odd);
}

/*
 * One thread writes a whole block, over and over, another one 64 bytes of it.
 * Between fetching the block and writing it back, the second must not miss what
 * the first has written. If it does, the first finds an old version of its block.
 */
static struct ntfs_bdev shared_dev;
static atomic_bool enough;

static void *write_a_part(void *arg)
{
	u8 part[64];

	(void)arg;
	memset(part, 0xFF, sizeof(part));
	while (!enough)
		if (ntfs_bdev_write(&shared_dev, part, 8192, sizeof(part)) != 0)
			return (void *)1;
	return NULL;
}

static void test_part_against_whole_block(void)
{
	static u8 mine[4096], back[4096];
	int stale = 0, i;
	void *failed;
	pthread_t th;

	strict_disk(&shared_dev, 4096);
	disk.pause = 100;
	enough = false;
	CHECK(pthread_create(&th, NULL, write_a_part, NULL) == 0);
	for (i = 0; i < 500; i++) {
		memset(mine, i & 0x7f, sizeof(mine));
		CHECK(ntfs_bdev_write(&shared_dev, mine, 8192, sizeof(mine)) == 0);
		CHECK(ntfs_bdev_read(&shared_dev, back, 8192, sizeof(back)) == 0);
		stale += memcmp(mine + 64, back + 64, sizeof(mine) - 64) != 0;
	}
	enough = true;
	pthread_join(th, &failed);
	CHECK(stale == 0);
	CHECK(failed == NULL);
}

/* --- workqueues and wait queues ---------------------------------------- */

#include <linux/workqueue.h>
#include <linux/wait.h>

struct selffree_work { struct work_struct work; int *ran; };

/* The kernel allows a work function to free its own work_struct (the
 * queue must not touch it after the function returns). */
static void selffree_fn(struct work_struct *w)
{
	struct selffree_work *sw = container_of(w, struct selffree_work, work);
	__atomic_add_fetch(sw->ran, 1, __ATOMIC_SEQ_CST);
	free(sw);
}

struct slow_work { struct work_struct work; int started, done; int runs; };

static void slow_fn(struct work_struct *w)
{
	struct slow_work *sw = container_of(w, struct slow_work, work);
	__atomic_store_n(&sw->started, 1, __ATOMIC_SEQ_CST);
	usleep(20000);
	sw->runs++;
	__atomic_store_n(&sw->done, 1, __ATOMIC_SEQ_CST);
}

static void test_work(void)
{
	struct workqueue_struct *wq = alloc_workqueue("test-%d", 0, 1, 7);
	struct slow_work sw;
	int ran = 0, i;

	CHECK(wq != NULL);
	/* Self-freeing work items: use-after-free shows under ASan. */
	for (i = 0; i < 16; i++) {
		struct selffree_work *w = malloc(sizeof(*w));
		INIT_WORK(&w->work, selffree_fn);
		w->ran = &ran;
		CHECK(queue_work(wq, &w->work));
	}
	flush_workqueue(wq);
	CHECK(ran == 16);

	/* cancel_work_sync() while running waits for the function. */
	memset(&sw, 0, sizeof(sw));
	INIT_WORK(&sw.work, slow_fn);
	CHECK(queue_work(wq, &sw.work));
	while (!__atomic_load_n(&sw.started, __ATOMIC_SEQ_CST))
		usleep(100);
	CHECK(cancel_work_sync(&sw.work) == false);	/* was running, not pending */
	CHECK(__atomic_load_n(&sw.done, __ATOMIC_SEQ_CST) == 1);
	CHECK(sw.runs == 1);
	/* Pending item is dequeued; flush_work of an idle item is a no-op. */
	sw.started = sw.done = 0;
	destroy_workqueue(wq);
	wq = alloc_workqueue("test2", 0, 1);
	/* Queue while running -> runs once more after the current run. */
	CHECK(queue_work(wq, &sw.work));
	while (!__atomic_load_n(&sw.started, __ATOMIC_SEQ_CST))
		usleep(100);
	CHECK(queue_work(wq, &sw.work) == true);
	CHECK(queue_work(wq, &sw.work) == false);	/* already pending */
	flush_work(&sw.work);
	CHECK(sw.runs == 3);
	CHECK(flush_work(&sw.work) == false);
	CHECK(cancel_work_sync(&sw.work) == false);
	destroy_workqueue(wq);
	/* schedule_work on the system queue. */
	{
		struct selffree_work *w = malloc(sizeof(*w));
		INIT_WORK(&w->work, selffree_fn);
		w->ran = &ran;
		CHECK(schedule_work(&w->work));
		flush_workqueue(system_wq);
		CHECK(ran == 17);
	}
}

struct waiter_arg { wait_queue_head_t *q; int *flag; long worst_us; int iters; };

static void *waiter_main(void *arg)
{
	struct waiter_arg *w = arg;
	int i;

	for (i = 0; i < w->iters; i++) {
		struct timespec t0, t1;
		long us;
		wait_event(*w->q, __atomic_load_n(w->flag, __ATOMIC_SEQ_CST) >= i + 1);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		/* the setter stamps t0 just before wake_up */
		t0 = *(struct timespec *)(w + 1);
		us = (t1.tv_sec - t0.tv_sec) * 1000000L + (t1.tv_nsec - t0.tv_nsec) / 1000;
		if (us > w->worst_us)
			w->worst_us = us;
	}
	return NULL;
}

/* A state change followed by wake_up() must be seen promptly (the poll
 * fallback is 100 ms; a lost wake-up would show as ~100 ms latencies). */
static void test_wait(void)
{
	wait_queue_head_t q;
	int flag = 0, i;
	struct { struct waiter_arg a; struct timespec t0; } w;
	pthread_t th;

	init_waitqueue_head(&q);
	w.a.q = &q; w.a.flag = &flag; w.a.worst_us = 0; w.a.iters = 2000;
	pthread_create(&th, NULL, waiter_main, &w.a);
	for (i = 0; i < w.a.iters; i++) {
		usleep(50);
		clock_gettime(CLOCK_MONOTONIC, &w.t0);
		__atomic_store_n(&flag, i + 1, __ATOMIC_SEQ_CST);
		wake_up(&q);
	}
	pthread_join(th, NULL);
	CHECK(w.a.worst_us < 50000);
	destroy_waitqueue_head(&q);
}

/* --- allocator semantics ------------------------------------------------ */

struct ctor_obj { int magic; char pad[100]; };
static int ctor_calls;
static void obj_ctor(void *p) { ((struct ctor_obj *)p)->magic = 0x5a5a; ctor_calls++; }

static void test_mem(void)
{
	struct kmem_cache *c = kmem_cache_create("ctor", sizeof(struct ctor_obj), 0,
						 SLAB_HWCACHE_ALIGN, obj_ctor);
	struct ctor_obj *o[8];
	int i;
	char *p;

	CHECK(c != NULL);
	/* Every object handed out has been constructed, exactly like a slab
	 * object (the ntfs inode cache relies on inode_init_once having run). */
	for (i = 0; i < 8; i++) {
		o[i] = kmem_cache_alloc(c, GFP_KERNEL);
		CHECK(o[i] && o[i]->magic == 0x5a5a);
		CHECK(((uintptr_t)o[i] & 63) == 0);	/* SLAB_HWCACHE_ALIGN */
		o[i]->magic = 0;			/* dirty it before free */
	}
	for (i = 0; i < 8; i++)
		kmem_cache_free(c, o[i]);
	o[0] = kmem_cache_alloc(c, GFP_KERNEL);
	CHECK(o[0]->magic == 0x5a5a);
	kmem_cache_free(c, o[0]);
	CHECK(ctor_calls == 9);
	kmem_cache_destroy(c);
	/* krealloc grows with __GFP_ZERO zeroing the tail, keeps contents. */
	p = kmalloc(16, GFP_KERNEL);
	memset(p, 'x', 16);
	p = krealloc(p, 4096, GFP_KERNEL | __GFP_ZERO);
	CHECK(p && p[0] == 'x' && p[15] == 'x' && p[16] == 0 && p[4095] == 0);
	kfree(p);
	/* Page allocations are page aligned and zeroed on request. */
	{
		unsigned long a = get_zeroed_page(GFP_KERNEL);
		CHECK(a && (a & (PAGE_SIZE - 1)) == 0 && ((char *)a)[PAGE_SIZE - 1] == 0);
		free_page(a);
		a = __get_free_pages(GFP_KERNEL, 2);
		CHECK(a && (a & (PAGE_SIZE - 1)) == 0);
		free_pages(a, 2);
	}
}


/*
 * The bd_mapping contract.
 *
 * bdev.h says every ntfs_bdev must have one, and kernel code dereferences
 * sb->s_bdev->bd_mapping without ever checking it -- ntfs_empty_logfile() reads
 * ahead and writes back through it. Until 2026-09-13 only bdev_file.c created
 * one: the FSKit bridge builds its own struct ntfs_bdev by hand, got NULL, and
 * killed the extension on the first read-write mount of a volume whose journal
 * was not empty.
 *
 * test_rw() asserts bd_mapping on a *file* bdev, which is precisely the
 * implementation that always had it. This tests the contract instead, on a
 * hand-built device like the one the FSKit bridge makes.
 */
static u8 fake_store[64 * 1024];

static ssize_t fake_pread(struct ntfs_bdev *d, void *buf, size_t c, u64 off)
{
	(void)d;
	if (off >= sizeof(fake_store))
		return 0;
	if (c > sizeof(fake_store) - off)
		c = sizeof(fake_store) - off;
	memcpy(buf, fake_store + off, c);
	return (ssize_t)c;
}

static ssize_t fake_pwrite(struct ntfs_bdev *d, const void *buf, size_t c, u64 off)
{
	(void)d;
	if (off >= sizeof(fake_store))
		return 0;
	if (c > sizeof(fake_store) - off)
		c = sizeof(fake_store) - off;
	memcpy(fake_store + off, buf, c);
	return (ssize_t)c;
}

static int fake_flush(struct ntfs_bdev *d) { (void)d; return 0; }
static void fake_close(struct ntfs_bdev *d) { free(d); }

static const struct ntfs_bdev_ops fake_ops = {
	.pread = fake_pread, .pwrite = fake_pwrite,
	.flush = fake_flush, .discard = NULL, .close = fake_close,
};

static void test_bd_mapping_contract(void)
{
	struct ntfs_bdev *dev;
	struct folio *f;

	/* A device built the way the FSKit bridge builds one. */
	dev = calloc(1, sizeof(*dev));
	CHECK(dev != NULL);
	if (!dev)
		return;
	dev->ops = &fake_ops;
	dev->logical_block_size = 512;
	dev->physical_block_size = 512;
	dev->size_bytes = sizeof(fake_store);
	strlcpy(dev->name, "fake0", sizeof(dev->name));

	/* calloc alone leaves it NULL: that is the bug, and the reason the
	 * constructor must attach one explicitly. */
	CHECK(dev->bd_mapping == NULL);

	CHECK(ntfs_bdev_attach_mapping(dev) == 0);
	CHECK(dev->bd_mapping != NULL);
	/* Idempotent: a second call must not leak or replace the mapping. */
	{
		struct address_space *first = dev->bd_mapping;
		CHECK(ntfs_bdev_attach_mapping(dev) == 0);
		CHECK(dev->bd_mapping == first);
	}

	/* It has to be a working page cache over the device, not just non-NULL:
	 * this is what ntfs_empty_logfile() reads and writes through. */
	memset(fake_store, 0xAB, sizeof(fake_store));
	f = read_mapping_folio(dev->bd_mapping, 0, NULL);
	CHECK(!IS_ERR(f));
	if (!IS_ERR(f)) {
		CHECK(((u8 *)f->data)[0] == 0xAB);
		folio_unlock(f);
		folio_put(f);
	}
	/* And the flush path kernel code uses on it must work. */
	CHECK(filemap_write_and_wait(dev->bd_mapping) == 0);

	ntfs_bdev_detach_mapping(dev);
	CHECK(dev->bd_mapping == NULL);
	/* Detaching twice is safe (close paths call it unconditionally). */
	ntfs_bdev_detach_mapping(dev);
	CHECK(dev->bd_mapping == NULL);

	dev->ops->close(dev);
}

int main(void)
{
	make_image();
	test_rw();
	test_readonly_and_fd();
	test_rmw_race();
	test_any_range();
	test_part_of_a_block_fails();
	test_file_as_a_disk();
	test_file_with_an_odd_end();
	test_part_against_whole_block();
	test_work();
	test_wait();
	test_mem();
	test_bd_mapping_contract();
	unlink(path);
	pagecache_writeback_stop();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("test_bdev: ok\n");
	return 0;
}
