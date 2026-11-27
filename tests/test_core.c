/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Core tests against a file backed device. The device is filled with 0xAA
 * before formatting, so any stale data shown to a reader is detected.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kfs.h"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif

static const char *IMG = "/tmp/kvmdr_fs_test.img";
static const uint64_t IMG_BYTES = 512ull * 1024 * 1024;
static unsigned MNT = 0;
static int failures, checks;
static uint64_t AU;

#define CHECK(c) do { checks++; if (!(c)) { \
	fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; return; } } while (0)
#define EQ(expr, want) do { long long _r = (long long)(expr), _w = (long long)(want); checks++; \
	if (_r != _w) { fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", \
	__FILE__, __LINE__, #expr, _r, _w); failures++; return; } } while (0)

static uint8_t pat(uint64_t seed, uint64_t p)
{
	uint64_t x = (p + 1) * 0x9E3779B97F4A7C15ull ^ (seed * 0xD1B54A32D192ED03ull);
	x ^= x >> 29;
	x *= 0xBF58476D1CE4E5B9ull;
	return (uint8_t)(x >> 56);
}

static uint64_t rng_state = 0x1234567;
static uint64_t rnd(uint64_t n)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return n ? rng_state % n : rng_state;
}

static void fresh(void)
{
	struct kfs_mkfs_opts o;
	uint8_t *b = malloc(KFS_MIB);
	int fd = open(IMG, O_RDWR | O_CREAT | O_TRUNC, 0600);

	memset(b, 0xAA, KFS_MIB);
	for (uint64_t off = 0; off < IMG_BYTES; off += KFS_MIB)
		if (pwrite(fd, b, KFS_MIB, (off_t)off) != (ssize_t)KFS_MIB)
			abort();
	close(fd);
	free(b);
	memset(&o, 0, sizeof(o));
	o.max_hosts = 2;
	o.journal_bytes = 8 * KFS_MIB;
	o.ag_aus = 64;
	o.n_inodes = 8192;
	o.force = 1;
	o.nodirect = (MNT & KFS_MNT_NODIRECT) != 0;
	if (kfs_mkfs(IMG, &o, NULL) != 0)
		abort();
}

static struct kfs_fs *mnt(void)
{
	struct kfs_fs *fs = NULL;
	int r = kfs_mount(IMG, MNT, &fs);

	if (r) {
		fprintf(stderr, "mount failed: %s\n", strerror(-r));
		abort();
	}
	AU = fs->sb.au_bytes;
	return fs;
}

static int fsck_clean(void)
{
	int r = kfs_fsck(IMG, MNT, stderr);
	return r == 0;
}

static uint64_t bfree(struct kfs_fs *fs)
{
	struct statvfs st;
	kfs_statfs(fs, &st);
	return st.f_bfree;
}

static uint64_t mkfile(struct kfs_fs *fs, uint64_t dir, const char *name)
{
	struct kfs_stat st;
	if (kfs_create(fs, dir, name, 0644, 0, 0, &st) != 0)
		return 0;
	return st.ino;
}

static int write_pat(struct kfs_fs *fs, uint64_t ino, uint64_t seed, uint64_t off,
		     uint64_t len, uint64_t chunk)
{
	uint8_t *b = malloc(chunk);
	int rc = 0;

	for (uint64_t p = off; p < off + len;) {
		uint64_t n = off + len - p < chunk ? off + len - p : chunk;
		for (uint64_t i = 0; i < n; i++)
			b[i] = pat(seed, p + i);
		if (kfs_write(fs, ino, b, n, p) != (int64_t)n) {
			rc = -1;
			break;
		}
		p += n;
	}
	free(b);
	return rc;
}

/* Returns the number of mismatching bytes (or -1 on read error). */
static int64_t verify_pat(struct kfs_fs *fs, uint64_t ino, uint64_t seed, uint64_t off,
			  uint64_t len)
{
	uint8_t *b = malloc(len ? len : 1);
	int64_t bad = 0;

	if (kfs_read(fs, ino, b, len, off) != (int64_t)len) {
		free(b);
		return -1;
	}
	for (uint64_t i = 0; i < len; i++)
		if (b[i] != pat(seed, off + i))
			bad++;
	free(b);
	return bad;
}

