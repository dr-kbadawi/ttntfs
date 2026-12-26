// SPDX-License-Identifier: GPL-2.0
/*
 * test_faults.c - what the driver does when the device says no.
 *
 * Until this file there was no fault injection anywhere in the project: every
 * test ran against a device that never failed, so every error path in the port
 * was dead code that had never executed. For a filesystem that is the wrong
 * half to leave untested. A read error that is dropped shows the user stale or
 * zeroed data; a write error that is dropped is silent corruption, because the
 * caller committed and the bytes never landed.
 *
 * The mechanism is the ntfs_bdev vtable: we open a real image, keep its ops,
 * and substitute our own that fail on demand (test_mount.c counts flushes the
 * same way). Faults are selected by byte range so a case can name exactly what
 * it is breaking -- the boot sector, the first $MFT record, one file's data --
 * and by sequence number so a fault can start partway through a multi-block
 * transfer rather than only on its first block.
 *
 * Every case ends the same way: unmount, then ntfsck -n on the image, exit 0
 * required. That is the assertion that matters. Reporting -EIO correctly and
 * leaving a torn index behind is still a lost filesystem, and only the checker
 * can tell the two apart. -n is not optional: ntfsck would otherwise repair the
 * damage it is being asked to measure.
 *
 * What this found, all three fixed on 2026-09-14 and now asserted the right way
 * round (docs/UPSTREAM-BUGS.md findings 12-14):
 *
 *   A failed device flush was dropped: ntfs_fsync() and ntfs_volume_sync() both
 *   returned 0 after ntfs_bdev_flush() returned -EIO, so fsync() lied about
 *   durability. Both call sites now keep the return value. See test_flush_fail.
 *
 *   A volume forced read-only by errors reported ro_reason NTFS_RO_NONE, so the
 *   user was told their disk had gone read-only for no stated reason. See
 *   test_write_fail_data.
 *
 *   A read error at mount was reported as -EINVAL, the same errno as a
 *   partition that is not NTFS at all. See test_read_fail_mount, and
 *   test_not_ntfs_is_einval for the direction that must not move.
 *
 * Everything else the port gets right, and the assertions below say so: read
 * errors reach ntfs_read(), write errors reach ntfs_write()/ntfs_fsync()/
 * ntfs_volume_sync(), the volume drops to read-only, and every case here leaves
 * an image ntfsck calls clean.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sys/stat.h>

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

#define CHECK_MSG(cond, ...) do {					\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fprintf(stderr, "\n");					\
	}								\
} while (0)

/* ---- images ---------------------------------------------------------- */

static char img[1024];

static const char *tool(const char *envvar, const char *fallback)
{
	const char *v = getenv(envvar);
	return v && *v ? v : fallback;
}

/* A fresh mkntfs volume of @mb megabytes, with @opts added to mkntfs's
 * arguments (NULL for none). Small on purpose: ENOSPC has to be reachable in
 * under a second, and every case wants its own image. */
static int make_image_opts(const char *tag, unsigned mb, const char *opts)
{
	char cmd[2048];

	snprintf(img, sizeof(img), "/tmp/ttntfs-faults-%d-%s.img", (int)getpid(), tag);
	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1m count=%u >/dev/null 2>&1 && "
		 "'%s' -Q -F %s -L FAULT '%s' >/dev/null 2>&1",
		 img, mb, tool("NTFS_MKNTFS", "tools/.local/sbin/mkntfs"),
		 opts ? opts : "", img);
	if (system(cmd) != 0) {
		fprintf(stderr, "SKIP %s: could not build an image (mkntfs missing?)\n", tag);
		img[0] = 0;
		return -1;
	}
	return 0;
}

static int make_image(const char *tag, unsigned mb)
{
	return make_image_opts(tag, mb, NULL);
}

/*
 * The assertion the whole file exists for. Never without -n: ntfsck would
 * repair the image and we would be measuring the repair, not the driver.
 *
 * Its sensitivity was measured rather than assumed, by damaging a known-good
 * image by hand: a dangling index entry (an MFT record zeroed under a live
 * name) gives exit 4, and a $Bitmap that claims allocated clusters are free
 * gives exit 4. Those are the two shapes a torn metadata write leaves behind,
 * so this check can fail. It is not all-seeing -- a zeroed MFT record with no
 * index entry pointing at it still reports clean -- which is a reason to keep
 * the in-driver assertions above as well, not to drop this one.
 */
static void check_image(const char *tag)
{
	char cmd[2048], out[1024];
	int rc;

	snprintf(out, sizeof(out), "/tmp/ttntfs-faults-%d-fsck.txt", (int)getpid());
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >'%s' 2>&1",
		 tool("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck"), img, out);
	rc = system(cmd);
	checks++;
	if (rc != 0) {
		failures++;
		fprintf(stderr, "FAIL %s: ntfsck -n exited %d -- the fault left the volume corrupt\n",
			tag, rc);
		{
			char line[512];
			FILE *f = fopen(out, "r");
			if (f) {
				while (fgets(line, sizeof(line), f))
					fprintf(stderr, "    | %s", line);
				fclose(f);
			}
		}
	}
	unlink(out);
}

/* Cheap content fingerprint (FNV-1a). A mount that failed must leave the image
 * byte-for-byte as it found it: anything else is a half-mount that wrote. */
static uint64_t image_hash(void)
{
	uint8_t buf[1 << 16];
	uint64_t h = 1469598103934665603ULL;
	ssize_t n;
	int fd = open(img, O_RDONLY);

	if (fd < 0)
		return 0;
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		for (ssize_t i = 0; i < n; i++)
			h = (h ^ buf[i]) * 1099511628211ULL;
	close(fd);
	return h;
}

static void drop_image(void)
{
	if (img[0])
		unlink(img);
	img[0] = 0;
}

/* ---- fault injection ------------------------------------------------- */

enum { FAULT_NONE = 0, FAULT_READ, FAULT_WRITE, FAULT_FLUSH };

static struct fault {
	int mode;
	uint64_t lo, hi;	/* byte range that arms the fault; hi = 0 means "to the end" */
	int content;		/* writes only: arm only for a transfer whose first 16
				 * bytes are all this byte (-1 = any transfer) */
	int skip;		/* let this many matching transfers through first */
	int times;		/* then fail this many (-1 = every one after that) */
	int err;		/* what the device reports */
	bool partial;		/* do the first half of the transfer for real, then fail */
	/* observed */
	int matched, fired;
	uint64_t fired_off;	/* device offset of the first transfer failed */
	int reads, writes, flushes;
} fi = { .content = -1, .err = -EIO, .times = -1 };	/* as fault_clear() leaves it */

static const struct ntfs_bdev_ops *real_ops;
static struct ntfs_bdev_ops fault_ops;

static void fault_clear(void)
{
	memset(&fi, 0, sizeof(fi));
	fi.content = -1;
	fi.err = -EIO;
	fi.times = -1;
}

static bool content_matches(const void *b, size_t count)
{
	const uint8_t *p = b;

	if (fi.content < 0)
		return true;
	if (count < 16)
		return false;
	for (int i = 0; i < 16; i++)
		if (p[i] != (uint8_t)fi.content)
			return false;
	return true;
}

static bool in_range(uint64_t off, size_t count)
{
	uint64_t hi = fi.hi ? fi.hi : UINT64_MAX;
	return off < hi && off + count > fi.lo;
}

static bool should_fail(int mode, uint64_t off, size_t count)
{
	if (fi.mode != mode || !in_range(off, count))
		return false;
	if (fi.matched++ < fi.skip)
		return false;
	if (fi.times >= 0 && fi.fired >= fi.times)
		return false;
	if (!fi.fired++)
		fi.fired_off = off;
	return true;
}

static ssize_t f_pread(struct ntfs_bdev *d, void *b, size_t c, u64 o)
{
	fi.reads++;
	if (should_fail(FAULT_READ, o, c)) {
		/* A real disk that dies partway through a transfer has already
		 * delivered the leading blocks. Reproduce that, so a caller that
		 * looks at the buffer instead of the return value is caught. */
		if (fi.partial) {
			size_t half = (c / 2) & ~(size_t)511;
			if (half)
				real_ops->pread(d, b, half, o);
		}
		return fi.err;
	}
	return real_ops->pread(d, b, c, o);
}

static ssize_t f_pwrite(struct ntfs_bdev *d, const void *b, size_t c, u64 o)
{
	fi.writes++;
	if (content_matches(b, c) && should_fail(FAULT_WRITE, o, c)) {
		if (fi.partial) {
			size_t half = (c / 2) & ~(size_t)511;
			if (half)
				real_ops->pwrite(d, b, half, o);
		}
		return fi.err;
	}
	return real_ops->pwrite(d, b, c, o);
}

/* A flush waits for the real disk under /tmp. A case that syncs dozens of times,
 * and does not look at flushes, can do without. */
static bool skip_flushes;

static int f_flush(struct ntfs_bdev *d)
{
	fi.flushes++;
	if (should_fail(FAULT_FLUSH, 0, 1))
		return fi.err;
	return skip_flushes ? 0 : real_ops->flush(d);
}

static void f_close(struct ntfs_bdev *d) { real_ops->close(d); }

static int f_discard(struct ntfs_bdev *d, u64 o, u64 l)
{
	return real_ops->discard ? real_ops->discard(d, o, l) : -EOPNOTSUPP;
}

/* Open the image and splice our ops in front of the real ones. */
static struct ntfs_bdev *fault_open(bool read_only)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(img, read_only);

	if (!dev)
		return NULL;
	real_ops = dev->ops;
	fault_ops = *real_ops;
	fault_ops.pread = f_pread;
	fault_ops.pwrite = f_pwrite;
	fault_ops.flush = f_flush;
	fault_ops.close = f_close;
	fault_ops.discard = real_ops->discard ? f_discard : NULL;
	dev->ops = &fault_ops;
	return dev;
}

/* ---- boot sector geometry, so a case can name what it breaks --------- */

struct geom {
	uint32_t sector_size, cluster_size, mft_record_size;
	uint64_t mft_off, mftmirr_off;
};

static uint64_t le64_at(const uint8_t *p) {
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
	return v;
}
static uint32_t le32_at(const uint8_t *p) {
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint16_t le16_at(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static int read_geom(struct geom *g)
{
	uint8_t bs[512];
	int fd = open(img, O_RDONLY);
	int8_t cpr;

	if (fd < 0)
		return -1;
	if (pread(fd, bs, sizeof(bs), 0) != (ssize_t)sizeof(bs)) { close(fd); return -1; }
	close(fd);
	g->sector_size = (uint32_t)bs[0x0b] | ((uint32_t)bs[0x0c] << 8);
	g->cluster_size = g->sector_size * bs[0x0d];
	cpr = (int8_t)bs[0x40];
	g->mft_record_size = cpr > 0 ? (uint32_t)cpr * g->cluster_size : 1u << (uint32_t)(-cpr);
	g->mft_off = le64_at(bs + 0x30) * g->cluster_size;
	g->mftmirr_off = le64_at(bs + 0x38) * g->cluster_size;
	return 0;
}

/* ---- finding a file's data on the raw image -------------------------- */

/*
 * Fault injection by byte range is only as good as our knowledge of where the
 * bytes are. Rather than parse run lists, write a unique marker into the file,
 * sync, and scan the image for it. That gives the exact device offset of the
 * file's first data cluster, which is what "fail this file's data" needs.
 */
static uint64_t find_pattern(const uint8_t *pat, size_t patlen)
{
	uint8_t buf[1 << 16];
	uint64_t off = 0;
	ssize_t n;
	int fd = open(img, O_RDONLY);

	if (fd < 0)
		return UINT64_MAX;
	while ((n = pread(fd, buf, sizeof(buf), (off_t)off)) > (ssize_t)patlen) {
		for (ssize_t i = 0; i + (ssize_t)patlen <= n; i++) {
			if (!memcmp(buf + i, pat, patlen)) {
				close(fd);
				return off + (uint64_t)i;
			}
		}
		off += (uint64_t)n - patlen;
	}
	close(fd);
	return UINT64_MAX;
}

/* ---- mount helpers --------------------------------------------------- */

static const struct ntfs_mount_options RW_OPTS = {
	.flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022
};

static int mount_rw(struct ntfs_bdev **dev_out, ntfs_volume_t **vol_out)
{
	struct ntfs_bdev *dev = fault_open(false);
	int err;

	if (!dev)
		return -ENOENT;
	err = ntfs_mount(dev, &RW_OPTS, vol_out);
	if (err) {
		ntfs_bdev_close(dev);
		return err;
	}
	*dev_out = dev;
	return 0;
}

/*
 * As mount_rw(), but a volume marked dirty mounts read-only instead of
 * failing. For checks that only read, after an error took the volume
 * read-only: its unmount then leaves it marked dirty, so that Windows runs
 * chkdsk (finding 33).
 */
static int mount_rw_or_ro(struct ntfs_bdev **dev_out, ntfs_volume_t **vol_out)
{
	static const struct ntfs_mount_options opts = {
		.flags = NTFS_MOUNT_RDONLY_FALLBACK, .uid = 0, .gid = 0,
		.fmask = 022, .dmask = 022
	};
	struct ntfs_bdev *dev = fault_open(false);
	int err;

	if (!dev)
		return -ENOENT;
	err = ntfs_mount(dev, &opts, vol_out);
	if (err) {
		ntfs_bdev_close(dev);
		return err;
	}
	*dev_out = dev;
	return 0;
}

/* Create @name and fill it with @len bytes of @fill, through a clean mount. */
static int seed_file(const char *name, size_t len, uint8_t fill, const uint8_t *marker,
		     size_t markerlen)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t *buf;
	int err;

	fault_clear();
	err = mount_rw(&dev, &vol);
	if (err)
		return err;
	if ((err = ntfs_volume_root(vol, &root)) != 0) goto out_umount;
	if ((err = ntfs_create(root, name, 0100644, &f)) != 0) goto out_root;

	buf = malloc(len);
	if (!buf) { err = -ENOMEM; goto out_file; }
	memset(buf, fill, len);
	if (marker && markerlen <= len)
		memcpy(buf, marker, markerlen);
	err = ntfs_write(f, buf, len, 0) == (ssize_t)len ? 0 : -EIO;
	free(buf);
	if (!err)
		err = ntfs_fsync(f, false);
out_file:
	ntfs_inode_put(f);
out_root:
	ntfs_inode_put(root);
out_umount:
	if (ntfs_volume_sync(vol) != 0 && !err)
		err = -EIO;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* ====================================================================== */
/* 0. the harness itself: with injection off, nothing changes             */
/* ====================================================================== */

/*
 * A fault injector that quietly broke the device would make every case below
 * "pass" for the wrong reason. This runs the same mount/write/read/sync path
 * with the wrapper installed and the fault disarmed, and requires it to be
 * indistinguishable from the real device -- including a clean ntfsck.
 */
static void test_injector_is_transparent(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t wbuf[65536], rbuf[65536];
	int err;

	if (make_image("transparent", 8) != 0)
		return;
	fault_clear();
	CHECK(mount_rw(&dev, &vol) == 0);
	if (!vol) { drop_image(); return; }

	CHECK(ntfs_volume_root(vol, &root) == 0);
	memset(wbuf, 0x5a, sizeof(wbuf));
	err = ntfs_create(root, "clean.bin", 0100644, &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_write(f, wbuf, sizeof(wbuf), 0) == (ssize_t)sizeof(wbuf));
		CHECK(ntfs_fsync(f, false) == 0);
		memset(rbuf, 0, sizeof(rbuf));
		CHECK(ntfs_read(f, rbuf, sizeof(rbuf), 0) == (ssize_t)sizeof(rbuf));
		CHECK(memcmp(wbuf, rbuf, sizeof(rbuf)) == 0);
		ntfs_inode_put(f);
	}
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);

	/* the wrapper really was in the path, it just never fired */
	CHECK_MSG(fi.reads > 0 && fi.writes > 0,
		  "wrapper saw %d reads / %d writes, so it was not in the I/O path at all",
		  fi.reads, fi.writes);
	CHECK(fi.fired == 0);
	check_image("transparent");
	drop_image();
	printf("test_injector_is_transparent\n");
}

/* ====================================================================== */
/* 1. read failures during mount                                          */
/* ====================================================================== */

/*
 * Mount reads the boot sector, then $MFT, then $MFTMirr, then the root index.
 * Break each in turn. The requirement is the same for all four: ntfs_mount()
 * returns a negative errno, hands back no volume, and does not half-mount. A
 * half-mount is the dangerous outcome, because the caller then writes through
 * a volume whose metadata was never loaded.
 */
static void test_read_fail_mount(void)
{
	static const struct { const char *what; int which; int expect_err; } cases[] = {
		{ "boot sector", 0, -EIO },
		{ "$MFT",        1, -EIO },
		{ "root index",  3, -EIO },
		/* $MFTMirr is the one that gets it right-ish: the mirror check
		 * fails, the volume refuses read-write and, with no fallback
		 * requested, the mount is refused with -EROFS. */
		{ "$MFTMirr",    2, -EROFS },
	};
	struct geom g;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct ntfs_bdev *dev;
		ntfs_volume_t *vol = NULL;
		uint64_t before;
		int err;

		if (make_image("mountread", 8) != 0)
			return;
		if (read_geom(&g) != 0) {
			fprintf(stderr, "SKIP read_fail_mount: unreadable boot sector\n");
			drop_image();
			return;
		}

		fault_clear();
		fi.mode = FAULT_READ;
		switch (cases[i].which) {
		case 0:	/* the boot sector is the very first thing read */
			fi.lo = 0; fi.hi = 512;
			break;
		case 1:	/* $MFT record 0, which describes the MFT itself */
			fi.lo = g.mft_off; fi.hi = g.mft_off + g.mft_record_size;
			break;
		case 2:	/* the mirror, checked against the primary at mount */
			fi.lo = g.mftmirr_off; fi.hi = g.mftmirr_off + 4 * g.mft_record_size;
			break;
		case 3:	/* the root directory's MFT record (inode 5) and its index */
			fi.lo = g.mft_off + 5 * g.mft_record_size;
			fi.hi = g.mft_off + 6 * g.mft_record_size;
			break;
		}

		before = image_hash();
		dev = fault_open(false);
		CHECK(dev != NULL);
		if (!dev) { drop_image(); return; }
		err = ntfs_mount(dev, &RW_OPTS, &vol);

		CHECK_MSG(fi.fired > 0, "%s: the fault never fired, so this case tested nothing",
			  cases[i].what);
		CHECK_MSG(err < 0, "%s: mount returned %d with the read failing -- a half-mount",
			  cases[i].what, err);
		CHECK_MSG(err >= 0 || vol == NULL,
			  "%s: mount failed with %d but still handed back a volume", cases[i].what, err);
		printf("  read_fail_mount[%s]: ntfs_mount -> %d (%s)\n", cases[i].what, err,
		       err < 0 ? strerror(-err) : "success");
		/*
		 * The errno has to separate "the device refused to read" from
		 * "this is not an NTFS volume". They were the same -EINVAL until
		 * finding 14 was fixed on 2026-09-14, so a user whose disk was
		 * failing was told their partition is not NTFS, which is the
		 * sentence that makes people reformat. The other direction
		 * matters just as much and is pinned by test_not_ntfs() below:
		 * Disk Arbitration reads -EINVAL as "not mine, try another
		 * driver", so claiming -EIO over a FAT partition would take the
		 * disk away from the driver that can read it.
		 */
		CHECK_MSG(err == cases[i].expect_err,
			  "%s: mount reported %d (%s), this test expected %d (%s)",
			  cases[i].what, err, err < 0 ? strerror(-err) : "success",
			  cases[i].expect_err, strerror(-cases[i].expect_err));
		if (err == 0 && vol)
			ntfs_unmount(vol);
		ntfs_bdev_close(dev);

		/*
		 * A mount that could not read its own metadata must not have
		 * written any. Writing while holding a half-loaded picture of
		 * the volume is how a transient cable fault turns into a
		 * permanently broken filesystem.
		 */
		CHECK_MSG(image_hash() == before,
			  "%s: the failed mount modified the image", cases[i].what);

		/* A failed mount must not have written anything. */
		check_image(cases[i].what);
		drop_image();
	}
	printf("test_read_fail_mount\n");
}

