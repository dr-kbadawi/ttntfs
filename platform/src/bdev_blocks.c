/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 TechTag GmbH */
/*
 * bdev_blocks.c - what every block device has in common: whole blocks
 *
 * A disk takes whole logical blocks and refuses everything else. On most disks
 * a block is 512 bytes, and the driver never asks for less. On a disk with
 * 4096-byte sectors (4Kn) it does: 512 bytes of the boot sector, the header of
 * a journal page, one file record, which is 1024 bytes on some of these disks.
 *
 * Such requests are completed here, in the functions the driver calls, and not
 * by the devices. A read fetches the blocks around the request and hands out the
 * part that was asked for. A write fetches them, changes its part and writes
 * them back.
 *
 * This used to be in bdev_file.c, which the tools and the tests use. The app has
 * a device of its own (fskit/Bridge/ntfs_bdev_fskit.m). That one refused such
 * requests, so no 4Kn disk could be mounted, while every test passed (finding
 * 66 in docs/UPSTREAM-BUGS.md). Now a device gets whole blocks only, and refuses
 * anything else, in the tests as in the app.
 */
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>

#include <linux/kernel.h>
#include "ntfsport/bdev.h"

/*
 * Fetching blocks, changing them and writing them back takes three steps. If
 * another write to the same block came in between, its bytes would be put back
 * to what they were. So a write of part of a block has the device to itself.
 * Writes of whole blocks run side by side and only wait for one of those.
 *
 * The gates are picked by address instead of being kept in struct ntfs_bdev, so
 * there is nothing that a new kind of device could forget to set up. Two devices
 * that share one wait for each other now and then, nothing more.
 */
#define GATE_BITS	4
#define NR_GATES	(1u << GATE_BITS)

static pthread_rwlock_t gates[NR_GATES] = {
	[0 ... NR_GATES - 1] = PTHREAD_RWLOCK_INITIALIZER,
};

static pthread_rwlock_t *write_gate(const struct ntfs_bdev *dev)
{
	/* Fibonacci hashing: neighbours in memory get different gates. */
	return &gates[((u32)((uintptr_t)dev >> 4) * 2654435769u) >> (32 - GATE_BITS)];
}

static bool whole_blocks(const struct ntfs_bdev *dev, u64 offset, size_t count)
{
	u32 bs = dev->logical_block_size;

	return !bs || (offset % bs == 0 && count % bs == 0);
}

/* ---- one request to the device: all of it, or an error ----------------- */

static int device_read(struct ntfs_bdev *dev, void *buf, u64 offset, size_t count)
{
	ssize_t n = dev->ops->pread(dev, buf, count, offset);

	if (n < 0)
		return dev->io_err = (int)n;
	if ((size_t)n == count)
		return 0;
	return dev->io_err = -EIO;
}

static int device_write(struct ntfs_bdev *dev, const void *buf, u64 offset, size_t count)
{
	ssize_t n = dev->ops->pwrite(dev, buf, count, offset);

	if (n < 0)
		return dev->io_err = (int)n;
	if ((size_t)n == count)
		return 0;
	return dev->io_err = -EIO;
}

/* ---- the blocks around a request ---------------------------------------- */

struct blocks {
	u8 *data;
	u64 start;
	size_t len;
	size_t skip;		/* where the request starts in @data */
};

static int blocks_around(const struct ntfs_bdev *dev, u64 offset, size_t count,
			 struct blocks *b)
{
	u32 bs = dev->logical_block_size;
	void *data = NULL;

	b->skip = (size_t)(offset % bs);
	b->start = offset - b->skip;
	b->len = b->skip + count;
	if (b->len % bs)
		b->len += bs - b->len % bs;
	/* A disk ends with a whole block. An image file need not. */
	if (b->len > dev->size_bytes - b->start)
		b->len = (size_t)(dev->size_bytes - b->start);
	if (posix_memalign(&data, PAGE_SIZE, b->len) != 0)
		return -ENOMEM;
	b->data = data;
	return 0;
}

/* ---- what the driver calls ----------------------------------------------- */

int ntfs_bdev_read(struct ntfs_bdev *dev, void *buf, u64 offset, size_t count)
{
	struct blocks b;
	int err;

	if (!count)
		return 0;
	if (offset > dev->size_bytes || count > dev->size_bytes - offset)
		return -EIO;
	if (whole_blocks(dev, offset, count))
		return device_read(dev, buf, offset, count);

	err = blocks_around(dev, offset, count, &b);
	if (err)
		return err;
	err = device_read(dev, b.data, b.start, b.len);
	if (!err)
		memcpy(buf, b.data + b.skip, count);
	free(b.data);
	return err;
}

int ntfs_bdev_write(struct ntfs_bdev *dev, const void *buf, u64 offset, size_t count)
{
	pthread_rwlock_t *gate = write_gate(dev);
	struct blocks b;
	int err;

	if (!count)
		return 0;
	if (dev->read_only)
		return -EROFS;
	if (offset > dev->size_bytes || count > dev->size_bytes - offset)
		return -EIO;
	if (whole_blocks(dev, offset, count)) {
		pthread_rwlock_rdlock(gate);
		err = device_write(dev, buf, offset, count);
		pthread_rwlock_unlock(gate);
		return err;
	}

	err = blocks_around(dev, offset, count, &b);
	if (err)
		return err;
	pthread_rwlock_wrlock(gate);
	err = device_read(dev, b.data, b.start, b.len);
	if (!err) {
		memcpy(b.data + b.skip, buf, count);
		err = device_write(dev, b.data, b.start, b.len);
	}
	pthread_rwlock_unlock(gate);
	free(b.data);
	return err;
}

int ntfs_bdev_flush(struct ntfs_bdev *dev)
{
	if (!dev->ops->flush)
		return 0;
	return dev->ops->flush(dev);
}

int ntfs_bdev_discard(struct ntfs_bdev *dev, u64 offset, u64 length)
{
	if (!dev->ops->discard || !dev->discard_granularity)
		return -EOPNOTSUPP;
	if (dev->read_only)
		return -EROFS;
	if (!length)
		return 0;
	if (offset > dev->size_bytes || length > dev->size_bytes - offset)
		return -EINVAL;
	return dev->ops->discard(dev, offset, length);
}