static int64_t verify_buf(struct kfs_fs *fs, uint64_t ino, const uint8_t *want, uint64_t len)
{
	uint8_t *b = malloc(len ? len : 1);
	int64_t bad = 0, r = kfs_read(fs, ino, b, len, 0);

	if (r != (int64_t)len) {
		free(b);
		return -1 - (r < 0 ? 0 : r);
	}
	for (uint64_t i = 0; i < len; i++)
		if (b[i] != want[i])
			bad++;
	free(b);
	return bad;
}

/* ------------------------------------------------------------------ */
static void t_basic(void)
{
	struct kfs_fs *fs;
	struct kfs_stat st;
	struct statvfs sv;
	uint64_t ino, len = 5 * KFS_MIB + 123;

	fresh();
	fs = mnt();
	kfs_statfs(fs, &sv);
	EQ(sv.f_blocks, fs->sb.total_aus - fs->sb.ag_count);
	EQ(sv.f_bfree, sv.f_blocks);
	ino = mkfile(fs, KFS_ROOT_INO, "a");
	CHECK(ino > 1);
	EQ(bfree(fs), sv.f_blocks - 1);   /* the root directory's first block */
	EQ(kfs_open(fs, ino), 0);
	EQ(write_pat(fs, ino, 1, 0, len, 65536 + 17), 0);
	EQ(verify_pat(fs, ino, 1, 0, len), 0);
	EQ(kfs_getattr(fs, ino, &st), 0);
	EQ(st.size, len);
	EQ(kfs_release(fs, ino), 0);
	EQ(bfree(fs), sv.f_blocks - 7);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	fs = mnt();
	EQ(kfs_lookup(fs, KFS_ROOT_INO, "a", &st), 0);
	EQ(st.size, len);
	EQ(verify_pat(fs, st.ino, 1, 0, len), 0);
	EQ(kfs_unmount(fs), 0);
}