/*
 * The other half of finding 14, and the more dangerous direction to get wrong.
 * -EINVAL from ntfs_mount() is what Disk Arbitration reads as "this volume is
 * not mine", which is how a FAT or APFS partition gets handed to the driver
 * that can actually read it. If the -EIO work above had widened to cover a
 * volume that simply is not NTFS, this driver would start claiming disks it
 * cannot mount and they would stop appearing in Finder at all.
 *
 * Both cases here run over a device that never fails a read, so the only
 * honest answer is "not NTFS".
 */
static void test_not_ntfs_is_einval(void)
{
	static const char *const what[] = { "all zeroes", "a FAT boot sector" };
	char cmd[2048];

	for (int i = 0; i < 2; i++) {
		struct ntfs_bdev *dev;
		ntfs_volume_t *vol = NULL;
		int err;

		snprintf(img, sizeof(img), "/tmp/ttntfs-faults-%d-notntfs.img", (int)getpid());
		snprintf(cmd, sizeof(cmd),
			 "dd if=/dev/zero of='%s' bs=1m count=8 >/dev/null 2>&1", img);
		if (system(cmd) != 0) {
			fprintf(stderr, "SKIP not_ntfs: could not build an image\n");
			img[0] = 0;
			return;
		}
		if (i == 1) {
			/* A plausible non-NTFS boot sector: the jump, an OEM id
			 * that is not "NTFS    ", and the 0xaa55 marker. This is
			 * what the partition types we must not claim look like. */
			uint8_t bs[512];
			int fd = open(img, O_WRONLY);

			memset(bs, 0, sizeof(bs));
			bs[0] = 0xeb; bs[1] = 0x58; bs[2] = 0x90;
			memcpy(bs + 3, "MSDOS5.0", 8);
			bs[510] = 0x55; bs[511] = 0xaa;
			CHECK(fd >= 0 && pwrite(fd, bs, sizeof(bs), 0) == (ssize_t)sizeof(bs));
			if (fd >= 0)
				close(fd);
		}

		fault_clear();		/* no fault: every read succeeds */
		dev = fault_open(false);
		CHECK(dev != NULL);
		if (!dev) { drop_image(); return; }
		err = ntfs_mount(dev, &RW_OPTS, &vol);
		printf("  not_ntfs[%s]: ntfs_mount -> %d (%s)\n", what[i], err,
		       err < 0 ? strerror(-err) : "success");
		CHECK_MSG(err == -EINVAL,
			  "%s: ntfs_mount reported %d (%s), expected -EINVAL -- Disk "
			  "Arbitration needs that to hand the disk to another driver",
			  what[i], err, err < 0 ? strerror(-err) : "success");
		CHECK(fi.fired == 0);
		if (err == 0 && vol)
			ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		drop_image();
	}
	printf("test_not_ntfs_is_einval\n");
}

/* ====================================================================== */
/* 2. read failure after mount, during a file read                        */
/* ====================================================================== */

static const uint8_t MARK[16] = {
	'T','T','N','T','F','S','-','F','A','U','L','T','-','M','R','K'
};

/*
 * The error has to reach the caller of ntfs_read(). If it does not, the
 * application is handed whatever was in the buffer -- zeroes, or the previous
 * tenant of a page -- and told it is file content.
 */
static void test_read_fail_file_data(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t rbuf[65536];
	uint64_t data_off;
	ssize_t n;
	int err;

	if (make_image("readdata", 8) != 0)
		return;
	if (seed_file("data.bin", 256 * 1024, 0xa5, MARK, sizeof(MARK)) != 0) {
		fprintf(stderr, "SKIP read_fail_file_data: could not seed\n");
		drop_image();
		return;
	}
	data_off = find_pattern(MARK, sizeof(MARK));
	CHECK_MSG(data_off != UINT64_MAX, "could not locate the file's data on the image");
	if (data_off == UINT64_MAX) { drop_image(); return; }

	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "data.bin", &f) == 0);

	/* Arm only after the mount is up, so this is unambiguously a data read. */
	fi.mode = FAULT_READ;
	fi.lo = data_off;
	fi.hi = data_off + 128 * 1024;
	memset(rbuf, 0xff, sizeof(rbuf));
	n = ntfs_read(f, rbuf, sizeof(rbuf), 0);

	CHECK_MSG(fi.fired > 0, "the data read never reached the device (cached?), case is vacuous");
	CHECK_MSG(n < 0, "ntfs_read returned %zd for data the device refused to deliver", n);
	if (n < 0)
		printf("  read_fail_file_data: ntfs_read -> %zd (%s)\n", n, strerror((int)-n));

	fault_clear();
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("read_fail_file_data");
	drop_image();
	printf("test_read_fail_file_data\n");
}

/*
 * A read failure during a directory lookup must not come back as -ENOENT.
 * This is the quietest of all the failure modes and the most destructive: a
 * backup or sync tool that asks "does this file still exist?" and is told no
 * because the index block could not be read will go on to delete the copy it
 * has. The errno has to say "I could not tell", not "it is gone".
 */
static void test_read_fail_lookup(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	char name[64];
	int err, i;

	if (make_image("lookup", 8) != 0)
		return;

	/* Enough entries that the directory index no longer fits in the MFT
	 * record and lookups have to read an INDX block from the device. */
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	for (i = 0; i < 128; i++) {
		snprintf(name, sizeof(name), "entry-%03d-padding-for-a-longer-name.txt", i);
		if (ntfs_create(root, name, 0100644, &f) == 0)
			ntfs_inode_put(f);
	}
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	/* Fresh mount so nothing is cached, then refuse every read. */
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);

	fi.mode = FAULT_READ;
	snprintf(name, sizeof(name), "entry-%03d-padding-for-a-longer-name.txt", 120);
	f = NULL;
	err = ntfs_lookup(root, name, &f);
	CHECK_MSG(fi.fired > 0, "the lookup read nothing from the device, case is vacuous");
	printf("  read_fail_lookup: ntfs_lookup -> %d (%s)\n", err,
	       err ? strerror(-err) : "found");
	CHECK_MSG(err != -ENOENT,
		  "a lookup that could not read the index reported -ENOENT: the caller is "
		  "told the file was deleted when the disk merely failed");
	CHECK_MSG(err < 0, "ntfs_lookup returned %d with every device read refused", err);
	if (!err && f)
		ntfs_inode_put(f);

	fault_clear();
	ntfs_inode_put(root);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("read_fail_lookup");
	drop_image();
	printf("test_read_fail_lookup\n");
}

/*
 * Two shapes of "the failure does not start on the first block".
 *
 * A large aligned read goes straight from the run list to the device as one
 * transfer (docs/PORTING.md section 3 rule 3), so the only way to break it
 * partway is to have the device deliver its leading blocks and then die -- what
 * a medium error actually looks like. That is case (a), and it is the one that
 * catches a caller trusting the buffer instead of the return value, because the
 * first 64 KB of the buffer is real file data.
 *
 * An unaligned read goes through the page cache instead, one 4 KB transfer per
 * page, so case (b) can let the first blocks through and fail a later one.
 */
static void test_read_fail_midtransfer(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t rbuf[131072];
	uint64_t data_off;
	ssize_t n;
	int err;

	if (make_image("readmid", 8) != 0)
		return;
	if (seed_file("data.bin", 512 * 1024, 0xa5, MARK, sizeof(MARK)) != 0) {
		fprintf(stderr, "SKIP read_fail_midtransfer: could not seed\n");
		drop_image();
		return;
	}
	data_off = find_pattern(MARK, sizeof(MARK));
	CHECK_MSG(data_off != UINT64_MAX, "could not locate the file's data on the image");
	if (data_off == UINT64_MAX) { drop_image(); return; }

	/* (a) one 128 KB transfer that delivers half and then fails */
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "data.bin", &f) == 0);

	fi.mode = FAULT_READ;
	fi.lo = data_off;
	fi.hi = data_off + 512 * 1024;
	fi.partial = true;
	memset(rbuf, 0, sizeof(rbuf));
	n = ntfs_read(f, rbuf, sizeof(rbuf), 0);
	CHECK_MSG(fi.fired > 0, "the torn read never reached the device, case is vacuous");
	CHECK_MSG(n < 0, "ntfs_read returned %zd for a transfer that died halfway -- "
		  "the caller gets half real data and half stale buffer, flagged as success", n);
	printf("  read_fail_midtransfer(torn transfer): ntfs_read -> %zd (%s)\n",
	       n, n < 0 ? strerror((int)-n) : "success");

	ntfs_inode_put(f);
	ntfs_inode_put(root);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	/* (b) a later 4 KB block of a paged transfer, with the earlier ones good */
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "data.bin", &f) == 0);

	fi.mode = FAULT_READ;
	fi.lo = data_off;
	fi.hi = data_off + 512 * 1024;
	/* The unaligned read is split into a handful of device transfers; let the
	 * first one land and break the next, so the failure is demonstrably not
	 * on the first block of the request. */
	fi.skip = 1;
	fi.times = 1;
	memset(rbuf, 0, sizeof(rbuf));
	/* offset 1024 is unaligned, which keeps this on the page-cache path */
	n = ntfs_read(f, rbuf, 96 * 1024, 1024);
	CHECK_MSG(fi.matched > fi.skip,
		  "only %d transfers hit the data range, cannot fail a later one", fi.matched);
	CHECK_MSG(fi.fired == 1, "the later-block fault fired %d times, expected 1", fi.fired);
	CHECK_MSG(n < 0, "ntfs_read returned %zd although a block in the middle was refused", n);
	printf("  read_fail_midtransfer(later block): ntfs_read -> %zd (%s)\n",
	       n, n < 0 ? strerror((int)-n) : "success");

	fault_clear();
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("read_fail_midtransfer");
	drop_image();
	printf("test_read_fail_midtransfer\n");
}

/*
 * Fail once, then let the device recover. Nothing may be lost: the same read
 * repeated has to produce the bytes that were written. A driver that caches a
 * failed page as if it were valid fails here and nowhere else.
 */
static void test_transient_read(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t rbuf[65536];
	uint64_t data_off;
	ssize_t n;
	size_t i, bad = 0;
	int err;

	if (make_image("transient", 8) != 0)
		return;
	if (seed_file("data.bin", 256 * 1024, 0xa5, MARK, sizeof(MARK)) != 0) {
		drop_image();
		return;
	}
	data_off = find_pattern(MARK, sizeof(MARK));
	if (data_off == UINT64_MAX) { drop_image(); return; }

	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "data.bin", &f) == 0);

	fi.mode = FAULT_READ;
	fi.lo = data_off;
	fi.hi = data_off + 128 * 1024;
	fi.times = 1;		/* exactly one failure, then the device is well again */
	n = ntfs_read(f, rbuf, sizeof(rbuf), 0);
	CHECK_MSG(fi.fired == 1, "the transient fault fired %d times, expected 1", fi.fired);
	CHECK_MSG(n < 0, "the first read returned %zd, so the transient fault was not observed", n);

	/* and now the recovery: same bytes, no fault left to fire */
	fi.mode = FAULT_NONE;
	memset(rbuf, 0, sizeof(rbuf));
	n = ntfs_read(f, rbuf, sizeof(rbuf), 0);
	CHECK_MSG(n == (ssize_t)sizeof(rbuf), "the retry after a transient error returned %zd", n);
	if (n == (ssize_t)sizeof(rbuf)) {
		CHECK(memcmp(rbuf, MARK, sizeof(MARK)) == 0);
		for (i = sizeof(MARK); i < sizeof(rbuf); i++)
			if (rbuf[i] != 0xa5) { bad++; break; }
		CHECK_MSG(bad == 0, "the retry returned data that is not what was written "
			  "-- a failed read was cached as valid");
	}

	ntfs_inode_put(f);
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("transient_read");
	drop_image();
	printf("test_transient_read\n");
}

/* ====================================================================== */
/* 3. write failures                                                      */
/* ====================================================================== */

/*
 * Every write to the device fails from the moment the file is created. At least
 * one of ntfs_write(), ntfs_fsync() and ntfs_volume_sync() has to say so; if
 * all three return success the caller has been told its data is on the disk
 * when not one byte of it is, which is the definition of silent corruption.
 */
static void test_write_fail_data(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	struct ntfs_volume_info info;
	uint8_t wbuf[131072];
	ssize_t wn;
	int err, fs_err = 0, sync_err = 0;

	if (make_image("writefail", 8) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	err = ntfs_create(root, "wfail.bin", 0100644, &f);
	CHECK(err == 0);
	if (err) goto out;

	memset(wbuf, 0x3c, sizeof(wbuf));
	fi.mode = FAULT_WRITE;		/* the whole device, every write */
	wn = ntfs_write(f, wbuf, sizeof(wbuf), 0);
	fs_err = ntfs_fsync(f, false);
	sync_err = ntfs_volume_sync(vol);

	CHECK_MSG(fi.fired > 0, "no write reached the device at all, case is vacuous");
	printf("  write_fail_data: ntfs_write=%zd ntfs_fsync=%d ntfs_volume_sync=%d "
	       "(%d device writes refused)\n", wn, fs_err, sync_err, fi.fired);

	/* The error must reach the caller by one of these. It does: the MFT
	 * record write fails first, which fails the write and takes the volume
	 * read-only. */
	CHECK_MSG(wn < 0 || fs_err != 0,
		  "ntfs_write returned %zd and ntfs_fsync returned %d for data no byte of "
		  "which reached the device -- the caller committed to lost data",
		  wn, fs_err);

	/*
	 * ntfs_volume_sync() returning 0 here is not a third opinion: fsync
	 * already reported this error and an error is reported once. What must
	 * still be true is that the volume no longer claims to be writable, so a
	 * caller that ignored the errno cannot keep writing into the void.
	 */
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	printf("  write_fail_data: volume now read_only=%d ro_reason=%d\n",
	       (int)info.read_only, info.ro_reason);
	CHECK_MSG(info.read_only,
		  "the volume is still writable after every metadata write was refused");
	/*
	 * And it must say why. The consequence of not saying is not corruption
	 * but a user who is told their disk is read-only and given no reason,
	 * when the true reason is that the hardware is failing writes and they
	 * should copy their data off now. NTFS_RO_ERRORS exists in ntfscore.h for
	 * exactly this case -- "errors detected while mounted; switched to ro"
	 * -- and until finding 13 was fixed on 2026-09-14 nothing set it: the
	 * reason ladder in super_glue.c ran once at mount, before anything could
	 * fail.
	 */
	CHECK_MSG(info.ro_reason == NTFS_RO_ERRORS,
		  "ro_reason is %d after errors forced the volume read-only, "
		  "expected NTFS_RO_ERRORS (%d)", info.ro_reason, NTFS_RO_ERRORS);

	ntfs_inode_put(f);
out:
	ntfs_inode_put(root);
	fault_clear();		/* let the unmount land, so ntfsck judges the fault, not the teardown */
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	/* The important half: whatever it reported, the volume must be sane. */
	check_image("write_fail_data");
	drop_image();
	printf("test_write_fail_data\n");
}

/*
 * The same fault aimed at metadata writeback rather than file data: create
 * several directory entries, then fail every device write and sync. If
 * ntfs_volume_sync() returns 0 here, an unmount reports success while the MFT
 * and the index on disk disagree with what the caller was told exists.
 */
static void test_write_fail_sync(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	char name[64];
	int err, sync_err, i;

	if (make_image("syncfail", 8) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);

	for (i = 0; i < 8; i++) {
		snprintf(name, sizeof(name), "meta%02d.txt", i);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK(err == 0);
		if (!err) {
			CHECK(ntfs_write(f, "x", 1, 0) == 1);
			ntfs_inode_put(f);
		}
	}

	fi.mode = FAULT_WRITE;
	sync_err = ntfs_volume_sync(vol);
	CHECK_MSG(fi.fired > 0, "ntfs_volume_sync issued no device write, case is vacuous");
	printf("  write_fail_sync: ntfs_volume_sync=%d (%d device writes refused)\n",
	       sync_err, fi.fired);

	/* An unmount that calls sync and believes the 0 it gets back writes the
	 * volume off as clean while the MFT on disk disagrees with what the
	 * caller was told exists. */
	CHECK_MSG(sync_err < 0,
		  "ntfs_volume_sync returned %d with %d metadata writes refused",
		  sync_err, fi.fired);

	ntfs_inode_put(root);
	fault_clear();
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("write_fail_sync");
	drop_image();
	printf("test_write_fail_sync\n");
}

/*
 * A write that dies partway through a multi-block transfer: the first half of
 * the blocks land, the rest do not. This is what tears a metadata structure in
 * half, so the ntfsck afterwards carries the weight here.
 */
static void test_write_fail_midtransfer(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t wbuf[262144];
	ssize_t wn;
	int err, sync_err;

	if (make_image("writemid", 8) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	err = ntfs_create(root, "torn.bin", 0100644, &f);
	CHECK(err == 0);
	if (err) goto out;

	memset(wbuf, 0x77, sizeof(wbuf));
	fi.mode = FAULT_WRITE;
	fi.skip = 3;		/* three transfers land intact */
	fi.times = 1;		/* the fourth tears in half */
	fi.partial = true;
	wn = ntfs_write(f, wbuf, sizeof(wbuf), 0);
	sync_err = ntfs_volume_sync(vol);
	CHECK_MSG(fi.fired == 1, "the torn write fired %d times, expected 1", fi.fired);
	printf("  write_fail_midtransfer: ntfs_write=%zd sync=%d\n", wn, sync_err);
	/* ntfs_write() is buffered and may well return the full count; the sync
	 * is where the caller finds out, and it has to say so. */
	CHECK_MSG(sync_err < 0,
		  "ntfs_write returned %zd and ntfs_volume_sync returned %d for a write "
		  "that landed half on the disk", wn, sync_err);

	ntfs_inode_put(f);
out:
	ntfs_inode_put(root);
	fault_clear();
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("write_fail_midtransfer");
	drop_image();
	printf("test_write_fail_midtransfer\n");
}

/*
 * Fill the free clusters with @fill through one file, then delete it: what a
 * disk that has been used holds where nothing is allocated.
 */
static int stain_free_space(ntfs_volume_t *vol, ntfs_inode_t *root, uint8_t fill,
			    size_t cs)
{
	enum { CHUNK = 65536 };
	uint8_t *buf = malloc(CHUNK);
	ntfs_inode_t *s;
	size_t chunk = CHUNK;
	uint64_t off = 0;
	int err;

	if (!buf)
		return -ENOMEM;
	memset(buf, fill, CHUNK);
	err = ntfs_create(root, "stain.bin", 0100644, &s);
	if (err) {
		free(buf);
		return err;
	}
	for (;;) {
		ssize_t w = ntfs_write(s, buf, chunk, off);

		if (w == (ssize_t)chunk) {
			off += chunk;
			continue;
		}
		if (w != -ENOSPC) {
			err = w < 0 ? (int)w : -EIO;
			break;
		}
		if (chunk <= cs)
			break;
		chunk = cs;
	}
	free(buf);
	/* On the disk before the name goes: a deleted file's dirty pages are
	 * dropped, not written. */
	if (!err)
		err = ntfs_fsync(s, false);
	ntfs_inode_put(s);
	if (!err)
		err = ntfs_unlink(root, "stain.bin");
	if (!err)
		err = ntfs_volume_sync(vol);
	return err;
}

static uint8_t *read_whole_image(size_t *len)
{
	struct stat st;
	uint8_t *p = NULL;
	int fd = open(img, O_RDONLY);

	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) == 0 && st.st_size > 0)
		p = malloc((size_t)st.st_size);
	if (p && pread(fd, p, (size_t)st.st_size, 0) != (ssize_t)st.st_size) {
		free(p);
		p = NULL;
	}
	close(fd);
	if (p)
		*len = (size_t)st.st_size;
	return p;
}

/*
 * A write into a hole whose data the device refuses after the hole's clusters
 * are mapped: finding 29 in docs/UPSTREAM-BUGS.md. alloc_range() maps every
 * hole a write covers before anything is written, and when a data write then
 * failed, do_write() undid only the sizes. The clusters stayed in the file,
 * inside initialized_size, holding what the disk had there: after a remount,
 * a deleted file's data where the file had a hole, and ntfsck clean.
 * release_holes() gives them back now. test_geometry's
 * test_failed_hole_write() reaches the same path through -ENOSPC. This is the
 * other way in, and on an idle volume the only one for a named stream:
 * ntfs_setxattr() writes a whole value into an emptied stream, one hole that
 * the allocator fills entirely or refuses up front. For the stream,
 * do_write()'s truncate back to the empty size frees the clusters anyway; the
 * case is there to run release_holes() on an attribute inode, which
 * ntfs_non_resident_attr_punch_hole() refuses, and to see the volume clean
 * after it.
 *
 * A second file takes a write that starts inside its hole and runs past its
 * end, so that the release comes before do_write()'s truncate back to the old
 * size, and gives back part of a hole next to a part that stays one.
 *
 * The holes are read on the same mount too, before the remount: the page
 * cache must not show what the failed writes left there either. And where a
 * page holds more than one cluster (@mkopts makes them 512 bytes), the first
 * file's page 0 also holds W1, an earlier write's dirty bytes in a cluster
 * that stays. W1 is 'W' as well, so the device refuses it while the fault is
 * armed, as a device that refuses writes for a while would: the release must
 * not write that page back and drop it, or W1 is gone and a later fsync says
 * nothing. W1 has to reach the disk, or fsync has to say it did not.
 *
 * The free clusters hold 'D' first. The fault fails only transfers that begin
 * with the 'W' the case writes, so the zeroing and every metadata write land.
 */
#define HOLE_XATTR "fail.into.hole"

/*
 * Bytes of [from, to) of @f that are not zero, -1 if a read fails. No read
 * spans a whole page: do_read() writes back and drops a whole page before it
 * reads the device directly, so only reads within a page show what the page
 * cache holds.
 */
static long long cached_nonzero(ntfs_inode_t *f, uint8_t *rb, uint64_t from, uint64_t to)
{
	const uint64_t pg = 1u << NTFS_PAGE_SHIFT;
	long long n = 0;

	for (uint64_t at = from, stop; at < to; at = stop) {
		stop = (at / pg + 1) * pg;
		if (stop > to)
			stop = to;
		if (stop - at == pg)
			stop = at + 1;
		if (ntfs_read(f, rb, stop - at, at) != (ssize_t)(stop - at))
			return -1;
		for (uint64_t b = 0; b < stop - at; b++)
			n += rb[b] != 0;
	}
	return n;
}

static void test_write_fail_into_hole(const char *tag, const char *mkopts)
{
	enum { WLEN = 32768 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	struct ntfs_volume_info info;
	struct ntfs_attr a = { 0 };
	uint8_t *buf = NULL, *pre = NULL, *rb = NULL;
	uint64_t cs, hole_end, free_before = 0, alloc_before = 0, ext_before = 0;
	uint64_t off = 0, r;
	size_t pre_len = 0, rlen, len = 0;
	long long nz;
	ssize_t wn;
	int err, xerr, w1_sync = 0;
	bool small;

	if (make_image_opts(tag, 8, mkopts) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	cs = info.cluster_size;
	small = cs < (1u << NTFS_PAGE_SHIFT);
	/* The hole is [1, hole_end), at least 64 KiB, so that the write below
	 * has whole pages in its middle, which go to the device directly. */
	hole_end = 1 + (65536 / cs > 8 ? 65536 / cs : 8);
	rlen = (size_t)(hole_end + 1) * cs;
	buf = malloc(WLEN + 3 * cs);
	rb = malloc(rlen);
	if (!buf || !rb) {
		CHECK_MSG(0, "%s: out of memory", tag);
		ntfs_inode_put(root);
		goto out_umount;
	}
	memset(buf, 'F', cs);
	err = ntfs_create(root, "sparse.bin", 0100644, &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
		CHECK(ntfs_write(f, buf, cs, hole_end * cs) == (ssize_t)cs);
		CHECK(ntfs_fsync(f, false) == 0);
		ntfs_inode_put(f);
		/* Clusters at 0 and 4: the hole is [1, 4), the end at 5. */
		err = ntfs_create(root, "extend.bin", 0100644, &f);
		CHECK(err == 0);
	}
	if (!err) {
		CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
		CHECK(ntfs_write(f, buf, cs, 4 * cs) == (ssize_t)cs);
		CHECK(ntfs_fsync(f, false) == 0);
		ntfs_inode_put(f);
		err = ntfs_create(root, "stream.bin", 0100644, &f);
		CHECK(err == 0);
	}
	if (!err) {
		ntfs_inode_put(f);
		err = stain_free_space(vol, root, 'D', cs);
		CHECK_MSG(err == 0, "%s: staining the free clusters failed with %d", tag, err);
	}
	ntfs_inode_put(root);
out_umount:
	CHECK(ntfs_volume_sync(vol) == 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err || !buf || !rb)
		goto out;
	pre = read_whole_image(&pre_len);
	CHECK_MSG(pre != NULL, "%s: cannot read the image back", tag);

	/* The writes, with the device refusing their data. */
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	free_before = info.free_clusters;
	memset(buf, 'W', WLEN + 3 * cs);
	fi.mode = FAULT_WRITE;
	fi.content = 'W';
	err = ntfs_lookup(root, "sparse.bin", &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_getattr(f, &a) == 0);
		alloc_before = a.alloc_size;
		/* W1 lands in the page cache only: no transfer to refuse yet. */
		if (small)
			CHECK_MSG(ntfs_write(f, buf, cs, 0) == (ssize_t)cs,
				  "%s: W1 into cluster 0 did not write", tag);
		wn = ntfs_write(f, buf, WLEN, cs + 100);
		CHECK_MSG(wn < 0, "%s: a write into a hole whose data the device refused "
			  "returned %zd", tag, wn);
		CHECK_MSG(fi.fired > 0, "%s: no transfer of the data reached the device: "
			  "the case is vacuous", tag);
		off = fi.fired_off;
		ntfs_inode_put(f);
	}
	err = ntfs_lookup(root, "extend.bin", &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_getattr(f, &a) == 0);
		ext_before = a.alloc_size;
		fi.fired = 0;
		wn = ntfs_write(f, buf, WLEN + 3 * cs, 2 * cs + 100);
		CHECK_MSG(wn < 0, "%s: a write from a hole past the end whose data the "
			  "device refused returned %zd", tag, wn);
		CHECK_MSG(fi.fired > 0, "%s: no transfer of the extending write reached "
			  "the device: the case is vacuous", tag);
		ntfs_inode_put(f);
	}
	err = ntfs_lookup(root, "stream.bin", &f);
	CHECK(err == 0);
	if (!err) {
		fi.fired = 0;
		xerr = ntfs_setxattr(f, HOLE_XATTR, buf, WLEN, 0);
		CHECK_MSG(xerr < 0, "%s: a stream value the device refused returned %d",
			  tag, xerr);
		CHECK_MSG(fi.fired > 0, "%s: no transfer of the stream's value reached the "
			  "device: the case is vacuous", tag);
		ntfs_inode_put(f);
	}
	fault_clear();

	/* The same mount: what the page cache shows over the holes. */
	err = ntfs_lookup(root, "sparse.bin", &f);
	CHECK(err == 0);
	if (!err) {
		nz = cached_nonzero(f, rb, cs, hole_end * cs);
		CHECK_MSG(nz == 0, "%s: before a remount, %lld bytes of sparse.bin's hole "
			  "read back non-zero after the failed write", tag, nz);
		if (small)
			w1_sync = ntfs_fsync(f, false);
		ntfs_inode_put(f);
	}
	err = ntfs_lookup(root, "extend.bin", &f);
	CHECK(err == 0);
	if (!err) {
		nz = cached_nonzero(f, rb, cs, 4 * cs);
		CHECK_MSG(nz == 0, "%s: before a remount, %lld bytes of extend.bin's hole "
			  "read back non-zero after the failed write", tag, nz);
		ntfs_inode_put(f);
	}
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK_MSG(!info.read_only, "%s: the refused data took the volume read-only, so "
		  "nothing the failed writes left behind reached the disk", tag);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	/* The refused data was aimed at a cluster that held the deleted
	 * file's 'D': without release_holes() it is what the hole shows. */
	{
		size_t k = 0;

		while (pre && off + k < pre_len && k < 16 && pre[off + k] == 'D')
			k++;
		CHECK_MSG(k == 16, "%s: the refused write was aimed at byte %" PRIu64 ", "
			  "which held no 'D': this case tested nothing", tag, off);
	}

	/* What a remount reads back. */
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK_MSG(info.free_clusters == free_before,
		  "%s: %" PRIu64 " clusters free after the failed writes, %" PRIu64
		  " before them", tag, info.free_clusters, free_before);
	err = ntfs_lookup(root, "sparse.bin", &f);
	CHECK(err == 0);
	if (!err) {
		size_t stale = 0, deleted = 0, written = 0, w1 = 0;

		CHECK(ntfs_getattr(f, &a) == 0);
		CHECK_MSG(a.alloc_size == alloc_before,
			  "%s: sparse.bin has %" PRIu64 " bytes allocated after the failed "
			  "write, %" PRIu64 " before it", tag, a.alloc_size, alloc_before);
		CHECK(ntfs_read(f, rb, rlen, 0) == (ssize_t)rlen);
		for (size_t b = 0; b < rlen; b++) {
			uint64_t c = b / cs;

			if (c == 0 && small) {
				w1 += rb[b] == 'W';
				continue;
			}
			stale += rb[b] != ((c == 0 || c == hole_end) ? 'F' : 0);
			deleted += rb[b] == 'D';
			written += rb[b] == 'W';
		}
		CHECK_MSG(stale == 0,
			  "%s: after the failed write, %zu bytes of sparse.bin read back wrong "
			  "after a remount (%zu are the deleted file's 'D', %zu the failed "
			  "write's 'W')", tag, stale, deleted, written);
		if (small)
			CHECK_MSG(w1 == cs || w1_sync != 0,
				  "%s: W1, written before the failed write into the same page, "
				  "is not on the disk (%zu of %" PRIu64 " bytes), and fsync "
				  "returned %d", tag, w1, cs, w1_sync);
		CHECK_MSG(ntfs_seek_data_hole(f, 0, true, &r) == 0 && r == cs,
			  "%s: the hole is not a hole again", tag);
		ntfs_inode_put(f);
	}
	err = ntfs_lookup(root, "extend.bin", &f);
	CHECK(err == 0);
	if (!err) {
		size_t stale = 0, deleted = 0, other = 0;

		CHECK(ntfs_getattr(f, &a) == 0);
		CHECK_MSG(a.size == 5 * cs, "%s: extend.bin is %" PRIu64 " bytes after the "
			  "failed write, %" PRIu64 " before it", tag, a.size, 5 * cs);
		CHECK_MSG(a.alloc_size == ext_before,
			  "%s: extend.bin has %" PRIu64 " bytes allocated after the failed "
			  "write, %" PRIu64 " before it", tag, a.alloc_size, ext_before);
		CHECK(ntfs_read(f, rb, 5 * cs, 0) == (ssize_t)(5 * cs));
		/* Cluster 4 was the file's own, and the write covered it: where a
		 * page holds more than one cluster, the edge page took the failed
		 * write's bytes there. Its own bytes or those, nothing else. */
		for (size_t b = 0; b < 5 * cs; b++) {
			uint64_t c = b / cs;

			if (c == 4)
				other += rb[b] != 'F' && rb[b] != 'W';
			else
				stale += rb[b] != (c == 0 ? 'F' : 0);
			deleted += rb[b] == 'D';
		}
		CHECK_MSG(stale == 0 && other == 0,
			  "%s: after the failed extending write, %zu bytes of extend.bin's "
			  "hole and %zu of its last cluster read back wrong after a remount "
			  "(%zu are the deleted file's 'D')", tag, stale, other, deleted);
		CHECK_MSG(ntfs_seek_data_hole(f, cs, false, &r) == 0 && r == 4 * cs,
			  "%s: data inside extend.bin's hole", tag);
		ntfs_inode_put(f);
	}
	err = ntfs_lookup(root, "stream.bin", &f);
	CHECK(err == 0);
	if (!err) {
		xerr = ntfs_getxattr(f, HOLE_XATTR, NULL, 0, &len);
		CHECK_MSG(xerr == -ENOATTR || (xerr == 0 && len == 0),
			  "%s: after the failed setxattr the stream reads %d, %zu bytes",
			  tag, xerr, len);
		memset(buf, 'F', cs);
		CHECK_MSG(ntfs_setxattr(f, HOLE_XATTR, buf, cs, 0) == 0,
			  "%s: a value did not go in after the failed one", tag);
		CHECK_MSG(ntfs_getxattr(f, HOLE_XATTR, rb, cs, &len) == 0 && len == cs &&
			  memcmp(rb, buf, cs) == 0, "%s: the stream did not read back", tag);
		ntfs_inode_put(f);
	}
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image(tag);
out:
	free(buf);
	free(pre);
	free(rb);
	drop_image();
	printf("test_write_fail_into_hole (%s)\n", tag);
}

/*
 * The flush is the barrier the whole durability story rests on. If the device
 * refuses it and ntfs_volume_sync() still returns 0, then fsync() lies: the
 * caller believes its data survives a power cut when it is still in a volatile
 * write cache.
 */