/* Random unaligned writes checked against an in-memory shadow copy. */
static void t_random_writes(void)
{
	const uint64_t span = 9 * KFS_MIB;
	uint8_t *shadow = calloc(1, span), *b = malloc(400000);
	uint64_t ino, size = 0;
	struct kfs_fs *fs;
	struct kfs_stat st;

	fresh();
	fs = mnt();
	ino = mkfile(fs, KFS_ROOT_INO, "r");
	EQ(kfs_open(fs, ino), 0);
	for (int i = 0; i < 400; i++) {
		uint64_t len = 1 + rnd(i % 10 == 0 ? 400000 : 9000);
		uint64_t off = rnd(span - len);
		if (i % 7 == 0)
			off &= ~(uint64_t)4095;
		for (uint64_t k = 0; k < len; k++)
			b[k] = shadow[off + k] = (uint8_t)rnd(256);
		EQ(kfs_write(fs, ino, b, len, off), (int64_t)len);
		if (off + len > size)
			size = off + len;
		if (i % 50 == 0)
			EQ(kfs_fsync(fs, ino), 0);
	}
	EQ(kfs_getattr(fs, ino, &st), 0);
	EQ(st.size, size);
	EQ(verify_buf(fs, ino, shadow, size), 0);
	EQ(kfs_release(fs, ino), 0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	fs = mnt();
	EQ(verify_buf(fs, ino, shadow, size), 0);
	EQ(kfs_unmount(fs), 0);
	free(shadow);
	free(b);
}

/* Holes, valid data length and truncation never expose old bytes. */
static void t_sparse_vdl(void)
{
	struct kfs_fs *fs;
	struct kfs_stat st, set;
	uint64_t ino, before;
	uint8_t *z = calloc(1, 12 * KFS_MIB), *b = malloc(12 * KFS_MIB);

	fresh();
	fs = mnt();
	ino = mkfile(fs, KFS_ROOT_INO, "s");
	before = bfree(fs);
	EQ(kfs_open(fs, ino), 0);
	EQ(write_pat(fs, ino, 7, 0, 4096, 4096), 0);
	EQ(write_pat(fs, ino, 7, 10 * KFS_MIB + 7, 5000, 5000), 0);
	EQ(bfree(fs), before - 2);
	EQ(kfs_read(fs, ino, b, 10 * KFS_MIB + 5007, 0), 10 * KFS_MIB + 5007);
	EQ(memcmp(b + 4096, z, 10 * KFS_MIB + 7 - 4096), 0);
	EQ(verify_pat(fs, ino, 7, 0, 4096), 0);
	EQ(verify_pat(fs, ino, 7, 10 * KFS_MIB + 7, 5000), 0);

	/* write inside an allocated AU, far beyond the valid data length */
	EQ(write_pat(fs, ino, 8, 10 * KFS_MIB + 600000, 100, 100), 0);
	EQ(kfs_read(fs, ino, b, 600000 - 5007, 10 * KFS_MIB + 5007), 600000 - 5007);
	EQ(memcmp(b, z, 600000 - 5007), 0);

	/* shrink, then grow: the old tail must read as zero */
	EQ(write_pat(fs, ino, 9, 0, 900000, 65536), 0);
	memset(&set, 0, sizeof(set));
	set.size = 5000;
	EQ(kfs_setattr(fs, ino, KFS_SET_SIZE, &set, &st), 0);
	EQ(st.size, 5000);
	EQ(bfree(fs), before - 1);
	set.size = 3 * KFS_MIB;
	EQ(kfs_setattr(fs, ino, KFS_SET_SIZE, &set, &st), 0);
	EQ(verify_pat(fs, ino, 9, 0, 5000), 0);
	EQ(kfs_read(fs, ino, b, 3 * KFS_MIB - 5000, 5000), 3 * KFS_MIB - 5000);
	EQ(memcmp(b, z, 3 * KFS_MIB - 5000), 0);
	/* write in a new AU past the gap */
	EQ(write_pat(fs, ino, 10, 2 * KFS_MIB + 3, 10, 10), 0);
	EQ(kfs_read(fs, ino, b, 2 * KFS_MIB + 3 - 5000, 5000), 2 * KFS_MIB + 3 - 5000);
	EQ(memcmp(b, z, 2 * KFS_MIB + 3 - 5000), 0);
	EQ(kfs_release(fs, ino), 0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	fs = mnt();
	EQ(kfs_read(fs, ino, b, 3 * KFS_MIB - 5000, 5000), 3 * KFS_MIB - 5000);
	for (uint64_t i = 0; i < 3 * KFS_MIB - 5000; i++) {
		uint64_t p = 5000 + i;
		uint8_t want = (p >= 2 * KFS_MIB + 3 && p < 2 * KFS_MIB + 13) ? pat(10, p) : 0;
		if (b[i] != want) {
			EQ(b[i], want);
		}
	}
	EQ(kfs_unmount(fs), 0);
	free(z);
	free(b);
}

struct names {
	char seen[4096][32];
	int n;
	int limit;   /* entries accepted per readdir call, 0 = unlimited */
	int taken;
	uint64_t next;
};

static int collect(void *ctx, const char *name, uint64_t ino, uint32_t mode, uint64_t next)
{
	struct names *nm = ctx;
	(void)ino;
	(void)mode;
	if (nm->limit && nm->taken == nm->limit)
		return 1;
	snprintf(nm->seen[nm->n++], sizeof(nm->seen[0]), "%s", name);
	nm->taken++;
	nm->next = next;
	return 0;
}

static int has(const struct names *nm, const char *name)
{
	int c = 0;
	for (int i = 0; i < nm->n; i++)
		if (strcmp(nm->seen[i], name) == 0)
			c++;
	return c;
}

static void t_dirs(void)
{
	static struct names nm;
	struct kfs_fs *fs;
	struct kfs_stat d1, d2, st;
	char name[300];

	fresh();
	fs = mnt();
	EQ(kfs_mkdir(fs, KFS_ROOT_INO, "d1", 0755, 0, 0, &d1), 0);
	EQ(kfs_mkdir(fs, d1.ino, "d2", 0700, 0, 0, &d2), 0);
	EQ(kfs_mkdir(fs, KFS_ROOT_INO, "d1", 0755, 0, 0, &st), -EEXIST);
	EQ(kfs_create(fs, d1.ino, ".", 0644, 0, 0, &st), -EEXIST);
	memset(name, 'x', 256);
	name[256] = 0;
	EQ(kfs_create(fs, d1.ino, name, 0644, 0, 0, &st), -ENAMETOOLONG);
	name[255] = 0;
	CHECK(mkfile(fs, d1.ino, name) != 0);
	for (int i = 0; i < 300; i++) {
		snprintf(name, sizeof(name), "f%03d", i);
		CHECK(mkfile(fs, d1.ino, name) != 0);
	}
	EQ(kfs_create(fs, d1.ino, "f007", 0644, 0, 0, &st), -EEXIST);
	EQ(kfs_lookup(fs, d1.ino, "f123", &st), 0);
	EQ(kfs_lookup(fs, d1.ino, "nope", &st), -ENOENT);
	EQ(kfs_lookup(fs, d2.ino, "..", &st), 0);
	EQ(st.ino, d1.ino);

	/* readdir, resumed three entries at a time */
	memset(&nm, 0, sizeof(nm));
	nm.limit = 3;
	for (uint64_t off = 0;;) {
		int before = nm.n;
		nm.taken = 0;
		EQ(kfs_readdir(fs, d1.ino, off, collect, &nm), 0);
		if (nm.n == before)
			break;
		off = nm.next;
	}
	EQ(nm.n, 300 + 1 + 1 + 2);
	EQ(has(&nm, "."), 1);
	EQ(has(&nm, ".."), 1);
	EQ(has(&nm, "d2"), 1);
	EQ(has(&nm, "f000"), 1);
	EQ(has(&nm, "f299"), 1);

	for (int i = 0; i < 300; i += 2) {
		snprintf(name, sizeof(name), "f%03d", i);
		EQ(kfs_unlink(fs, d1.ino, name), 0);
	}
	EQ(kfs_unlink(fs, d1.ino, "f000"), -ENOENT);
	EQ(kfs_unlink(fs, KFS_ROOT_INO, "d1"), -EISDIR);
	for (int i = 0; i < 150; i++) {
		snprintf(name, sizeof(name), "g%03d", i);
		CHECK(mkfile(fs, d1.ino, name) != 0);
	}
	memset(&nm, 0, sizeof(nm));
	EQ(kfs_readdir(fs, d1.ino, 0, collect, &nm), 0);
	EQ(nm.n, 150 + 150 + 1 + 1 + 2);
	EQ(has(&nm, "f001"), 1);
	EQ(has(&nm, "f002"), 0);
	EQ(has(&nm, "g149"), 1);
	EQ(kfs_rmdir(fs, KFS_ROOT_INO, "d1"), -ENOTEMPTY);
	EQ(kfs_rmdir(fs, d1.ino, "d2"), 0);
	EQ(kfs_rmdir(fs, d1.ino, "d2"), -ENOENT);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
}

static void t_rename(void)
{
	struct kfs_fs *fs;
	struct kfs_stat a, b, x, y, st;
	uint64_t fa, fb, free0;

	fresh();
	fs = mnt();
	EQ(kfs_mkdir(fs, KFS_ROOT_INO, "a", 0755, 0, 0, &a), 0);
	EQ(kfs_mkdir(fs, a.ino, "b", 0755, 0, 0, &b), 0);
	EQ(kfs_mkdir(fs, KFS_ROOT_INO, "x", 0755, 0, 0, &x), 0);
	EQ(kfs_mkdir(fs, x.ino, "y", 0755, 0, 0, &y), 0);
	fa = mkfile(fs, a.ino, "fa");
	fb = mkfile(fs, a.ino, "fb");
	EQ(kfs_open(fs, fa), 0);
	EQ(write_pat(fs, fa, 3, 0, 3 * KFS_MIB, 1 << 20), 0);
	EQ(kfs_release(fs, fa), 0);
	EQ(kfs_open(fs, fb), 0);
	EQ(write_pat(fs, fb, 4, 0, 2 * KFS_MIB, 1 << 20), 0);
	EQ(kfs_release(fs, fb), 0);
	free0 = bfree(fs);

	EQ(kfs_rename(fs, a.ino, "fa", a.ino, "fa2", 0), 0);
	EQ(kfs_lookup(fs, a.ino, "fa", &st), -ENOENT);
	EQ(kfs_lookup(fs, a.ino, "fa2", &st), 0);
	EQ(kfs_rename(fs, a.ino, "fa2", x.ino, "moved", 0), 0);
	EQ(kfs_lookup(fs, x.ino, "moved", &st), 0);
	EQ(verify_pat(fs, st.ino, 3, 0, 3 * KFS_MIB), 0);
	/* replace fb: its 2 AUs come back */
	EQ(kfs_rename(fs, x.ino, "moved", a.ino, "fb", RENAME_NOREPLACE), -EEXIST);
	EQ(kfs_rename(fs, x.ino, "moved", a.ino, "fb", 0), 0);
	EQ(bfree(fs), free0 + 2);
	EQ(kfs_lookup(fs, a.ino, "fb", &st), 0);
	EQ(st.ino, fa);
	/* directory moves */
	EQ(kfs_rename(fs, KFS_ROOT_INO, "a", b.ino, "loop", 0), -EINVAL);
	EQ(kfs_rename(fs, KFS_ROOT_INO, "a", a.ino, "self", 0), -EINVAL);
	EQ(kfs_rename(fs, a.ino, "b", x.ino, "b", 0), 0);
	EQ(kfs_lookup(fs, x.ino, "b", &st), 0);
	EQ(kfs_lookup(fs, b.ino, "..", &st), 0);
	EQ(st.ino, x.ino);
	EQ(kfs_rename(fs, x.ino, "b", KFS_ROOT_INO, "x", 0), -ENOTEMPTY);
	EQ(kfs_rename(fs, a.ino, "fb", x.ino, "y", 0), -EISDIR);
	EQ(kfs_rename(fs, x.ino, "y", a.ino, "fb", 0), -ENOTDIR);
	EQ(kfs_rename(fs, x.ino, "y", x.ino, "b", 0), 0);   /* over an empty dir */
	EQ(kfs_lookup(fs, x.ino, "y", &st), -ENOENT);
	EQ(kfs_rename(fs, a.ino, "fb", a.ino, "fb", 0), 0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
}

static void t_unlink_open(void)
{
	struct kfs_fs *fs;
	struct kfs_stat st;
	uint64_t ino, free0;

	fresh();
	fs = mnt();
	ino = mkfile(fs, KFS_ROOT_INO, "u");
	free0 = bfree(fs);
	EQ(kfs_open(fs, ino), 0);
	EQ(write_pat(fs, ino, 5, 0, 3 * KFS_MIB, 1 << 20), 0);
	EQ(kfs_unlink(fs, KFS_ROOT_INO, "u"), 0);
	EQ(kfs_lookup(fs, KFS_ROOT_INO, "u", &st), -ENOENT);
	EQ(verify_pat(fs, ino, 5, 0, 3 * KFS_MIB), 0);
	EQ(bfree(fs), free0 - 3);
	EQ(kfs_release(fs, ino), 0);
	EQ(bfree(fs), free0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());

	/* host dies with an unlinked file open: mount frees it */
	fs = mnt();
	ino = mkfile(fs, KFS_ROOT_INO, "u2");
	EQ(kfs_open(fs, ino), 0);
	EQ(write_pat(fs, ino, 5, 0, 2 * KFS_MIB, 1 << 20), 0);
	EQ(kfs_unlink(fs, KFS_ROOT_INO, "u2"), 0);
	kfs_abandon(fs);
	CHECK(kfs_fsck(IMG, MNT, NULL) == 1);   /* the orphan */
	fs = mnt();
	EQ(bfree(fs), free0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
}

static void t_enospc(void)
{
	struct kfs_fs *fs;
	uint64_t ino, free0, off = 0;
	uint8_t *b = malloc(KFS_MIB);
	int64_t r = 0;

	fresh();
	fs = mnt();
	memset(b, 0x5A, KFS_MIB);
	ino = mkfile(fs, KFS_ROOT_INO, "big");
	free0 = bfree(fs);
	EQ(kfs_open(fs, ino), 0);
	for (;;) {
		r = kfs_write(fs, ino, b, KFS_MIB, off);
		if (r != (int64_t)KFS_MIB)
			break;
		off += KFS_MIB;
	}
	EQ(r, -ENOSPC);
	EQ(off, free0 * AU);
	EQ(bfree(fs), 0);
	EQ(kfs_release(fs, ino), 0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	fs = mnt();
	EQ(kfs_unlink(fs, KFS_ROOT_INO, "big"), 0);
	EQ(bfree(fs), free0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	free(b);
}

static void t_fragment(void)
{
	struct kfs_fs *fs;
	uint64_t a, b;
	int64_t r = 0;
	int i;

	fresh();
	fs = mnt();
	a = mkfile(fs, KFS_ROOT_INO, "fa");
	b = mkfile(fs, KFS_ROOT_INO, "fb");
	EQ(kfs_open(fs, a), 0);
	EQ(kfs_open(fs, b), 0);
	for (i = 0; i < 230; i++) {
		r = write_pat(fs, a, 11, (uint64_t)i * AU, AU, AU);
		if (r)
			break;
		EQ(write_pat(fs, b, 12, (uint64_t)i * AU, AU, AU), 0);
	}
	/* a cannot hold more than KFS_INLINE_EXTENTS separate runs */
	CHECK(i >= 150 && i <= (int)KFS_INLINE_EXTENTS + 8);
	EQ(kfs_write(fs, a, "x", 1, (uint64_t)i * AU), -EFBIG);
	EQ(verify_pat(fs, a, 11, 0, (uint64_t)i * AU), 0);
	EQ(verify_pat(fs, b, 12, 0, (uint64_t)i * AU), 0);
	EQ(kfs_release(fs, a), 0);
	EQ(kfs_release(fs, b), 0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
}

/* A big file crosses allocation groups; extents split at group edges. */
static void t_multi_ag(void)
{
	struct kfs_fs *fs;
	uint64_t ino, len = 300 * KFS_MIB + 77;

	fresh();
	fs = mnt();
	CHECK(fs->sb.ag_count >= 6);
	ino = mkfile(fs, KFS_ROOT_INO, "huge");
	EQ(kfs_open(fs, ino), 0);
	EQ(write_pat(fs, ino, 21, 0, len, 3 * KFS_MIB + 5), 0);
	EQ(kfs_release(fs, ino), 0);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	fs = mnt();
	EQ(verify_pat(fs, ino, 21, 0, len), 0);
	EQ(kfs_unmount(fs), 0);
}

/* Random operations on several files, each checked against a shadow copy
 * after every step, with remounts in between. */
static void t_model(void)
{
	enum { NF = 3 };
	const uint64_t span = 3 * KFS_MIB;
	struct kfs_fs *fs;
	uint8_t *shadow[NF], *b = malloc(span + 70000), *rb = malloc(span + 70000);
	uint64_t ino[NF], size[NF];
	char name[16];

	fresh();
	fs = mnt();
	for (int f = 0; f < NF; f++) {
		snprintf(name, sizeof(name), "m%d", f);
		ino[f] = mkfile(fs, KFS_ROOT_INO, name);
		CHECK(ino[f] != 0);
		EQ(kfs_open(fs, ino[f]), 0);
		shadow[f] = calloc(1, span + 70000);
		size[f] = 0;
	}
	for (int step = 0; step < 700; step++) {
		int f = (int)rnd(NF), op = (int)rnd(100);
		if (op < 62) {
			uint64_t len = 1 + rnd(op < 6 ? 65536 : 9000), off = rnd(span);
			if (op % 5 == 0)
				off &= ~(uint64_t)4095;
			for (uint64_t k = 0; k < len; k++)
				b[k] = shadow[f][off + k] = (uint8_t)(1 + rnd(255));
			EQ(kfs_write(fs, ino[f], b, len, off), (int64_t)len);
			if (off + len > size[f])
				size[f] = off + len;
		} else if (op < 80) {
			struct kfs_stat a, out;
			uint64_t ns = rnd(span);
			memset(&a, 0, sizeof(a));
			a.size = ns;
			EQ(kfs_setattr(fs, ino[f], KFS_SET_SIZE, &a, &out), 0);
			if (ns < size[f])
				memset(shadow[f] + ns, 0, size[f] - ns);
			size[f] = ns;
		} else if (op < 88) {
			EQ(kfs_fsync(fs, ino[f]), 0);
		} else if (op < 94) {
			EQ(kfs_release(fs, ino[f]), 0);
			EQ(kfs_open(fs, ino[f]), 0);
		} else {
			for (int g = 0; g < NF; g++)
				EQ(kfs_release(fs, ino[g]), 0);
			EQ(kfs_unmount(fs), 0);
			CHECK(kfs_fsck(IMG, MNT, NULL) == 0);
			fs = mnt();
			for (int g = 0; g < NF; g++) {
				struct kfs_stat st;
				EQ(kfs_open(fs, ino[g]), 0);
				EQ(kfs_getattr(fs, ino[g], &st), 0);
				EQ(st.size, size[g]);
				EQ(verify_buf(fs, ino[g], shadow[g], size[g]), 0);
			}
		}
		EQ(kfs_read(fs, ino[f], rb, size[f] + 100, 0), (int64_t)size[f]);
		EQ(memcmp(rb, shadow[f], size[f]), 0);
	}
	for (int f = 0; f < NF; f++) {
		EQ(kfs_release(fs, ino[f]), 0);
		free(shadow[f]);
	}
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	free(b);
	free(rb);
}

static void crash_case(int point, const char *name, int expect_present)
{
	struct kfs_fs *fs;
	struct kfs_stat st;

	fs = mnt();
	fs->crash_point = point;
	EQ(kfs_mkdir(fs, KFS_ROOT_INO, name, 0755, 0, 0, &st), -EIO);
	EQ(kfs_mkdir(fs, KFS_ROOT_INO, "after", 0755, 0, 0, &st), -EIO);  /* broken */
	kfs_abandon(fs);
	fs = mnt();
	EQ(kfs_lookup(fs, KFS_ROOT_INO, name, &st), expect_present ? 0 : -ENOENT);
	EQ(kfs_lookup(fs, KFS_ROOT_INO, "after", &st), -ENOENT);
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
}

static void t_crash(void)
{
	struct kfs_fs *fs;
	struct kfs_stat st;
	uint64_t ino, free0;

	fresh();
	fs = mnt();
	for (int i = 0; i < 20; i++) {   /* fill root's first block so mkdir needs more */
		char n[16];
		snprintf(n, sizeof(n), "pad%d", i);
		CHECK(mkfile(fs, KFS_ROOT_INO, n) != 0);
	}
	EQ(kfs_unmount(fs), 0);
	crash_case(KFS_CRASH_AFTER_JOURNAL, "c1", 1);
	crash_case(KFS_CRASH_MID_APPLY, "c2", 1);
	crash_case(KFS_CRASH_MID_JOURNAL, "c3", 0);

	/* crash while allocating for a write */
	fs = mnt();
	free0 = bfree(fs);
	ino = mkfile(fs, KFS_ROOT_INO, "w");
	EQ(kfs_open(fs, ino), 0);
	EQ(write_pat(fs, ino, 31, 0, 2 * KFS_MIB, 1 << 20), 0);
	EQ(kfs_fsync(fs, ino), 0);
	fs->crash_point = KFS_CRASH_MID_APPLY;
	CHECK(kfs_write(fs, ino, "zz", 2, 5 * KFS_MIB) == -EIO);
	kfs_abandon(fs);
	fs = mnt();
	EQ(kfs_getattr(fs, ino, &st), 0);
	EQ(st.size, 2 * KFS_MIB);
	EQ(verify_pat(fs, ino, 31, 0, 2 * KFS_MIB), 0);
	EQ(bfree(fs), free0 - 3);   /* the third AU was allocated and is owned */
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
}

static void t_fsck_detects(void)
{
	struct kfs_fs *fs;
	uint64_t ino, off;
	uint8_t b;
	int fd;

	fresh();
	fs = mnt();
	ino = mkfile(fs, KFS_ROOT_INO, "victim");
	CHECK(mkfile(fs, KFS_ROOT_INO, "other") != 0);   /* victim leaves the journal */
	off = kfs_inode_off(&fs->sb, ino) + 100;
	EQ(kfs_unmount(fs), 0);
	CHECK(fsck_clean());
	fd = open(IMG, O_RDWR);
	CHECK(fd >= 0);
	CHECK(pread(fd, &b, 1, (off_t)off) == 1);
	b ^= 0x40;
	CHECK(pwrite(fd, &b, 1, (off_t)off) == 1);
	fsync(fd);
	close(fd);
	CHECK(kfs_fsck(IMG, MNT, NULL) >= 1);
	fs = NULL;
	EQ(kfs_mount(IMG, MNT, &fs), -EUCLEAN);
}

int main(int argc, char **argv)
{
	struct {
		const char *name;
		void (*fn)(void);
	} tests[] = {
		{ "basic", t_basic },
		{ "random_writes", t_random_writes },
		{ "sparse_vdl", t_sparse_vdl },
		{ "dirs", t_dirs },
		{ "rename", t_rename },
		{ "unlink_open", t_unlink_open },
		{ "enospc", t_enospc },
		{ "fragment", t_fragment },
		{ "multi_ag", t_multi_ag },
		{ "model", t_model },
		{ "crash", t_crash },
		{ "fsck_detects", t_fsck_detects },
	};

	if (argc > 1 && strcmp(argv[1], "--no-direct") == 0)
		MNT = KFS_MNT_NODIRECT;
	if (getenv("KFS_TEST_SEED"))
		rng_state = strtoull(getenv("KFS_TEST_SEED"), NULL, 0) | 1;
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		int f = failures;
		tests[i].fn();
		printf("%-14s %s\n", tests[i].name, failures == f ? "ok" : "FAILED");
		fflush(stdout);
	}
	unlink(IMG);
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