static void test_flush_fail(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	int err, sync_err, fs_err = 0;

	if (make_image("flushfail", 8) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	err = ntfs_create(root, "flush.bin", 0100644, &f);
	CHECK(err == 0);
	if (!err)
		CHECK(ntfs_write(f, "hello", 5, 0) == 5);

	fi.mode = FAULT_FLUSH;
	if (!err)
		fs_err = ntfs_fsync(f, false);
	sync_err = ntfs_volume_sync(vol);
	CHECK_MSG(fi.fired > 0, "no flush was issued, case is vacuous");
	printf("  flush_fail: ntfs_fsync=%d ntfs_volume_sync=%d (%d flushes refused)\n",
	       fs_err, sync_err, fi.fired);

	/*
	 * Both of these must report the refused barrier. fsync()'s entire
	 * contract is that the bytes are on stable storage when it returns 0,
	 * and after a refused flush they are still in a write cache that a power
	 * cut empties.
	 *
	 * Where it used to be lost (finding 12, fixed 2026-09-14): core/vfs/
	 * file.c and core/ntfs/super.c both called blkdev_issue_flush() with no
	 * assignment, verbatim from upstream/linux-v7.1/fs/ntfs/. Here the call
	 * is ntfs_bdev_flush(), an F_FULLFSYNC whose errno has nowhere else to
	 * go, so both call sites now keep the return.
	 */
	CHECK_MSG(fs_err == -EIO,
		  "ntfs_fsync returned %d after the device refused the barrier, "
		  "expected -EIO", fs_err);
	CHECK_MSG(sync_err == -EIO,
		  "ntfs_volume_sync returned %d after the device refused the barrier, "
		  "expected -EIO", sync_err);

	if (!err)
		ntfs_inode_put(f);
	ntfs_inode_put(root);
	fault_clear();
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("flush_fail");
	drop_image();
	printf("test_flush_fail\n");
}

/* ====================================================================== */
/* 4. ENOSPC                                                              */
/* ====================================================================== */

/*
 * Not injected: a genuinely full volume. The allocator is the one place where
 * "report the error" and "do not corrupt anything" pull against each other,
 * because a failure partway through allocating a run has to unwind the cluster
 * bitmap. Requirements: the driver reports ENOSPC rather than some other errno
 * or a short success, the files written before the wall are still readable
 * afterwards, and ntfsck is clean.
 */
static void test_enospc(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	struct ntfs_volume_info info;
	uint8_t buf[65536], rbuf[65536];
	char name[64];
	int err = 0, i, created = 0, hit = 0, last_err = 0;
	ssize_t wn = 0;

	if (make_image("enospc", 6) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	memset(buf, 0x11, sizeof(buf));

	/* Two files we will look for again on the far side of the wall. */
	for (i = 0; i < 2; i++) {
		snprintf(name, sizeof(name), "keep%d.bin", i);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK(err == 0);
		if (!err) {
			CHECK(ntfs_write(f, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf));
			ntfs_inode_put(f);
		}
	}
	CHECK(ntfs_volume_sync(vol) == 0);

	/* Now fill it. 6 MB of volume, 64 KB a time: a hundred or so writes. */
	for (i = 0; i < 4096 && !hit; i++) {
		snprintf(name, sizeof(name), "fill%04d.bin", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err) { last_err = err; hit = 1; break; }
		created++;
		wn = ntfs_write(f, buf, sizeof(buf), 0);
		if (wn != (ssize_t)sizeof(buf)) {
			last_err = wn < 0 ? (int)wn : -ENOSPC;
			hit = 1;
		}
		/* Writeback is where the allocator actually runs out. */
		if (!hit) {
			int e = ntfs_fsync(f, false);
			if (e) { last_err = e; hit = 1; }
		}
		ntfs_inode_put(f);
	}

	CHECK_MSG(hit, "wrote %d files into a 6 MB volume without ever hitting the wall",
		  created);
	printf("  enospc: %d files written, then %d (%s)\n",
	       created, last_err, last_err ? strerror(-last_err) : "none");
	CHECK_MSG(last_err == -ENOSPC,
		  "a full volume reported %d (%s), expected -ENOSPC",
		  last_err, last_err ? strerror(-last_err) : "success");

	/* The bitmap must not have been corrupted into claiming free space. */
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK_MSG(info.free_clusters < info.total_clusters,
		  "a full volume reports %" PRIu64 " of %" PRIu64 " clusters free",
		  info.free_clusters, info.total_clusters);

	/* and the files from before the wall are still there and still right */
	for (i = 0; i < 2; i++) {
		ntfs_inode_t *k;
		snprintf(name, sizeof(name), "keep%d.bin", i);
		err = ntfs_lookup(root, name, &k);
		CHECK_MSG(err == 0, "%s was lost when the volume filled: %d", name, err);
		if (!err) {
			memset(rbuf, 0, sizeof(rbuf));
			CHECK(ntfs_read(k, rbuf, sizeof(rbuf), 0) == (ssize_t)sizeof(rbuf));
			CHECK_MSG(memcmp(rbuf, buf, sizeof(buf)) == 0,
				  "%s came back with different bytes after ENOSPC", name);
			ntfs_inode_put(k);
		}
	}

	ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("enospc");
	drop_image();
	printf("test_enospc\n");
}

/*
 * ENOSPC from metadata (finding 26): the wall is hit by new names, not by
 * data. Every case first fills all clusters with 4 KiB files and asserts
 * that none is left. The first version of this test reached its wall on a
 * 2 MB volume with 70 of 511 clusters still free. That ENOSPC came from an
 * allocator bug (upstream 18d4d2a3ce75, not in this port), not from a full
 * disk. Two walls, both on 4 MB volumes:
 *
 *   index: 300 tiny resident files are created before the fill and deleted
 *     after it, which leaves MFT records free but no clusters. New names in
 *     the root then fill an index block, and splitting it needs a cluster.
 *     Upstream's ntfs_enlarge_attribute() dropped that -ENOSPC and returned
 *     -1, so create() failed with EPERM (U10).
 *   mft: a directory gets 400 names, which are then deleted, so it keeps
 *     index blocks with room in them. New names there use up $MFT's records,
 *     and there is no cluster for it to grow into.
 *     ntfs_mft_data_extend_allocation_nolock() and ntfs_mft_record_alloc()
 *     reported that through ntfs_error(), which sets the volume read-only.
 *     That create got ENOSPC, and every write after it EROFS (U11).
 *
 * Requirements, test_enospc's plus one:
 *   - the create fails with ENOSPC and nothing else;
 *   - the volume stays writable: free the last eight names, and the same
 *     create succeeds;
 *   - after a remount, the file from before the fill and the re-created name
 *     are both there (a cached read would prove nothing);
 *   - ntfsck is clean.
 * A full disk is an ordinary condition and must not cost the user the volume.
 */
static void enospc_names(const char *tag, bool mft)
{
	static const char keep[] = "written before the wall";
	static uint8_t block[4096];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *dir = NULL, *f;
	struct ntfs_volume_info info;
	char name[64], again[64] = "", rbuf[sizeof(keep)];
	int err, i, bad = 0, created = 0, last_err = 0;

	if (make_image(tag, 4) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	err = ntfs_volume_root(vol, &root);
	CHECK(err == 0);
	if (err)
		goto unmount;

	err = ntfs_create(root, "keep.txt", 0100644, &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_write(f, keep, sizeof(keep), 0) == (ssize_t)sizeof(keep));
		ntfs_inode_put(f);
	}

	if (mft) {
		err = ntfs_mkdir(root, "d", 040755, &dir);
		CHECK(err == 0);
		if (err)
			goto put;
		for (i = 0; i < 400; i++) {
			snprintf(name, sizeof(name), "p%05d", i);
			if (ntfs_create(dir, name, 0100644, &f)) {
				bad++;
				continue;
			}
			ntfs_inode_put(f);
		}
		for (i = 0; i < 400; i++) {
			snprintf(name, sizeof(name), "p%05d", i);
			bad += ntfs_unlink(dir, name) != 0;
		}
		CHECK_MSG(bad == 0, "%s: %d of 800 setup operations in d failed", tag, bad);
	} else {
		dir = root;
		ntfs_inode_ref(dir);
		for (i = 0; i < 300; i++) {
			snprintf(name, sizeof(name), "t%03d", i);
			if (ntfs_create(root, name, 0100644, &f)) {
				bad++;
				continue;
			}
			bad += ntfs_write(f, "x", 1, 0) != 1;
			ntfs_inode_put(f);
		}
		CHECK_MSG(bad == 0, "%s: %d of 300 tiny files failed", tag, bad);
	}

	/* Fill every cluster. */
	memset(block, 0x11, sizeof(block));
	for (i = 0; i < 100000; i++) {
		ssize_t wn;

		snprintf(name, sizeof(name), "fill%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err)
			break;
		wn = ntfs_write(f, block, sizeof(block), 0);
		if (wn == (ssize_t)sizeof(block))
			err = ntfs_fsync(f, false);
		else
			err = wn < 0 ? (int)wn : -ENOSPC;
		ntfs_inode_put(f);
		if (err)
			break;
	}
	CHECK_MSG(err == -ENOSPC, "%s: filling the clusters ended with %d (%s)",
		  tag, err, strerror(-err));
	if (!mft) {
		for (i = 0, bad = 0; i < 300; i++) {
			snprintf(name, sizeof(name), "t%03d", i);
			bad += ntfs_unlink(root, name) != 0;
		}
		CHECK_MSG(bad == 0, "%s: %d of 300 tiny files could not be unlinked",
			  tag, bad);
	}
	err = ntfs_volume_get_info(vol, &info);
	CHECK(err == 0);
	if (!err)
		CHECK_MSG(info.free_clusters == 0,
			  "%s: %" PRIu64 " clusters still free after the fill; "
			  "the wall below would not be a full volume",
			  tag, info.free_clusters);

	for (i = 0; i < 5000; i++) {
		snprintf(name, sizeof(name), "z%05dxx", i);
		err = ntfs_create(dir, name, 0100644, &f);
		if (err) {
			last_err = err;
			break;
		}
		ntfs_inode_put(f);
		created++;
	}
	printf("  %s: %d names created on a full volume, then %d (%s)\n", tag,
	       created, last_err, last_err ? strerror(-last_err) : "none");
	CHECK_MSG(last_err != 0, "%s: the wall was never hit", tag);
	CHECK_MSG(last_err == -ENOSPC,
		  "%s: a full volume reported %d (%s), expected -ENOSPC",
		  tag, last_err, strerror(-last_err));
	err = ntfs_volume_get_info(vol, &info);
	CHECK(err == 0);
	if (!err)
		CHECK_MSG(!info.read_only,
			  "%s: running out of space set the volume read-only (ro_reason %d)",
			  tag, info.ro_reason);

	/* Still writable: free the last eight names and create one of them again. */
	for (i = created - 1; i >= 0 && i >= created - 8; i--) {
		snprintf(name, sizeof(name), "z%05dxx", i);
		err = ntfs_unlink(dir, name);
		CHECK_MSG(err == 0, "%s: unlink %s after ENOSPC: %d (%s)",
			  tag, name, err, strerror(-err));
	}
	snprintf(again, sizeof(again), "z%05dxx", created > 8 ? created - 8 : 0);
	err = ntfs_create(dir, again, 0100644, &f);
	CHECK_MSG(err == 0, "%s: create %s after freeing eight names: %d (%s)",
		  tag, again, err, strerror(-err));
	if (!err)
		ntfs_inode_put(f);

put:
	if (dir)
		ntfs_inode_put(dir);
	ntfs_inode_put(root);
unmount:
	CHECK(ntfs_volume_sync(vol) == 0);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);

	/* Read back after a remount, not from the cache. */
	err = mount_rw(&dev, &vol);
	CHECK_MSG(err == 0, "%s: remount failed: %d", tag, err);
	if (!err) {
		ntfs_inode_t *r = NULL, *d = NULL;

		if (ntfs_volume_root(vol, &r) == 0) {
			err = ntfs_lookup(r, "keep.txt", &f);
			CHECK_MSG(err == 0, "%s: keep.txt lost when the volume filled: %d",
				  tag, err);
			if (!err) {
				memset(rbuf, 0, sizeof(rbuf));
				CHECK(ntfs_read(f, rbuf, sizeof(rbuf), 0) == (ssize_t)sizeof(rbuf));
				CHECK_MSG(memcmp(rbuf, keep, sizeof(keep)) == 0,
					  "%s: keep.txt came back with different bytes", tag);
				ntfs_inode_put(f);
			}
			if (mft)
				CHECK(ntfs_lookup(r, "d", &d) == 0);
			else
				ntfs_inode_ref(d = r);
			if (d && again[0]) {
				err = ntfs_lookup(d, again, &f);
				CHECK_MSG(err == 0, "%s: %s, created after ENOSPC, is gone "
					  "after a remount: %d", tag, again, err);
				if (!err)
					ntfs_inode_put(f);
			}
			if (d)
				ntfs_inode_put(d);
			ntfs_inode_put(r);
		} else {
			CHECK(0);
		}
		CHECK(ntfs_unmount(vol) == 0);
		ntfs_bdev_close(dev);
	}
	check_image(tag);
	drop_image();
}

static void test_enospc_names(void)
{
	enospc_names("enospc-index", false);
	enospc_names("enospc-mft", true);
	printf("test_enospc_names\n");
}

/*
 * Create files named @fmt % 0, 1, ... in @dir until a create fails, writing
 * @payload (with its NUL) into each unless it is NULL. Returns how many.
 */
static int fill_names(ntfs_inode_t *dir, const char *fmt, const char *payload,
		      int *last_err)
{
	ntfs_inode_t *f;
	char name[64];
	int i, err = 0;

	for (i = 0; i < 20000; i++) {
		snprintf(name, sizeof(name), fmt, i);
		err = ntfs_create(dir, name, 0100644, &f);
		if (err)
			break;
		if (payload && ntfs_write(f, payload, strlen(payload) + 1, 0) !=
				(ssize_t)strlen(payload) + 1)
			err = -EIO;
		ntfs_inode_put(f);
		if (err)
			break;
	}
	*last_err = err;
	return i;
}

/* After a remount: @fmt % [0, @n) are all still in @dir, each holding
 * @payload unless it is NULL. */
static void check_names(const char *tag, ntfs_inode_t *dir, const char *fmt, int n,
			const char *payload)
{
	ntfs_inode_t *f;
	char name[64], first[64] = "", rbuf[64];
	int i, lost = 0, changed = 0;

	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), fmt, i);
		if (ntfs_lookup(dir, name, &f) != 0) {
			if (!lost++ && !changed)
				snprintf(first, sizeof(first), "%s", name);
			continue;
		}
		if (payload) {
			ssize_t len = (ssize_t)strlen(payload) + 1;
			bool same = false;

			memset(rbuf, 0, sizeof(rbuf));
			if (len <= (ssize_t)sizeof(rbuf))
				same = ntfs_read(f, rbuf, (size_t)len, 0) == len &&
				       !memcmp(rbuf, payload, (size_t)len);
			if (!same && !changed++ && !lost)
				snprintf(first, sizeof(first), "%s", name);
		}
		ntfs_inode_put(f);
	}
	CHECK_MSG(lost == 0 && changed == 0,
		  "%s: after a remount %d of %d names are gone and %d hold other bytes, the first %s",
		  tag, lost, n, changed, first);
}

/* Fill every free cluster with 4 KiB files in @dir. Returns what stopped it. */
static int fill_clusters(ntfs_inode_t *dir)
{
	static uint8_t block[4096];
	ntfs_inode_t *f;
	char name[64];
	int i, err = 0;

	memset(block, 0x11, sizeof(block));
	for (i = 0; i < 100000; i++) {
		ssize_t wn;

		snprintf(name, sizeof(name), "fill%05d", i);
		err = ntfs_create(dir, name, 0100644, &f);
		if (err)
			break;
		wn = ntfs_write(f, block, sizeof(block), 0);
		if (wn == (ssize_t)sizeof(block))
			err = ntfs_fsync(f, false);
		else
			err = wn < 0 ? (int)wn : -ENOSPC;
		ntfs_inode_put(f);
		if (err)
			break;
	}
	return err;
}

/*
 * $EA_INFORMATION summarises $EA: its query length is the size of the EA list.
 * Count the records in use where the two disagree, and report the first. Not
 * redundant with ntfsck, which does not compare them (measured, finding 27).
 * Scans the unmounted image for FILE records rather than following $MFT's run
 * list: on these volumes the only FILE records are $MFT's and $MFTMirr's.
 */
static int ea_disagreements(uint32_t *first)
{
	struct geom g;
	uint8_t *rec;
	uint64_t off;
	int fd, n = 0;

	if (read_geom(&g) != 0 || (fd = open(img, O_RDONLY)) < 0)
		return -1;
	rec = malloc(g.mft_record_size);
	if (!rec) {
		close(fd);
		return -1;
	}
	for (off = 0; pread(fd, rec, g.mft_record_size, (off_t)off) ==
			(ssize_t)g.mft_record_size; off += g.mft_record_size) {
		uint32_t a, len, used = le32_at(rec + 0x18), query = 0;
		uint16_t usa = le16_at(rec + 4), usa_n = le16_at(rec + 6);
		uint64_t ea = 0;
		bool has_info = false, has_ea = false;

		if (memcmp(rec, "FILE", 4) || !(le16_at(rec + 0x16) & 1) ||
		    usa + 2u * usa_n > g.mft_record_size || used > g.mft_record_size)
			continue;
		/* Undo the update sequence: the last two bytes of each 512-byte
		 * block, NTFS's stride whatever the sector size. */
		for (uint16_t i = 1; i < usa_n && i * 512u <= g.mft_record_size; i++)
			memcpy(rec + i * 512u - 2, rec + usa + 2 * i, 2);
		for (a = le16_at(rec + 0x14); a + 24 <= used; a += len) {
			uint32_t type = le32_at(rec + a);

			len = le32_at(rec + a + 4);
			if (type == 0xffffffff || len < 24 || len > used - a)
				break;
			if (type == 0xd0 && !rec[a + 8] &&	/* $EA_INFORMATION, resident */
			    le16_at(rec + a + 0x14) + 8u <= len) {
				has_info = true;
				query = le32_at(rec + a + le16_at(rec + a + 0x14) + 4);
			} else if (type == 0xe0) {		/* $EA */
				has_ea = true;
				if (!rec[a + 8])
					ea = le32_at(rec + a + 0x10);
				else	/* data_size; a short record cannot match */
					ea = len >= 0x40 ? le64_at(rec + a + 0x30) : UINT64_MAX;
			}
		}
		if ((has_info || has_ea) && (has_info != has_ea || query != ea) && !n++)
			*first = le32_at(rec + 0x2c);
	}
	free(rec);
	close(fd);
	return n;
}

/* The unmounted image: ntfsck clean, and every EA summary matching its EAs. */
static void check_reuse_image(const char *tag)
{
	uint32_t first = 0;
	int bad;

	check_image(tag);
	bad = ea_disagreements(&first);
	CHECK_MSG(bad == 0, "%s: %d records whose $EA_INFORMATION disagrees with $EA, the first %u",
		  tag, bad, first);
}

/*
 * A create that fails late must leave nothing behind (finding 27, U12).
 * __ntfs_create() writes the new file's $LXUID/$LXGID/$LXMOD through
 * attribute inodes, which stay cached after use, each holding a reference on
 * the file's inode. When a later step failed -- here the directory index has
 * no room left -- the error path freed the MFT record but left them cached,
 * so its iput() never evicted the dead inode. Once the record was given to
 * another file:
 *
 *   - The next sync wrote the dead inode's copy of the record, marked not in
 *     use, over the new file's. The new name stayed in its folder and pointed
 *     at nothing: after a remount the file was gone, and ntfsck reported the
 *     dangling entry and an $MFT bitmap bit set for a record not in use
 *     (first noted as a one-record bitmap leak, finding 26).
 *   - The new file's own EA writes found those attribute inodes, which match
 *     by record number, type and name only, and went into the dead inode. Its
 *     $EA_INFORMATION stayed zero beside a one-entry $EA. ntfsck does not see
 *     that; ea_disagreements() does.
 *
 * The bug needs a create that fails after it has taken an MFT record, and a
 * later file given that record. The first version of this test got both from
 * a 2 MB volume's allocator wall, which upstream 18d4d2a3ce75 (U13) moves: at
 * the real wall the failing create dies extending $MFT, before it has a
 * record. reuse_fill() then passed without reaching the bug, and reuse_data()
 * failed on an unrelated ENOSPC. So the volume is made full first, as in
 * finding 26's test, and the record is pinned rather than hoped for:
 *
 *   1. With MFT records free but no cluster, names go into the root until its
 *      index needs a new block: that create fails after taking a record.
 *   2. Names go into d, which has index room, until $MFT has no record left.
 *   3. One of them is unlinked: its record K is then the only one free. A
 *      create must be given K (finding 28: the record search used to stop at
 *      a bit past the end of $MFT and report ENOSPC). It is unlinked again.
 *      The search reaches such a bit only while $MFT's record count is not a
 *      multiple of 8 and K lies below the bitmap byte holding its last
 *      records, so the test checks both first.
 *   4. The root's failing name again: it must take K, and fail as in 1.
 *   5. A new file in d must be given K. The test checks that it was, so it
 *      cannot pass without reaching the bug.
 *
 * Every file in d is written 30 bytes. After an unmount, ntfsck must be clean
 * and every record's EA summary must match its EAs; after a remount, every
 * name must be there with its bytes. The record pinning is from the review of
 * PR #8 and its allocator follow-up, which found the first version vacuous.
 * The sequence is the same with upstream's allocator fixes (U13, U14).
 */
static void test_failed_create_record_reuse(void)
{
	static const char payload[] = "precious bytes the user saved";
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d = NULL, *f;
	struct ntfs_volume_info info;
	struct ntfs_attr at;
	char name[64], wall[64] = "", rbuf[sizeof(payload)];
	int err, i, bad = 0, in_root = 0, in_d = 0, last_err = 0;
	uint64_t k = 0, got = 0;

	if (make_image("reuse", 4) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);

	/* d: 400 names made and deleted, so it keeps index room without a cluster. */
	err = ntfs_mkdir(root, "d", 040755, &d);
	CHECK(err == 0);
	if (err)
		goto unmount;
	for (i = 0; i < 400; i++) {
		snprintf(name, sizeof(name), "p%05d", i);
		if (ntfs_create(d, name, 0100644, &f)) {
			bad++;
			continue;
		}
		ntfs_inode_put(f);
	}
	for (i = 0; i < 400; i++) {
		snprintf(name, sizeof(name), "p%05d", i);
		bad += ntfs_unlink(d, name) != 0;
	}
	/* 300 tiny files hold MFT records through the fill, then give them back. */
	for (i = 0; i < 300; i++) {
		snprintf(name, sizeof(name), "t%03d", i);
		if (ntfs_create(root, name, 0100644, &f)) {
			bad++;
			continue;
		}
		bad += ntfs_write(f, "x", 1, 0) != 1;
		ntfs_inode_put(f);
	}
	err = fill_clusters(root);
	CHECK_MSG(err == -ENOSPC, "reuse: filling the clusters ended with %d (%s)",
		  err, strerror(-err));
	for (i = 0; i < 300; i++) {
		snprintf(name, sizeof(name), "t%03d", i);
		bad += ntfs_unlink(root, name) != 0;
	}
	CHECK_MSG(bad == 0, "reuse: %d setup operations failed", bad);
	memset(&info, 0, sizeof(info));
	err = ntfs_volume_get_info(vol, &info);
	CHECK_MSG(err == 0 && info.free_clusters == 0,
		  "reuse: after the fill, get_info %d, %" PRIu64 " clusters free",
		  err, info.free_clusters);

	/* 1. The root, to its index wall. */
	in_root = fill_names(root, "z%05dxx", NULL, &last_err);
	snprintf(wall, sizeof(wall), "z%05dxx", in_root);
	CHECK_MSG(last_err == -ENOSPC, "reuse: filling the root ended with %d, expected -ENOSPC",
		  last_err);
	/* 2. d, until $MFT has no record left. */
	in_d = fill_names(d, "n%05dxx", payload, &last_err);
	CHECK_MSG(in_d > 0, "reuse: no MFT record was left after the root's wall");
	CHECK_MSG(last_err == -ENOSPC, "reuse: filling d ended with %d, expected -ENOSPC",
		  last_err);
	/* 3. Free one record, K. */
	snprintf(name, sizeof(name), "n%05dxx", in_d - 1);
	err = ntfs_lookup(d, name, &f);
	if (!err) {
		memset(&at, 0, sizeof(at));
		err = ntfs_getattr(f, &at);
		k = at.inode_no;
		ntfs_inode_put(f);
	}
	if (!err)
		err = ntfs_unlink(d, name);
	CHECK_MSG(err == 0 && k, "reuse: freeing %s: %d", name, err);
	if (!err)
		in_d--;
	/* Every record has been handed out, so $MFT's size is its allocation. */
	memset(&info, 0, sizeof(info));
	err = ntfs_volume_get_info(vol, &info);
	CHECK_MSG(err == 0 && info.total_mft_records % 8 != 0 &&
		  k < (info.total_mft_records & ~7ull),
		  "reuse: get_info %d, $MFT has %" PRIu64 " records and K is %" PRIu64
		  "; the probe below reaches finding 28 only if the count is not a "
		  "multiple of 8 and K is below the byte holding the last records",
		  err, info.total_mft_records, k);
	err = ntfs_create(d, "probe", 0100644, &f);
	memset(&at, 0, sizeof(at));
	if (!err) {
		CHECK(ntfs_getattr(f, &at) == 0);
		ntfs_inode_put(f);
		CHECK(ntfs_unlink(d, "probe") == 0);
	}
	CHECK_MSG(err == 0 && at.inode_no == k,
		  "reuse: after freeing record %" PRIu64 ", create d/probe: %d, record %" PRIu64
		  " (finding 28)", k, err, at.inode_no);
	/* 4. The failing name again: it takes K and cannot split the root's index. */
	err = ntfs_create(root, wall, 0100644, &f);
	if (!err)
		ntfs_inode_put(f);
	CHECK_MSG(err == -ENOSPC, "reuse: %s at the root's full index: %d, expected -ENOSPC",
		  wall, err);
	/* 5. The next file must be given K. */
	err = ntfs_create(d, "victim", 0100644, &f);
	CHECK_MSG(err == 0, "reuse: create d/victim with record %" PRIu64 " free: %d", k, err);
	if (!err) {
		memset(&at, 0, sizeof(at));
		CHECK(ntfs_getattr(f, &at) == 0);
		got = at.inode_no;
		CHECK_MSG(got == k,
			  "reuse: d/victim got record %" PRIu64 ", not the failed create's %" PRIu64
			  "; the test no longer reaches finding 27", got, k);
		CHECK(ntfs_write(f, payload, sizeof(payload), 0) == (ssize_t)sizeof(payload));
		ntfs_inode_put(f);
	}
	printf("  reuse: %d names in the root, %d in d; d/victim in record %" PRIu64
	       ", the failed create's %" PRIu64 "\n", in_root, in_d, got, k);
	ntfs_inode_put(d);
unmount:
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	check_reuse_image("reuse");

	/* What reached the disk, not what was cached. */
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_volume_root(vol, &root) == 0);
		check_names("reuse: root", root, "z%05dxx", in_root, NULL);
		if (wall[0]) {
			err = ntfs_lookup(root, wall, &f);
			if (!err)
				ntfs_inode_put(f);
			CHECK_MSG(err == -ENOENT,
				  "reuse: %s, whose create failed, after a remount: %d", wall, err);
		}
		err = ntfs_lookup(root, "d", &d);
		CHECK_MSG(err == 0, "reuse: d gone after a remount: %d", err);
		if (!err) {
			check_names("reuse: d", d, "n%05dxx", in_d, payload);
			err = ntfs_lookup(d, "probe", &f);
			if (!err)
				ntfs_inode_put(f);
			CHECK_MSG(err == -ENOENT, "reuse: d/probe, unlinked, after a remount: %d", err);
			err = ntfs_lookup(d, "victim", &f);
			memset(rbuf, 0, sizeof(rbuf));
			if (!err) {
				if (ntfs_read(f, rbuf, sizeof(rbuf), 0) != (ssize_t)sizeof(rbuf))
					err = -EIO;
				ntfs_inode_put(f);
			}
			CHECK_MSG(err == 0 && !memcmp(rbuf, payload, sizeof(payload)),
				  "reuse: d/victim, in the failed create's record, after a remount: %d%s",
				  err, err ? "" : ", other bytes");
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
	}
	drop_image();
	printf("test_failed_create_record_reuse\n");
}

/*
 * U20 in docs/UPSTREAM-BUGS.md: ntfs_attr_map_cluster() when the update of
 * the mapping pairs fails after the allocator has succeeded. v7.1 freed the
 * new clusters in $Bitmap and left them in the run list, so the file went on
 * mapping clusters it no longer owned: they read back what was on the disk,
 * and the next mapping-pairs update would write them into the attribute, over
 * clusters another file can allocate. Mainline (91709ba5d6d7) restores the run
 * list from a copy and writes the mapping pairs again.
 *
 * The update fails here as it does when an MFT record cannot be had. The base
 * record of full.bin is full: clusters at 0 and HOLE_END, and a resident
 * stream ("fill") as large as the record holds. Single clusters then go into
 * the hole, every other one, each adding runs, until the mapping pairs
 * outgrow the room they have and need an attribute list, which needs an
 * extent record. Four files made after full.bin put the free record that the
 * allocator picks in another page of $MFT than full.bin's, and on a fresh
 * mount nothing has read that page: the device refuses every read during the
 * writes, so the record cannot be mapped. With clusters of a page or more the
 * writes before it read nothing, and everything the allocation needs is
 * cached by then. With smaller clusters the first write would fail reading
 * its own page instead, so the refused read has to be one of $MFT's.
 *
 * The case reaches neither U20's free of a second run (it allocates one
 * cluster at a time) nor its second update (the first fails inside
 * ntfs_inode_add_attrlist(), before any mapping pairs are written): the
 * review checked those with failure hooks in a scratch copy.
 *
 * The free clusters hold 'D' first. Without the fix, the run list still maps
 * the cluster of the write that failed, and a read on the same mount returns
 * 'D'. ntfs_error() takes the volume read-only meanwhile (errors=remount-ro),
 * so nothing reaches the disk and a remount reads the hole either way: the
 * same-mount read is the evidence. That remount may come up read-only, since
 * the unmount after the error leaves the volume marked dirty.
 */
#define FILL_XATTR "fill"
#define HOLE_END 64	/* full.bin's hole is [1, HOLE_END) */

static void test_failed_mapping_pairs_update(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	struct ntfs_volume_info info;
	uint8_t *buf = NULL;
	uint64_t cs, lo, hi, before, r, vcn = 0;
	char name[16];
	size_t stale = 0, nonzero = 0;
	ssize_t wn = 0;
	int err;

	if (make_image("mapfail", 8) != 0)
		return;
	fault_clear();
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) { drop_image(); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	cs = info.cluster_size;
	buf = malloc(cs > 4096 ? cs : 4096);
	err = buf ? ntfs_create(root, "full.bin", 0100644, &f) : -ENOMEM;
	CHECK(err == 0);
	if (err) {
		ntfs_inode_put(root);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		goto out;
	}
	memset(buf, 'F', cs);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	CHECK(ntfs_write(f, buf, cs, HOLE_END * cs) == (ssize_t)cs);
	CHECK(ntfs_fsync(f, false) == 0);
	/* The largest resident "fill": a size is resident if it costs no
	 * cluster. */
	memset(buf, 'x', 4096);
	for (lo = 0, hi = info.mft_record_size; lo + 1 < hi; ) {
		uint64_t mid = (lo + hi) / 2;

		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		before = info.free_clusters;
		err = ntfs_setxattr(f, FILL_XATTR, buf, mid, 0);
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		if (!err && info.free_clusters == before)
			lo = mid;
		else
			hi = mid;
		ntfs_removexattr(f, FILL_XATTR);
	}
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	before = info.free_clusters;
	CHECK_MSG(lo > 0 && ntfs_setxattr(f, FILL_XATTR, buf, lo, 0) == 0,
		  "the record of full.bin could not be filled (%" PRIu64 ")", lo);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK_MSG(info.free_clusters == before, "\"fill\" did not stay resident");
	CHECK(ntfs_fsync(f, false) == 0);
	ntfs_inode_put(f);
	for (int i = 0; i < 4; i++) {
		snprintf(name, sizeof(name), "n%d", i);
		CHECK(ntfs_create(root, name, 0100644, &f) == 0);
		ntfs_inode_put(f);
	}
	CHECK(stain_free_space(vol, root, 'D', cs) == 0);
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	/* The writes, with every uncached page out of reach. */
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	err = ntfs_lookup(root, "full.bin", &f);
	CHECK(err == 0);
	if (!err) {
		memset(buf, 'W', cs);
		fi.mode = FAULT_READ;
		for (vcn = 2; vcn < HOLE_END - 1; vcn += 2) {
			wn = ntfs_write(f, buf, cs, vcn * cs);
			if (wn != (ssize_t)cs)
				break;
		}
		printf("  failed_mapping_pairs_update: \"fill\" %" PRIu64 " bytes, the "
		       "write at cluster %" PRIu64 " returned %zd, %d read(s) refused\n",
		       lo, vcn, wn, fi.fired);
		CHECK_MSG(wn < 0, "every write into full.bin's hole found room for its "
			  "mapping pairs, so this case tested nothing");
		CHECK_MSG(fi.fired > 0, "no read was refused during the writes: this case "
			  "tested nothing");
		{
			struct geom g;
			bool in_mft = false;

			if (read_geom(&g) == 0 && ntfs_volume_get_info(vol, &info) == 0)
				in_mft = fi.fired_off >= g.mft_off &&
					 fi.fired_off < g.mft_off + info.total_mft_records *
					 (uint64_t)info.mft_record_size;
			CHECK_MSG(in_mft, "the read refused during the writes, at byte %" PRIu64
				  ", is not $MFT's: the write failed before its mapping pairs, "
				  "so this case tested nothing", fi.fired_off);
		}
		fault_clear();
		CHECK(ntfs_read(f, buf, cs, vcn * cs) == (ssize_t)cs);
		for (uint64_t b = 0; b < cs; b++) {
			nonzero += buf[b] != 0;
			stale += buf[b] == 'D';
		}
		CHECK_MSG(nonzero == 0, "after the failed write, the hole of full.bin "
			  "reads %zu non-zero bytes on the same mount, %zu of them a deleted "
			  "file's 'D'", nonzero, stale);
		CHECK_MSG(ntfs_seek_data_hole(f, vcn * cs, false, &r) == 0 &&
			  r == HOLE_END * cs,
			  "full.bin maps a cluster at %" PRIu64 " after the failed write", vcn);
		ntfs_inode_put(f);
	}
	fault_clear();
	ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	/* After a remount, read-only or not: the hole, and a clean volume. */
	err = mount_rw_or_ro(&dev, &vol);
	CHECK(err == 0);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	err = ntfs_lookup(root, "full.bin", &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_read(f, buf, cs, vcn * cs) == (ssize_t)cs);
		for (r = 0; r < cs && !buf[r]; r++)
			;
		CHECK_MSG(r == cs, "after a remount, cluster %" PRIu64 " of full.bin is not "
			  "zero", vcn);
		ntfs_inode_put(f);
	}
	ntfs_inode_put(root);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	check_image("failed_mapping_pairs_update");
out:
	free(buf);
	drop_image();
	printf("test_failed_mapping_pairs_update\n");
}

/*
 * Changing names on a full volume: findings 26 and 39 (U27).
 *
 * Every operation on a name can need space. A new name may not fit in its
 * index block. A file whose MFT record is full needs a second record to hold
 * one more name. Even a delete can fail: when the entry it takes out sits in
 * an upper node of the index, the next one moves up in its place, and a
 * longer one may not fit. Each of these reported a plain ENOSPC through
 * ntfs_error(), which took the volume read-only, and since finding 33 the next
 * mount too. And a rename onto an existing file deleted that file before it
 * added the new name, so running out of space in between lost the file.
 *
 * Three volumes, none with a free cluster:
 *
 *   index: 110 files with names of 6 to 250 characters in d, then more until
 *     one no longer fits. The spread of lengths is what makes deletes fail.
 *   records: files of 500 bytes, which fill their MFT records, and no free
 *     record.
 *   short: as index, with a second name of type DOS for every file, as Windows
 *     gives them. Such a pair comes off in two steps, and the second can fail.
 *
 * The names are random, and the seeds were picked so that each volume shows
 * what it is there for, without a case that is still open: when the top level
 * of the index, in d's own MFT record, has to grow and no cluster is free, the
 * volume still goes read-only (ntfs_ir_make_space(), finding 26).
 *
 * Each operation runs on every file in d. It must work or say ENOSPC, and in
 * that case nothing may have changed: every name still leads to its own bytes
 * and the volume stays writable. The next mount is read-write and finds the
 * same, everything can then be deleted, and ntfsck is clean.
 */
#define FULL_NAMES 300
#define FULL_SOURCE 5000	/* ids of the files that replace others */

struct full_name {
	char name[256];
	int id;		/* the file it leads to; -1: gone */
};

struct full_dir {
	struct full_name f[FULL_NAMES];
	int n;
};

static struct full_dir full_d, full_e;	/* what d and e must hold */
static size_t full_size;		/* of every file in d */

static int full_find(const struct full_dir *w, const char *name)
{
	for (int i = 0; i < w->n; i++)
		if (w->f[i].id >= 0 && !strcmp(w->f[i].name, name))
			return i;
	return -1;
}

static void full_add(struct full_dir *w, const char *name, int id)
{
	CHECK_MSG(w->n < FULL_NAMES, "more names than the test has room for");
	if (w->n < FULL_NAMES) {
		snprintf(w->f[w->n].name, sizeof(w->f[0].name), "%s", name);
		w->f[w->n++].id = id;
	}
}

static void full_bytes(char *buf, int id)
{
	memset(buf, 'x', full_size);
	buf[snprintf(buf, full_size, "file %d", id)] = ' ';
}

static int full_put(ntfs_inode_t *dir, const char *name, int id)
{
	char buf[1024];
	ntfs_inode_t *f;
	int err = ntfs_create(dir, name, 0100644, &f);

	if (err)
		return err;
	full_bytes(buf, id);
	if (ntfs_write(f, buf, full_size, 0) != (ssize_t)full_size)
		err = -ENOSPC;
	ntfs_inode_put(f);
	if (err)
		ntfs_unlink(dir, name);
	return err;
}

/* Does @name in @dir lead to file @id? */
static bool full_leads_to(ntfs_inode_t *dir, const char *name, int id)
{
	char buf[1024], rbuf[1024];
	ntfs_inode_t *f;
	ssize_t n;

	if (ntfs_lookup(dir, name, &f) != 0)
		return false;
	n = ntfs_read(f, rbuf, sizeof(rbuf), 0);
	ntfs_inode_put(f);
	full_bytes(buf, id);
	return n == (ssize_t)full_size && !memcmp(buf, rbuf, full_size);
}

struct full_seen {
	const struct full_dir *want;
	int n, strangers;
	char first[256];
};

static int full_seen_cb(const struct ntfs_dirent *e, void *ctx)
{
	struct full_seen *s = ctx;
	char name[1024];

	snprintf(name, sizeof(name), "%.*s", (int)e->name_len, e->name);
	if (!strcmp(name, ".") || !strcmp(name, ".."))
		return 0;
	s->n++;
	if (full_find(s->want, name) < 0 && !s->strangers++)
		snprintf(s->first, sizeof(s->first), "%s", name);
	return 0;
}

/* @dir holds exactly the names in @want, each once and with its own bytes. */
static void full_check(const char *tag, const char *what, ntfs_inode_t *dir,
		       const struct full_dir *want)
{
	struct full_seen seen = { .want = want };
	const char *first = "";
	uint64_t cookie = 0;
	bool eof = false;
	int i, n = 0, bad = 0;

	while (!eof && ntfs_readdir(dir, &cookie, false, full_seen_cb, &seen, &eof) == 0)
		;
	for (i = 0; i < want->n; i++) {
		if (want->f[i].id < 0)
			continue;
		n++;
		if (!full_leads_to(dir, want->f[i].name, want->f[i].id) && !bad++)
			first = want->f[i].name;
	}
	CHECK_MSG(eof && bad == 0 && seen.strangers == 0 && seen.n == n,
		  "%s: %s: %d of %d names do not lead to their file (first '%.40s'), %d are "
		  "listed, %d of them should not be there (first '%.40s')", tag, what, bad, n,
		  first, seen.n, seen.strangers, seen.first);
}

static unsigned full_rnd;

static int full_random(int n)
{
	full_rnd = full_rnd * 1103515245u + 12345u;
	return (int)((full_rnd >> 8) % (unsigned)n);
}

/* The next file of d: a name of @lo to @hi characters, unique by its number. */
static int full_next(ntfs_inode_t *d, int lo, int hi, bool pair)
{
	char name[256], dos[16];
	int k = full_d.n, len = lo + full_random(hi - lo + 1), n, err;
	ntfs_inode_t *f;

	n = snprintf(name, sizeof(name), "%c%03d ", 'a' + full_random(26), k);
	while (n < len)
		name[n++] = (char)('a' + full_random(26));
	name[n] = 0;
	err = full_put(d, name, k);
	if (!err && pair) {
		snprintf(dos, sizeof(dos), "S%03d~1", k);
		err = ntfs_lookup(d, name, &f);
		if (!err) {
			err = ntfs_link(f, d, dos);
			ntfs_inode_put(f);
		}
		if (err)
			ntfs_unlink(d, name);
	}
	if (!err)
		full_add(&full_d, name, k);
	return err;
}

/* Give the $FILE_NAME at @fn its type, if it is half of a pair. */
static int full_type_name(uint8_t *fn)
{
	const uint8_t *c = fn + 0x42;		/* the name, UTF-16 */
	bool dos = fn[0x40] == 6 && c[0] == 'S' && c[8] == '~' && c[10] == '1';
	bool win = fn[0x40] >= 5 && c[0] >= 'a' && c[0] <= 'z' && c[8] == ' ';

	if ((!dos && !win) || !isdigit(c[2]) || !isdigit(c[4]) || !isdigit(c[6]))
		return 0;
	fn[0x41] = dos ? 2 : 1;
	return 1;
}

/* The same for the entries behind the index header at @ih, up to @end. */
static int full_type_index(uint8_t *ih, const uint8_t *end)
{
	uint8_t *ie = ih + le32_at(ih);
	int n = 0;

	while (ie + 0x10 <= end && !(ie[0x0c] & 2) && le16_at(ie + 8) >= 0x10) {
		if (le16_at(ie + 0x0a) >= 0x42 + 12)
			n += full_type_name(ie + 0x10);
		ie += le16_at(ie + 8);
	}
	return n;
}

/*
 * Make every "S%03d~1" a name of type DOS and the other name of its file one of
 * type WIN32, in the MFT record and in the index. No tool here writes such
 * names, and the driver only makes the POSIX type. Returns how many copies of a
 * name were changed.
 */
static int full_make_pairs(void)
{
	size_t len = 0, off, size;
	uint8_t *p = read_whole_image(&len), *r, *a;
	int fd, n = 0;

	for (off = 0; p && off + 1024 <= len; off += size) {
		uint16_t usa, usa_n, i;

		r = p + off;
		size = !memcmp(r, "INDX", 4) ? 4096 : 1024;
		usa = le16_at(r + 4);
		usa_n = le16_at(r + 6);
		if ((size == 1024 && memcmp(r, "FILE", 4)) || off + size > len ||
		    usa_n != size / 512 + 1)
			continue;
		for (i = 1; i < usa_n; i++)
			memcpy(r + i * 512u - 2, r + usa + 2 * i, 2);
		if (size == 4096)
			n += full_type_index(r + 0x18, r + size);
		else if (le16_at(r + 0x16) & 1)		/* in use */
			for (a = r + le16_at(r + 0x14); a + 0x18 <= r + size &&
			     le32_at(a) != 0xffffffff && le32_at(a + 4); a += le32_at(a + 4)) {
				if (le32_at(a) == 0x30)		/* $FILE_NAME */
					n += full_type_name(a + le16_at(a + 0x14));
				else if (le32_at(a) == 0x90)	/* $INDEX_ROOT */
					n += full_type_index(a + le16_at(a + 0x14) + 0x10, r + size);
			}
		for (i = 1; i < usa_n; i++) {
			memcpy(r + usa + 2 * i, r + i * 512u - 2, 2);
			memcpy(r + i * 512u - 2, r + usa, 2);
		}
	}
	fd = open(img, O_WRONLY);
	if (!p || fd < 0 || pwrite(fd, p, len, 0) != (ssize_t)len)
		n = -1;
	if (fd >= 0)
		close(fd);
	free(p);
	return n;
}

/* Build the volume. Returns 0, or -1 if a check failed or there is no image. */
static int full_make(const char *tag, unsigned seed, bool records, bool pairs)
{
	const int lo = records ? 10 : 6, hi = records ? 30 : 250;
	static char big[65536];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d = NULL, *e = NULL, *x = NULL, *f;
	struct ntfs_volume_info info;
	int before = failures, err, i, bad = 0;
	uint64_t at = 0;
	char name[64];

	if (make_image(tag, 4) != 0)
		return -1;
	full_d.n = full_e.n = 0;
	full_size = records ? 500 : 100;
	full_rnd = seed * 7919 + 1;
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err)
		return -1;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	bad += ntfs_mkdir(root, "d", 040755, &d) != 0;
	bad += ntfs_mkdir(root, "e", 040755, &e) != 0;
	bad += ntfs_mkdir(root, "x", 040755, &x) != 0;
	/* 60 folders with room for a few names each, or 450 free MFT records. */
	for (i = 0; !bad && i < (records ? 60 : 450); i++) {
		snprintf(name, sizeof(name), "%d", i);
		bad += (records ? ntfs_mkdir(x, name, 040755, NULL) :
				  ntfs_create(x, name, 0100644, NULL)) != 0;
	}
	for (i = 0; !bad && !records && i < 450; i++) {
		snprintf(name, sizeof(name), "%d", i);
		bad += ntfs_unlink(x, name) != 0;
	}
	for (i = 0; !bad && i < 110; i++)
		bad += full_next(d, lo, hi, pairs) != 0;
	for (i = 0; !bad && i < 40; i++) {
		snprintf(name, sizeof(name), "other %02d other", i);
		bad += full_put(e, name, 1000 + i) != 0;
		full_add(&full_e, name, 1000 + i);
	}
	bad += bad || full_put(root, "source", FULL_SOURCE) != 0;
	bad += bad || full_put(d, "source", FULL_SOURCE) != 0;

	/* Every cluster, */
	bad += bad || ntfs_create(root, "big", 0100644, &f) != 0;
	CHECK_MSG(bad == 0, "%s: setup failed", tag);
	if (bad)
		goto out;
	for (size_t len = sizeof(big); len >= 512; len /= 2)
		while (ntfs_write(f, big, len, at) == (ssize_t)len)
			at += len;
	ntfs_inode_put(f);
	/* the room in d's index, */
	while ((err = full_next(d, lo, hi, pairs)) == 0)
		;
	CHECK_MSG(err == -ENOSPC, "%s: filling d ended with %d", tag, err);
	/* and every MFT record. */
	for (i = 0; records && i < 60 * 3; i++) {
		snprintf(name, sizeof(name), "%d", i / 3);
		if (ntfs_lookup(x, name, &f) != 0)
			break;
		snprintf(name, sizeof(name), "%d", i % 3);
		err = ntfs_create(f, name, 0100644, NULL);
		ntfs_inode_put(f);
		if (err)
			break;
	}
	CHECK_MSG(err == -ENOSPC, "%s: using up the MFT records ended with %d", tag, err);
	full_add(&full_d, "source", FULL_SOURCE);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK_MSG(info.free_clusters == 0 && !info.read_only,
		  "%s: %" PRIu64 " clusters free after the fill, read-only %d", tag,
		  info.free_clusters, info.read_only);
out:
	if (d) ntfs_inode_put(d);
	if (e) ntfs_inode_put(e);
	if (x) ntfs_inode_put(x);
	ntfs_inode_put(root);
	CHECK(ntfs_volume_sync(vol) == 0);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	if (pairs && failures == before) {
		int n = full_make_pairs(), want = 4 * (full_d.n - 1);

		CHECK_MSG(n == want, "%s: %d copies of names given a type, expected %d", tag, n,
			  want);
	}
	check_image(tag);
	return failures == before ? 0 : -1;
}

enum { FULL_LONGER, FULL_LINK, FULL_CASE, FULL_MOVE, FULL_REPLACE, FULL_REPLACE_HERE,
       FULL_DELETE, FULL_OPS };
static const char *const full_op_name[FULL_OPS] = {
	"rename to another name", "hard link", "case-only rename", "move to another folder",
	"replace from another folder", "replace from the same folder", "delete"
};

/* One operation on file @k of d. @next is the id for the next "source". */
static int full_op(int op, ntfs_inode_t *root, ntfs_inode_t *d, ntfs_inode_t *e, int k,
		   int *next)
{
	struct full_name *w = &full_d.f[k];
	ntfs_inode_t *f, *from = op == FULL_REPLACE ? root : d;
	char to[256];
	int err;

	switch (op) {
	case FULL_LONGER:
		snprintf(to, sizeof(to), "%.200s and more", w->name);
		err = ntfs_rename(d, w->name, d, to);
		if (!err)
			strcpy(w->name, to);
		return err;
	case FULL_LINK:
		snprintf(to, sizeof(to), "%.200s and more", w->name);
		err = ntfs_lookup(d, w->name, &f);
		if (err)
			return err;
		err = ntfs_link(f, d, to);
		ntfs_inode_put(f);
		if (!err)
			full_add(&full_d, to, w->id);
		return err;
	case FULL_CASE:
		strcpy(to, w->name);
		for (char *c = to; *c; c++)
			*c = (char)toupper((unsigned char)*c);
		err = ntfs_rename(d, w->name, d, to);
		if (!err)
			strcpy(w->name, to);
		return err;
	case FULL_MOVE:
		err = ntfs_rename(d, w->name, e, w->name);
		if (!err) {
			full_add(&full_e, w->name, w->id);
			w->id = -1;
		}
		return err;
	case FULL_REPLACE:
	case FULL_REPLACE_HERE:
		err = ntfs_rename(from, "source", d, w->name);
		if (!err) {
			int s = full_find(&full_d, "source");

			w->id = *next - 1;
			err = full_put(from, "source", *next);
			CHECK_MSG(err == 0, "another \"source\": %d", err);
			if (from == d && s >= 0)
				full_d.f[s].id = *next;
			++*next;
		}
		return err;
	default:
		err = ntfs_unlink(d, w->name);
		/* Put it back, so that d stays as full as it was. */
		if (!err && full_put(d, w->name, w->id) != 0)
			w->id = -1;
		return err;
	}
}

/* Run @op on every file of the volume in @img. Returns how many said ENOSPC. */
static int full_run(const char *vname, int op, bool pairs, int *halves)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d = NULL, *e = NULL, *f;
	struct ntfs_volume_info info;
	int err, k, n = full_d.n, nospc = 0, next = FULL_SOURCE + 1, left = 0;
	char tag[96];

	snprintf(tag, sizeof(tag), "%s, %s", vname, full_op_name[op]);
	err = mount_rw(&dev, &vol);
	CHECK_MSG(err == 0, "%s: mount: %d", tag, err);
	if (err)
		return 0;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "d", &d) == 0 && ntfs_lookup(root, "e", &e) == 0);
	for (k = 0; d && e && k < n; k++) {
		int id = full_d.f[k].id;
		char name[256], dos[16];

		if (!strcmp(full_d.f[k].name, "source"))
			continue;
		strcpy(name, full_d.f[k].name);
		err = full_op(op, root, d, e, k, &next);
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		if (err || info.read_only) {
			bool there = full_leads_to(d, name, id);
			bool source = full_leads_to(op == FULL_REPLACE ? root : d, "source",
						    next - 1);

			nospc += err == -ENOSPC;
			CHECK_MSG(err == -ENOSPC && !info.read_only && there && source,
				  "%s: file %d: %d (%s), the volume is %s (reason %d), the "
				  "file is %s%s", tag, k, err, strerror(-err),
				  info.read_only ? "read-only" : "writable", info.ro_reason,
				  there ? "there" : "GONE", source ? "" : ", \"source\" is GONE");
			if (err != -ENOSPC || info.read_only || !there || !source)
				break;
			/* The short name went, the long one could not. */
			snprintf(dos, sizeof(dos), "S%03d~1", k);
			if (pairs && ntfs_lookup(d, dos, &f) == -ENOENT)
				++*halves;
			else if (pairs)
				ntfs_inode_put(f);
		}
	}
	if (d && e) {
		full_check(tag, "d", d, &full_d);
		full_check(tag, "e", e, &full_e);
		ntfs_inode_put(d);
		ntfs_inode_put(e);
	}
	ntfs_inode_put(root);
	CHECK_MSG(ntfs_volume_sync(vol) == 0, "%s: sync", tag);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	check_image(tag);

	/* What reached the disk, and that no name is stuck there. */
	err = mount_rw(&dev, &vol);
	CHECK_MSG(err == 0, "%s: the next read-write mount: %d", tag, err);
	if (err)
		return nospc;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	d = e = NULL;
	CHECK(ntfs_lookup(root, "d", &d) == 0 && ntfs_lookup(root, "e", &e) == 0);
	if (d && e) {
		full_check(tag, "d after a remount", d, &full_d);
		full_check(tag, "e after a remount", e, &full_e);
		/* A delete may run out of space too, but not once others have
		 * made room. */
		for (int pass = 0; pass < 3; pass++) {
			left = 0;
			for (k = 0; k < full_d.n; k++) {
				struct full_name *w = &full_d.f[k];

				if (w->id >= 0 && ntfs_unlink(d, w->name) == 0)
					w->id = -1;
				left += w->id >= 0;
			}
		}
		CHECK_MSG(left == 0, "%s: %d names cannot be deleted", tag, left);
	}
	if (d) ntfs_inode_put(d);
	if (e) ntfs_inode_put(e);
	err = ntfs_rmdir(root, "d");
	CHECK_MSG(err == 0, "%s: d is not empty after its names were deleted: %d", tag, err);
	ntfs_inode_put(root);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	check_image(tag);
	return nospc;
}

static void test_full_volume_names(void)
{
	static const struct { const char *tag; unsigned seed; bool records, pairs; } v[] = {
		{ "full-index", 78, false, false },
		{ "full-records", 41, true, false },
		{ "full-short", 107, false, true },
	};
	static struct full_dir d0, e0;

	skip_flushes = true;
	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		int nospc[FULL_OPS] = { 0 }, halves = 0, fd;
		uint8_t *base = NULL;
		size_t len = 0;

		fault_clear();
		if (full_make(v[i].tag, v[i].seed, v[i].records, v[i].pairs) == 0)
			base = read_whole_image(&len);
		d0 = full_d;
		e0 = full_e;
		for (int op = 0; base && op < FULL_OPS; op++) {
			full_d = d0;
			full_e = e0;
			fd = open(img, O_WRONLY);
			CHECK(fd >= 0 && pwrite(fd, base, len, 0) == (ssize_t)len);
			if (fd >= 0)
				close(fd);
			nospc[op] = full_run(v[i].tag, op, v[i].pairs, &halves);
		}
		if (base) {
			printf("  %s: %d files; without space: another name %d, link %d, case %d, "
			       "move %d, replace %d and %d, delete %d; short name only gone %d\n",
			       v[i].tag, d0.n - 1, nospc[FULL_LONGER], nospc[FULL_LINK],
			       nospc[FULL_CASE], nospc[FULL_MOVE], nospc[FULL_REPLACE],
			       nospc[FULL_REPLACE_HERE], nospc[FULL_DELETE], halves);
			/* What each volume is there for. */
			CHECK_MSG(nospc[FULL_LONGER] && nospc[FULL_LINK] && nospc[FULL_CASE] &&
				  nospc[FULL_MOVE], "%s: this volume no longer runs out of space "
				  "for new names", v[i].tag);
			CHECK_MSG(v[i].records ? nospc[FULL_REPLACE] : nospc[FULL_DELETE],
				  "%s: no %s ran out of space", v[i].tag,
				  v[i].records ? "replacement" : "delete");
			CHECK_MSG(!v[i].pairs || halves, "%s: no pair was left with one name",
				  v[i].tag);
		}
		free(base);
		drop_image();
	}
	skip_flushes = false;
	printf("test_full_volume_names\n");
}

/*
 * The same kind of pair on a volume with room, reached by either name, and by
 * the short one in lower case. A pair goes as a whole: whatever takes one name
 * away or over must not leave the other behind.
 */
static void test_short_names(void)
{
	static const char *const long_name[] = {
		"a000 first", "b001 second", "c002 third", "d003 fourth", "e004 fifth", "f005 sixth"
	};
	const int n = (int)(sizeof(long_name) / sizeof(long_name[0]));
	struct ntfs_volume_info info;
	struct ntfs_attr at;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d = NULL, *f;
	char dos[16];
	int err;

	fault_clear();
	if (make_image("shortname", 4) != 0)
		return;
	full_d.n = 0;
	full_size = 100;
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err)
		return;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_mkdir(root, "d", 040755, &d) == 0);
	for (int k = 0; k < n; k++) {
		CHECK(full_put(d, long_name[k], k) == 0);
		full_add(&full_d, long_name[k], k);
		snprintf(dos, sizeof(dos), "S%03d~1", k);
		CHECK(ntfs_lookup(d, long_name[k], &f) == 0 && ntfs_link(f, d, dos) == 0);
		ntfs_inode_put(f);
	}
	CHECK(full_put(d, "new two", 102) == 0 && full_put(d, "new three", 103) == 0);
	ntfs_inode_put(d);
	ntfs_inode_put(root);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	CHECK(full_make_pairs() == 4 * n);
	check_image("pairs");

	CHECK(mount_rw(&dev, &vol) == 0);
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "d", &d) == 0);
	full_add(&full_d, "new two", 102);
	full_add(&full_d, "new three", 103);
	full_check("shortname", "before", d, &full_d);	/* short names are not listed */

	/* Delete and rename by the short name take both. */
	CHECK(ntfs_unlink(d, "s000~1") == 0);
	full_d.f[0].id = -1;
	CHECK(ntfs_lookup(d, "S000~1", &f) == -ENOENT);
	CHECK(ntfs_rename(d, "s001~1", d, "renamed") == 0);
	strcpy(full_d.f[1].name, "renamed");
	CHECK(ntfs_lookup(d, "S001~1", &f) == -ENOENT);
	full_check("shortname", "delete and rename", d, &full_d);

	/* So does replacing the file, by its short name or its long one. */
	CHECK(ntfs_rename(d, "new two", d, "s002~1") == 0);
	strcpy(full_d.f[2].name, "S002~1");
	full_d.f[2].id = 102;
	CHECK(ntfs_rename(d, "new three", d, "D003 FOURTH") == 0);
	full_d.f[3].id = 103;
	full_d.f[n].id = full_d.f[n + 1].id = -1;
	CHECK(ntfs_lookup(d, "S003~1", &f) == -ENOENT);
	full_check("shortname", "replace", d, &full_d);

	/* The two are names of one file: a rename from one to the other does
	 * nothing. Another case of the long one is a new name. */
	CHECK(ntfs_rename(d, "s004~1", d, "e004 fifth") == 0);
	CHECK(full_leads_to(d, "S004~1", 4));
	CHECK(ntfs_rename(d, "F005 SIXTH", d, "F005 Sixth") == 0);
	strcpy(full_d.f[5].name, "F005 Sixth");
	CHECK(ntfs_lookup(d, "S005~1", &f) == -ENOENT);
	full_check("shortname", "names of one file", d, &full_d);
	for (int k = 1; k < n; k++) {
		CHECK(ntfs_lookup(d, full_d.f[k].name, &f) == 0 && ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.nlink == (k == 4 ? 2 : 1), "'%s' has %u links", full_d.f[k].name,
			  at.nlink);
		ntfs_inode_put(f);
	}

	CHECK(ntfs_volume_get_info(vol, &info) == 0 && !info.read_only);
	ntfs_inode_put(d);
	ntfs_inode_put(root);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	check_image("shortname");
	drop_image();
	printf("test_short_names\n");
}

/*
 * Files whose MFT record is nearly full, on a volume with no free cluster and
 * only 0, 1 or 2 free MFT records. A change to such a file needs an attribute
 * list, or a longer one, or a record to move an attribute to, and those last
 * few records decide whether it gets them. Files with several names are the
 * hard case, each name is an attribute of its own; those with six have an
 * attribute list from the start. Every call has to work, or to say ENOSPC and
 * have changed nothing.
 */
#define REC_FILES 48
#define REC_NAMES 8
#define REC_STREAMS 64
#define REC_NOTE "note"
#define REC_LINK_NAME "file %02d linked"
#define REC_NEW_NAME "file %02d with a longer name"

static struct rec_file {
	char name[REC_NAMES][32];	/* "" for a name it does not have */
	int len, note;			/* bytes of data, and in REC_NOTE */
	int streams;			/* attributes "s00", "s01"... */
	unsigned char stream[REC_STREAMS];	/* and their lengths */
} rec[REC_FILES];

/* The files that use up the MFT records, three in each of 60 folders of x. */
#define REC_FILLERS 180
static bool rec_filler[REC_FILLERS];

static int rec_filler_op(ntfs_inode_t *x, int i)
{
	ntfs_inode_t *m;
	char name[16];
	int err;

	snprintf(name, sizeof(name), "%d", i % 60);
	err = ntfs_lookup(x, name, &m);
	if (err)
		return err;
	snprintf(name, sizeof(name), "%d", i / 60);
	err = rec_filler[i] ? ntfs_unlink(m, name) : ntfs_create(m, name, 0100644, NULL);
	ntfs_inode_put(m);
	if (!err)
		rec_filler[i] = !rec_filler[i];
	return err;
}

enum { REC_LINK, REC_RENAME, REC_REPLACE, REC_APPEND, REC_SET, REC_FILL, REC_OPS };
static const char *const rec_op_name[REC_OPS] = {
	"hard link", "rename", "replace", "append", "set an attribute",
	"attributes until it is full"
};

static void rec_bytes(char *buf, int seed, int len)
{
	for (int i = 0; i < len; i++)
		buf[i] = (char)('A' + (seed * 7 + i) % 26);
}

static int rec_names(int k)
{
	int n = 0;

	for (int i = 0; i < REC_NAMES; i++)
		n += rec[k].name[i][0] != 0;
	return n;
}

/* Does @f have an attribute @name of @len bytes, or none if @len is -1? */
static bool rec_attr(ntfs_inode_t *f, const char *name, int seed, int len)
{
	char want[2048], got[2048];
	size_t n = 0;
	int err = ntfs_getxattr(f, name, got, sizeof(got), &n);

	if (len < 0)
		return err == -ENOATTR;
	rec_bytes(want, seed, len);
	return !err && (int)n == len && !memcmp(got, want, n);
}

/* Is the data of @f anything but the @len bytes of rec_bytes(@seed)? */
static bool rec_differs(ntfs_inode_t *f, int seed, int len)
{
	char want[2048], got[2048];

	rec_bytes(want, seed, len);
	return ntfs_read(f, got, sizeof(got), 0) != len || memcmp(got, want, (size_t)len);
}

/* Is file @k what rec[] says, by every name it has? */
static bool rec_good(ntfs_inode_t *d, int k)
{
	char want[2048], got[2048], name[8];
	struct ntfs_attr at;
	ntfs_inode_t *f;
	bool good;

	rec_bytes(want, k, rec[k].len);
	for (int i = 0; i < REC_NAMES; i++) {
		if (!rec[k].name[i][0])
			continue;
		if (ntfs_lookup(d, rec[k].name[i], &f) != 0)
			return false;
		good = ntfs_read(f, got, sizeof(got), 0) == rec[k].len &&
			!memcmp(got, want, (size_t)rec[k].len) &&
			ntfs_getattr(f, &at) == 0 && (int)at.nlink == rec_names(k) &&
			rec_attr(f, REC_NOTE, k + 1, rec[k].note ? rec[k].note : -1);
		for (int j = 0; good && j <= rec[k].streams; j++) {
			snprintf(name, sizeof(name), "s%02d", j);
			good = rec_attr(f, name, k + j,
					j < rec[k].streams ? rec[k].stream[j] : -1);
		}
		ntfs_inode_put(f);
		if (!good)
			return false;
	}
	return true;
}

/* All files, and nothing else in @d. */
static void rec_check(const char *tag, const char *when, ntfs_inode_t *d)
{
	static const struct full_dir none;
	struct full_seen seen = { .want = &none };
	int bad = 0, first = -1, names = 0;
	uint64_t cookie = 0;
	bool eof = false;

	while (!eof && ntfs_readdir(d, &cookie, false, full_seen_cb, &seen, &eof) == 0)
		;
	for (int k = 0; k < REC_FILES; k++) {
		names += rec_names(k);
		if (!rec_good(d, k) && !bad++)
			first = k;
	}
	CHECK_MSG(bad == 0 && eof && seen.n == names,
		  "%s: %s: %d files are not what they were (first %d), %d names listed, expected %d",
		  tag, when, bad, first, seen.n, names);
}

/* Create or delete fillers until @want more MFT records are free than @none. */
static int rec_keep_free(ntfs_volume_t *vol, ntfs_inode_t *x, uint64_t none, int want)
{
	struct ntfs_volume_info info;

	for (int i = 0; ; i++) {
		int have, err;

		if (ntfs_volume_get_info(vol, &info) != 0)
			return -EIO;
		have = (int)((int64_t)info.free_mft_records - (int64_t)none);
		if (have == want)
			return 0;
		if (i == REC_FILLERS)
			return -ENOENT;
		if (rec_filler[i] == (have < want)) {
			err = rec_filler_op(x, i);
			if (err)
				return err;
		}
	}
}

/* The volume, without a free cluster or MFT record. */
static int rec_make(void)
{
	static char big[65536];
	int before = failures, bad = 0, err = 0;
	ntfs_inode_t *root, *d, *x, *f;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	uint64_t at = 0;
	char buf[1024], name[32];

	if (make_image("manynames", 4) != 0)
		return -1;
	memset(rec, 0, sizeof(rec));
	memset(rec_filler, 0, sizeof(rec_filler));
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err)
		return -1;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	bad += ntfs_mkdir(root, "d", 040755, &d) != 0;
	bad += bad || ntfs_mkdir(root, "x", 040755, &x) != 0;
	for (int i = 0; !bad && i < 60; i++) {
		snprintf(name, sizeof(name), "%d", i);
		bad += ntfs_mkdir(x, name, 040755, NULL) != 0;
	}
	for (int i = 0; !bad && i < 2 * 60; i++)
		bad += rec_filler_op(x, i) != 0;
	/* Half of the files with a note. Up to three names leave 0, 16, 32...
	 * bytes of the record. */
	for (int k = 0; !bad && k < REC_FILES; k++) {
		int names = k % 4 == 3 ? 6 : 1 + k % 4;

		rec[k].note = k / 4 % 2 ? 40 : 0;
		rec[k].len = names == 6 ? 60 + k / 8 * 90 :
			     616 - 120 * names - (rec[k].note ? 72 : 0) - k / 8 * 16;
		snprintf(rec[k].name[0], sizeof(rec[k].name[0]), "file %02d here", k);
		bad += ntfs_create(d, rec[k].name[0], 0100644, &f) != 0;
		if (bad)
			break;
		rec_bytes(buf, k, rec[k].len);
		bad += ntfs_write(f, buf, (size_t)rec[k].len, 0) != rec[k].len;
		for (int i = 1; i < names; i++) {
			snprintf(rec[k].name[i], sizeof(rec[k].name[i]), "name %d of %02d", i, k);
			bad += ntfs_link(f, d, rec[k].name[i]) != 0;
		}
		rec_bytes(buf, k + 1, rec[k].note);
		if (rec[k].note)
			bad += ntfs_setxattr(f, REC_NOTE, buf, (size_t)rec[k].note, 0) != 0;
		ntfs_inode_put(f);
	}
	/* Room in d's index for the names to come. */
	bad += bad || ntfs_create(d, "file of many names", 0100644, &f) != 0;
	for (int i = 0; !bad && i < 4 * REC_FILES; i++) {
		snprintf(name, sizeof(name), i % 2 ? REC_LINK_NAME : REC_NEW_NAME,
			 i / 2 % REC_FILES);
		bad += (i < 2 * REC_FILES ? ntfs_link(f, d, name) : ntfs_unlink(d, name)) != 0;
	}
	if (!bad)
		ntfs_inode_put(f);
	bad += bad || ntfs_unlink(d, "file of many names") != 0;
	bad += bad || ntfs_create(root, "big", 0100644, &f) != 0;
	CHECK_MSG(bad == 0, "manynames: setup failed");
	if (!bad) {
		for (size_t len = sizeof(big); len >= 512; len /= 2)
			while (ntfs_write(f, big, len, at) == (ssize_t)len)
				at += len;
		ntfs_inode_put(f);
		for (int i = 2 * 60; !err && i < REC_FILLERS; i++)
			err = rec_filler_op(x, i);
		CHECK_MSG(err == -ENOSPC, "manynames: using up the MFT records ended with %d", err);
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		CHECK_MSG(info.free_clusters == 0 && !info.read_only,
			  "manynames: %" PRIu64 " clusters free after the fill, read-only %d",
			  info.free_clusters, info.read_only);
		rec_check("manynames", "after the fill", d);
		ntfs_inode_put(d);
		ntfs_inode_put(x);
	}
	ntfs_inode_put(root);
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	check_image("manynames");
	return failures == before ? 0 : -1;
}

/* One operation on file @k; rec[] follows if it works. */
static int rec_op(int op, ntfs_inode_t *d, int k)
{
	struct rec_file *w = &rec[k], *t = &rec[(k + 17) % REC_FILES];
	char to[32], buf[1024];
	ntfs_inode_t *f;
	int err, i;
	ssize_t n;

	if (op == REC_RENAME || op == REC_REPLACE) {
		snprintf(to, sizeof(to), REC_NEW_NAME, k);
		if (op == REC_REPLACE)
			strcpy(to, t->name[0]);
		if (!w->name[0][0] || !to[0])
			return 0;
		err = ntfs_rename(d, w->name[0], d, to);
		if (!err && op == REC_REPLACE)
			t->name[0][0] = 0;
		if (!err)
			strcpy(w->name[0], to);
		return err;
	}
	err = ntfs_lookup(d, w->name[0], &f);
	if (err)
		return err;
	if (op == REC_LINK) {
		snprintf(to, sizeof(to), REC_LINK_NAME, k);
		err = ntfs_link(f, d, to);
		for (i = 0; w->name[i][0]; i++)
			;
		if (!err)
			strcpy(w->name[i], to);
	} else if (op == REC_APPEND) {
		rec_bytes(buf, k, w->len + 200);
		n = ntfs_write(f, buf + w->len, 200, (uint64_t)w->len);
		err = n < 0 ? (int)n : n == 200 ? 0 : -EIO;
		if (!err)
			w->len += 200;
	} else if (op == REC_SET) {
		rec_bytes(buf, k + 1, 90);
		err = ntfs_setxattr(f, REC_NOTE, buf, 90, 0);
		if (!err)
			w->note = 90;
	} else {
		/* Shorter and shorter, down to empty ones, until none fits. */
		static const unsigned char size[] = { 40, 24, 8, 0 };

		for (i = 0; i < 4 && w->streams < REC_STREAMS; ) {
			snprintf(to, sizeof(to), "s%02d", w->streams);
			rec_bytes(buf, k + w->streams, size[i]);
			err = ntfs_setxattr(f, to, buf, size[i], 0);
			if (!err)
				w->stream[w->streams++] = size[i];
			else if (err == -ENOSPC)
				i++;
			else
				break;
		}
	}
	ntfs_inode_put(f);
	return err;
}

static void test_full_volume_many_names(void)
{
	static struct rec_file rec0[REC_FILES];
	static bool filler0[REC_FILLERS];
	int nospc[3][REC_OPS] = { { 0 } }, added[3] = { 0 };
	uint8_t *base = NULL;
	size_t len = 0;

	skip_flushes = true;
	fault_clear();
	if (rec_make() == 0)
		base = read_whole_image(&len);
	memcpy(rec0, rec, sizeof(rec));
	memcpy(filler0, rec_filler, sizeof(rec_filler));
	for (int run = 0; base && run < 3 * REC_OPS; run++) {
		int left = run / REC_OPS, op = run % REC_OPS, err, fd;
		ntfs_inode_t *root, *d = NULL, *x = NULL;
		struct ntfs_volume_info info;
		struct ntfs_bdev *dev;
		ntfs_volume_t *vol;
		uint64_t none;
		char tag[64];

		snprintf(tag, sizeof(tag), "%s, %d MFT records free", rec_op_name[op], left);
		memcpy(rec, rec0, sizeof(rec));
		memcpy(rec_filler, filler0, sizeof(rec_filler));
		fd = open(img, O_WRONLY);
		CHECK(fd >= 0 && pwrite(fd, base, len, 0) == (ssize_t)len);
		if (fd >= 0)
			close(fd);
		err = mount_rw(&dev, &vol);
		CHECK_MSG(err == 0, "%s: mount: %d", tag, err);
		if (err)
			break;
		CHECK(ntfs_volume_root(vol, &root) == 0);
		CHECK(ntfs_lookup(root, "d", &d) == 0 && ntfs_lookup(root, "x", &x) == 0);
		/* What the driver calls free now are the reserved ones. */
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		none = info.free_mft_records;
		for (int k = 0; d && x && k < REC_FILES; k++) {
			bool good;

			err = rec_keep_free(vol, x, none, left);
			CHECK_MSG(err == 0, "%s: cannot get to that many: %d", tag, err);
			if (err)
				break;
			err = rec_op(op, d, k);
			nospc[left][op] += err == -ENOSPC;
			added[left] += rec[k].streams;
			good = rec_good(d, k) && rec_good(d, (k + 17) % REC_FILES);
			CHECK(ntfs_volume_get_info(vol, &info) == 0);
			CHECK_MSG((!err || err == -ENOSPC) && !info.read_only && good,
				  "%s: file %d (%d names): %d (%s), the volume is %s (reason "
				  "%d), the files are %s", tag, k, rec_names(k), err,
				  strerror(-err), info.read_only ? "read-only" : "writable",
				  info.ro_reason, good ? "right" : "WRONG");
			if ((err && err != -ENOSPC) || info.read_only || !good)
				break;
		}
		if (d) {
			rec_check(tag, "at the end", d);
			ntfs_inode_put(d);
		}
		if (x) ntfs_inode_put(x);
		ntfs_inode_put(root);
		CHECK_MSG(ntfs_volume_sync(vol) == 0, "%s: sync", tag);
		CHECK(ntfs_unmount(vol) == 0);
		ntfs_bdev_close(dev);
		check_image(tag);

		err = mount_rw(&dev, &vol);
		CHECK_MSG(err == 0, "%s: the next read-write mount: %d", tag, err);
		if (err)
			continue;
		CHECK(ntfs_volume_root(vol, &root) == 0);
		CHECK(ntfs_lookup(root, "d", &d) == 0);
		if (d) {
			rec_check(tag, "after a remount", d);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
		CHECK(ntfs_unmount(vol) == 0);
		ntfs_bdev_close(dev);
	}
	for (int left = 0; base && left < 3; left++) {
		printf("  %d MFT records free: %d attributes added, no space:", left, added[left]);
		for (int op = 0; op < REC_FILL; op++) {
			printf(" %s %d of %d%s", rec_op_name[op], nospc[left][op], REC_FILES,
			       op < REC_FILL - 1 ? "," : "\n");
			/* With no record left some of each must fail. One is
			 * enough for any name: it holds all that can be moved. */
			CHECK_MSG(!left ? nospc[0][op] > 0 : op > REC_REPLACE ?
				  nospc[left][op] < nospc[0][op] : nospc[left][op] == 0,
				  "%s: %d of %d without space with %d MFT records free, %d with "
				  "none", rec_op_name[op], nospc[left][op], REC_FILES, left,
				  nospc[0][op]);
		}
	}
	CHECK_MSG(!base || (added[0] && added[1] > added[0] && added[2] > added[1]),
		  "%d, %d and %d attributes added with 0, 1 and 2 MFT records free", added[0],
		  added[1], added[2]);
	free(base);
	drop_image();
	skip_flushes = false;
	printf("test_full_volume_many_names\n");
}

/* Use up every cluster, with the file @name, and with @records every MFT record. */
static void fill_up(ntfs_volume_t *vol, ntfs_inode_t *root, const char *name, bool records)
{
	static char big[65536];
	struct ntfs_volume_info info;
	ntfs_inode_t *z;
	uint64_t at = 0;

	if (ntfs_create(root, name, 0100644, &z) != 0) {
		CHECK_MSG(false, "cannot create the file that fills the volume");
		return;
	}
	for (int pass = 0; pass < 2; pass++) {
		for (size_t l = sizeof(big); l >= 4096; l /= 2)
			while (ntfs_write(z, big, l, at) == (ssize_t)l)
				at += l;
		for (int i = 0; records && !pass; i++) {
			ntfs_inode_t *f;
			char e[16];

			snprintf(e, sizeof(e), "e%d", i);
			if (ntfs_create(root, e, 0100644, &f) != 0)
				break;
			ntfs_inode_put(f);
		}
	}
	ntfs_inode_put(z);
	CHECK(ntfs_volume_sync(vol) == 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK_MSG(!info.free_clusters && !info.read_only, "%" PRIu64 " clusters free, read-only %d",
		  info.free_clusters, info.read_only);
}

/*
 * More attributes for files that have an attribute list. The list grows, and
 * without a free cluster it has to do so in the MFT record. Each file has 8
 * bytes less to spare there than the one before. With 72 bytes or more, but
 * fewer than the list needed, the driver did not make room, and tried again for
 * ever (finding 26). alarm() is for that.
 */
static void test_full_volume_attribute_list(void)
{
	enum { FILES = 45 };
	static const int more[] = { 5, 60, 100 };	/* lengths of the names */
	char data[1024], name[101];

	alarm(120);
	rec_bytes(data, 1, sizeof(data));
	skip_flushes = true;
	for (int records = 0; records < 2; records++) {
		int done = 0, nospc = 0;
		ntfs_inode_t *root, *f;
		struct ntfs_volume_info info;
		struct ntfs_bdev *dev;
		ntfs_volume_t *vol;
		bool set[FILES][3], mounted;

		fault_clear();
		if (make_image("list", 4) != 0)
			break;
		CHECK(mount_rw(&dev, &vol) == 0);
		CHECK(ntfs_volume_root(vol, &root) == 0);
		for (int i = 0; i < FILES; i++) {
			snprintf(name, sizeof(name), "f%02d", i);
			CHECK(ntfs_create(root, name, 0100644, &f) == 0);
			CHECK(ntfs_write(f, data, (size_t)(1 + 8 * i), 0) == 1 + 8 * i);
			CHECK(ntfs_setxattr(f, "one", data, 500, 0) == 0);
			CHECK(ntfs_setxattr(f, "two", data, 300, 0) == 0);
			ntfs_inode_put(f);
		}
		fill_up(vol, root, "big", records);

		/* The first pass adds the attributes, the second looks after a remount. */
		for (int pass = 0; pass < 2; pass++) {
			for (int i = 0; i < FILES; i++) {
				snprintf(name, sizeof(name), "f%02d", i);
				CHECK(ntfs_lookup(root, name, &f) == 0);
				for (int j = 0; j < 3; j++) {
					int err = 0;

					memset(name, 'a' + j, sizeof(name));
					name[more[j]] = 0;
					if (!pass) {
						err = ntfs_setxattr(f, name, data, 20, 0);
						set[i][j] = !err;
						done += !err;
						nospc += err == -ENOSPC;
					}
					CHECK(ntfs_volume_get_info(vol, &info) == 0);
					CHECK_MSG((!err || err == -ENOSPC) && !info.read_only &&
						  rec_attr(f, name, 1, set[i][j] ? 20 : -1),
						  "list: file %d, attribute %d %s: %d (%s), read-only %d",
						  i, j, pass ? "after a remount" : "added", err,
						  strerror(-err), info.read_only);
				}
				CHECK_MSG(rec_attr(f, "one", 1, 500) && rec_attr(f, "two", 1, 300) &&
					  !rec_differs(f, 1, 1 + 8 * i),
					  "list: file %d is not what it was", i);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(root);
			CHECK(ntfs_unmount(vol) == 0);
			ntfs_bdev_close(dev);
			if (pass)
				break;
			check_image("list");
			mounted = mount_rw_or_ro(&dev, &vol) == 0;
			CHECK(mounted);
			if (!mounted)
				break;
			CHECK(ntfs_volume_root(vol, &root) == 0);
		}
		CHECK_MSG(done && nospc, "%d attributes added, %d refused", done, nospc);
		printf("  list: without a cluster%s: %d attributes added, %d refused\n",
		       records ? " or MFT record" : "", done, nospc);
		drop_image();
	}
	alarm(0);
	skip_flushes = false;
	printf("test_full_volume_attribute_list\n");
}

/*
 * chmod stores the mode in two attributes, for WSL, and files from Windows have
 * neither. With room for the first only, that one stayed behind, and the next
 * chmod took it for damage and the volume read-only (finding 26). What macOS
 * sees of a mode, the read-only flag, needs no room. ntfscp makes the files,
 * since ours have both attributes from the start. Each has 8 bytes less to spare
 * in its MFT record than the one before.
 */
static void test_full_volume_mode(void)
{
	enum { FILES = 40, SIZE = 568 };
	char cp[1024], src[64], name[101], cmd[2600], data[SIZE];
	ntfs_inode_t *root, *f;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	bool mounted;
	size_t len;

	fault_clear();
	snprintf(cp, sizeof(cp), "%s", tool("NTFS_MKNTFS", "tools/.local/sbin/mkntfs"));
	len = strlen(cp);
	if (len < 6 || strcmp(cp + len - 6, "mkntfs") || make_image("mode", 4) != 0)
		return;
	memcpy(cp + len - 6, "ntfscp", 6);
	if (access(cp, X_OK) != 0) {
		fprintf(stderr, "SKIP test_full_volume_mode: no ntfscp\n");
		drop_image();
		return;
	}
	rec_bytes(data, 1, sizeof(data));
	snprintf(src, sizeof(src), "/tmp/ttntfs-mode-%d", (int)getpid());
	for (int i = 0; i < FILES; i++) {
		size_t want = (size_t)(SIZE - 8 * i);
		FILE *out = fopen(src, "wb");

		CHECK(out && fwrite(data, 1, want, out) == want);
		if (out)
			fclose(out);
		snprintf(cmd, sizeof(cmd), "'%s' -f '%s' '%s' 'w%02d%097d' >/dev/null 2>&1", cp, img, src,
			 i, 0);
		CHECK_MSG(system(cmd) == 0, "ntfscp of file %d failed", i);
	}
	unlink(src);

	CHECK(mount_rw(&dev, &vol) == 0);
	CHECK(ntfs_volume_root(vol, &root) == 0);
	fill_up(vol, root, "big", true);
	/* 0444 on the full volume; after a remount, and with room, 0644. */
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < FILES; i++) {
			struct ntfs_attr set = { .mode = pass ? 0100644 : 0100444 }, was, now;
			int err;

			if (pass && !i)
				CHECK(ntfs_unlink(root, "big") == 0);
			snprintf(name, sizeof(name), "w%02d%097d", i, 0);
			CHECK(ntfs_lookup(root, name, &f) == 0);
			CHECK(ntfs_getattr(f, &was) == 0);
			err = ntfs_setattr(f, &set, NTFS_SETATTR_MODE);
			CHECK(ntfs_getattr(f, &now) == 0);
			CHECK(ntfs_volume_get_info(vol, &info) == 0);
			CHECK_MSG(!err && !info.read_only && (was.mode & 0777) == (pass ? 0555 : 0755) &&
				  (now.mode & 0777) == (pass ? 0755 : 0555),
				  "mode: file %d, %s: %d (%s), %o, then %o, read-only %d", i,
				  pass ? "with room again" : "full", err, strerror(-err),
				  was.mode & 0777, now.mode & 0777, info.read_only);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(root);
		CHECK(ntfs_unmount(vol) == 0);
		ntfs_bdev_close(dev);
		check_image("mode");
		if (pass)
			break;
		mounted = mount_rw_or_ro(&dev, &vol) == 0;
		CHECK(mounted);
		if (!mounted)
			break;
		CHECK(ntfs_volume_root(vol, &root) == 0);
	}
	drop_image();
	printf("test_full_volume_mode\n");
}

/* Leave one cluster free, taken from the end of the file that fills the volume. */
static void small_free_one(const char *tag, ntfs_volume_t *vol, ntfs_inode_t *big, uint64_t *size)
{
	struct ntfs_volume_info info = { 0 };

	for (int i = 0; i < 20 && !info.free_clusters; i++) {
		if (i) {
			*size = *size / 512 * 512 - 512;
			CHECK(ntfs_truncate(big, *size) == 0);
		}
		CHECK(ntfs_volume_sync(vol) == 0);
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
	}
	CHECK_MSG(info.free_clusters == 1, "%s: %" PRIu64 " clusters free", tag,
		  info.free_clusters);
}

static bool small_good(ntfs_inode_t *f, int len, int note)
{
	char want[2048], got[2048];

	rec_bytes(want, 1, len);
	return ntfs_read(f, got, sizeof(got), 0) == len && !memcmp(got, want, (size_t)len) &&
		rec_attr(f, "tag", 2, 60) && rec_attr(f, REC_NOTE, 3, note ? note : -1);
}

/*
 * A small file on a volume of 512-byte clusters, one of them free (U28). Its
 * data needs two clusters to move out of the MFT record, its attribute "tag"
 * needs one. Upstream took the data for "tag" and moved it by the length of
 * that. If it was the data that was growing, upstream then went on as if it
 * were still in the record: the file lost its end, or, with a new length
 * between 936 and 960 bytes, the record was filled with zeroes. If it was
 * another attribute, the file lost its end and nothing said so. What else can
 * be moved goes first, so there are a few tries.
 */
static void test_full_volume_small_clusters(void)
{
	/* The data grows by so much, or for 0 an attribute grows. */
	static const int more[] = { 351, 380, 500, 0 };
	static char big[65536];
	char data[2048], note[1024];

	rec_bytes(data, 1, sizeof(data));
	rec_bytes(note, 3, sizeof(note));
	skip_flushes = true;
	for (size_t i = 0; i < sizeof(more) / sizeof(more[0]); i++) {
		int err, len = 514, notelen = 0, nospc = 0;
		struct ntfs_volume_info info;
		ntfs_inode_t *root, *f, *z;
		struct ntfs_bdev *dev;
		ntfs_volume_t *vol;
		uint64_t size = 0;
		char tag[32], buf[64];
		ssize_t n;

		fault_clear();
		if (make_image_opts("grow512", 4, "-c 512") != 0)
			break;
		snprintf(tag, sizeof(tag), "grow512, %s", !more[i] ? "attribute" :
			 more[i] == 351 ? "to 945" : more[i] == 380 ? "to 974" : "to 1094");
		err = mount_rw(&dev, &vol);
		CHECK(err == 0);
		if (err)
			break;
		CHECK(ntfs_volume_root(vol, &root) == 0);
		CHECK(ntfs_create(root, "small.txt", 0100644, &f) == 0);
		CHECK(ntfs_write(f, data, (size_t)len, 0) == len);
		rec_bytes(buf, 2, 60);
		CHECK(ntfs_setxattr(f, "tag", buf, 60, 0) == 0);
		CHECK(ntfs_create(root, "big", 0100644, &z) == 0);
		CHECK(ntfs_volume_sync(vol) == 0);
		for (size_t l = sizeof(big); l >= 512; l /= 2)
			while (ntfs_write(z, big, l, size) == (ssize_t)l)
				size += l;
		/* Without a free cluster it goes to an MFT record of its own. */
		for (; !more[i] && notelen < 600; notelen += 40)
			CHECK(ntfs_setxattr(f, REC_NOTE, note, (size_t)notelen + 40, 0) == 0);
		for (int step = 0; step < 5; step++) {
			bool good;

			small_free_one(tag, vol, z, &size);
			if (more[i]) {
				int add = step ? more[i] : 80;

				n = ntfs_write(f, data + len, (size_t)add, (uint64_t)len);
				err = n < 0 ? (int)n : n == add ? 0 : -EIO;
				len += err ? 0 : add;
			} else {
				err = ntfs_setxattr(f, REC_NOTE, note, 980, 0);
				notelen = err ? notelen : 980;
			}
			nospc += err == -ENOSPC;
			good = small_good(f, len, notelen);
			CHECK(ntfs_volume_get_info(vol, &info) == 0);
			CHECK_MSG((!err || err == -ENOSPC) && !info.read_only && good,
				  "%s: try %d: %d (%s), the volume is %s (reason %d), the file is "
				  "%s", tag, step, err, strerror(-err),
				  info.read_only ? "read-only" : "writable", info.ro_reason,
				  good ? "right" : "WRONG");
			if (info.read_only || !good || (step && !err))
				break;
		}
		CHECK_MSG(nospc, "%s: it grew without running out of space", tag);
		ntfs_inode_put(f);
		ntfs_inode_put(z);
		ntfs_inode_put(root);
		CHECK(ntfs_unmount(vol) == 0);
		ntfs_bdev_close(dev);
		check_image(tag);

		err = mount_rw_or_ro(&dev, &vol);
		CHECK(err == 0);
		if (err)
			break;
		CHECK(ntfs_volume_root(vol, &root) == 0);
		err = ntfs_lookup(root, "small.txt", &f);
		CHECK_MSG(err == 0, "%s: the file cannot be opened any more: %d", tag, err);
		if (!err) {
			CHECK_MSG(small_good(f, len, notelen), "%s: the file is not what it was "
				  "after a remount", tag);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(root);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		drop_image();
	}
	skip_flushes = false;
	drop_image();
	printf("test_full_volume_small_clusters\n");
}

/*
 * A new value for an attribute, with no room for it: the old value has to stay,
 * and an attribute that was not there must not appear (finding 42). It used to
 * be emptied first. Sizes from inside the MFT record to many clusters.
 */
static void test_full_volume_attribute(void)
{
	static const int size[] = { -1, 100, 600, 3000, 5000, 40000 };	/* -1 for none */
	static char big[65536], olds[40000], news[40000], got[40000];
	const int n = (int)(sizeof(size) / sizeof(size[0]));
	int nospc = 0, done = 0;
	ntfs_inode_t *root, *f, *z;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	uint64_t at = 0;
	bool mounted;
	char name[16];

	fault_clear();
	if (make_image("attribute", 4) != 0)
		return;
	rec_bytes(olds, 1, sizeof(olds));
	rec_bytes(news, 2, sizeof(news));
	CHECK(mount_rw(&dev, &vol) == 0);
	CHECK(ntfs_volume_root(vol, &root) == 0);
	for (int i = 0; i < n * n; i++) {
		snprintf(name, sizeof(name), "f%02d", i);
		CHECK(ntfs_create(root, name, 0100644, &f) == 0);
		if (size[i / n] >= 0)
			CHECK(ntfs_setxattr(f, REC_NOTE, olds, (size_t)size[i / n], 0) == 0);
		ntfs_inode_put(f);
	}
	CHECK(ntfs_create(root, "big", 0100644, &z) == 0);
	for (size_t l = sizeof(big); l >= 4096; l /= 2)
		while (ntfs_write(z, big, l, at) == (ssize_t)l)
			at += l;
	ntfs_inode_put(z);

	/* The first pass sets the new values, the second looks after a remount. */
	for (int pass = 0; pass < 2; pass++) {
		static bool set[64];

		for (int i = 0; i < n * n; i++) {
			int was = size[i / n], want = size[i % n], err = 0, have;
			size_t len = 0;

			if (want < 0)
				continue;
			snprintf(name, sizeof(name), "f%02d", i);
			CHECK(ntfs_lookup(root, name, &f) == 0);
			if (!pass) {
				err = ntfs_setxattr(f, REC_NOTE, news, (size_t)want, 0);
				set[i] = !err;
				nospc += err == -ENOSPC;
				done += !err;
			}
			have = set[i] ? want : was;
			CHECK(ntfs_volume_get_info(vol, &info) == 0);
			CHECK_MSG((!err || err == -ENOSPC) && !info.read_only,
				  "attribute of %d bytes, %d new ones: %d (%s), read-only %d", was, want,
				  err, strerror(-err), info.read_only);
			err = ntfs_getxattr(f, REC_NOTE, got, sizeof(got), &len);
			CHECK_MSG(have < 0 ? err == -ENOATTR : !err && (int)len == have &&
				  !memcmp(got, set[i] ? news : olds, len),
				  "attribute of %d bytes, %d new ones %s%s: getxattr %d, %zu bytes", was,
				  want, set[i] ? "set" : "refused", pass ? ", after a remount" : "", err,
				  len);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(root);
		CHECK(ntfs_unmount(vol) == 0);
		ntfs_bdev_close(dev);
		if (pass)
			break;
		check_image("attribute");
		mounted = mount_rw_or_ro(&dev, &vol) == 0;
		CHECK(mounted);
		if (!mounted)
			break;
		CHECK(ntfs_volume_root(vol, &root) == 0);
	}
	CHECK_MSG(nospc && done, "%d refused, %d set", nospc, done);
	printf("  attribute: %d new values set on a full volume, %d refused\n", done, nospc);
	drop_image();
	printf("test_full_volume_attribute\n");
}

/* A case that bails out early still owns an image; do not litter CI's /tmp. */
static void cleanup(void) { drop_image(); }

int main(void)
{
	atexit(cleanup);
	test_injector_is_transparent();
	test_read_fail_mount();
	test_not_ntfs_is_einval();
	test_read_fail_file_data();
	test_read_fail_lookup();
	test_read_fail_midtransfer();
	test_transient_read();
	test_write_fail_data();
	test_write_fail_sync();
	test_write_fail_midtransfer();
	test_write_fail_into_hole("holefail", NULL);
	test_write_fail_into_hole("holefail512", "-c 512");
	test_flush_fail();
	test_enospc();
	test_enospc_names();
	test_failed_create_record_reuse();
	test_failed_mapping_pairs_update();
	test_full_volume_names();
	test_full_volume_many_names();
	test_full_volume_attribute_list();
	test_full_volume_mode();
	test_full_volume_small_clusters();
	test_full_volume_attribute();
	test_short_names();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
