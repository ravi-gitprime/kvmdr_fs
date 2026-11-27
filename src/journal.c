/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Metadata transactions.
 *
 * Every metadata change is a transaction: a set of whole 4096 byte block
 * images. Commit order:
 *   1. flush the device, so file data written earlier is durable before any
 *      metadata that exposes it (ordered mode)
 *   2. write descriptor + images + commit record to this host's journal slot
 *   3. flush
 *   4. write the images in place
 *   5. flush
 * The journal slot always holds the last transaction. Replaying it is
 * idempotent, so mount replays it unconditionally if it is complete.
 */
#include <stdlib.h>
#include <string.h>

#include "kfs.h"

uint64_t kfs_journal_base(const struct kfs_super *sb, uint32_t slot)
{
	return sb->journal_off + (uint64_t)slot * sb->journal_bytes;
}

int kfs_meta_read(struct kfs_fs *fs, uint64_t off, void *out)
{
	int r;

	if (((uintptr_t)out % KFS_BLOCK) == 0) {
		r = kfs_dev_read(&fs->dev, out, KFS_BLOCK, off);
		if (r)
			return r;
	} else {
		void *b = kfs_balloc(KFS_BLOCK);
		if (!b)
			return -ENOMEM;
		r = kfs_dev_read(&fs->dev, b, KFS_BLOCK, off);
		if (!r)
			memcpy(out, b, KFS_BLOCK);
		free(b);
		if (r)
			return r;
	}
	return kfs_sealed(out) ? 0 : -EUCLEAN;
}

void kfs_txn_init(struct kfs_txn *t, struct kfs_fs *fs)
{
	memset(t, 0, sizeof(*t));
	t->fs = fs;
}

void kfs_txn_free(struct kfs_txn *t)
{
	for (unsigned i = 0; i < t->n; i++)
		free(t->b[i].buf);
	free(t->ag_delta);
	t->ag_delta = NULL;
	t->n = 0;
	t->nino = 0;
	t->nimg = 0;
}

static int txn_find(const struct kfs_txn *t, uint64_t off)
{
	for (unsigned i = 0; i < t->n; i++)
		if (t->b[i].off == off)
			return (int)i;
	return -1;
}

int kfs_txn_get(struct kfs_txn *t, uint64_t off, void **blk, int load)
{
	int i = txn_find(t, off);
	uint8_t *b;

	if (i >= 0) {
		*blk = t->b[i].buf;
		return 0;
	}
	if (t->n >= KFS_JDESC_MAX)
		return -EFBIG;
	b = kfs_balloc(KFS_BLOCK);
	if (!b)
		return -ENOMEM;
	if (load) {
		int r = kfs_meta_read(t->fs, off, b);
		if (r) {
			free(b);
			return r;
		}
	}
	t->b[t->n].off = off;
	t->b[t->n].buf = b;
	t->n++;
	*blk = b;
	return 0;
}

int kfs_txn_read(struct kfs_txn *t, uint64_t off, void *out)
{
	int i = txn_find(t, off);

	if (i >= 0) {
		memcpy(out, t->b[i].buf, KFS_BLOCK);
		return 0;
	}
	return kfs_meta_read(t->fs, off, out);
}

/* After a successful commit, bring the in-memory caches up to date. */
static void txn_apply_caches(struct kfs_txn *t)
{
	struct kfs_fs *fs = t->fs;

	if (t->ag_delta)
		for (uint32_t ag = 0; ag < fs->sb.ag_count; ag++)
			fs->ag_free[ag] = (uint64_t)((int64_t)fs->ag_free[ag] + t->ag_delta[ag]);
	for (unsigned i = 0; i < t->nino; i++) {
		uint64_t idx = t->ino[i].ino - 1;
		if (fs->ino_used[idx] != t->ino[i].used) {
			fs->ino_used[idx] = t->ino[i].used;
			if (t->ino[i].used)
				fs->free_inodes--;
			else
				fs->free_inodes++;
		}
	}
	for (unsigned i = 0; i < t->nimg; i++) {
		struct kfs_open *o = kfs_open_find(fs, t->img_ino[i]);
		int bi = txn_find(t, kfs_inode_off(&fs->sb, t->img_ino[i]));
		if (o && bi >= 0) {
			memcpy(&o->img, t->b[bi].buf, KFS_BLOCK);
			o->dirty = 0;
		}
	}
}

int kfs_txn_commit(struct kfs_txn *t)
{
	struct kfs_fs *fs = t->fs;
	struct kfs_jdesc *d;
	struct kfs_jcommit *c;
	uint8_t *j = NULL;
	uint64_t joff;
	size_t total;
	int r = 0;

	if (fs->broken) {
		r = -EIO;
		goto out;
	}
	if (t->n == 0)
		goto out;
	total = (size_t)(t->n + 2) * KFS_BLOCK;
	if (total + KFS_BLOCK > fs->sb.journal_bytes) {
		r = -EFBIG;
		goto out;
	}
	j = kfs_balloc(total);
	if (!j) {
		r = -ENOMEM;
		goto out;
	}

	r = kfs_dev_flush(&fs->dev);
	if (r)
		goto fail;

	d = (struct kfs_jdesc *)j;
	d->magic = KFS_JDESC_MAGIC;
	d->nblocks = t->n;
	d->seq = fs->seq + 1;
	memcpy(d->uuid, fs->sb.uuid, 16);
	for (unsigned i = 0; i < t->n; i++) {
		kfs_seal(t->b[i].buf);
		d->off[i] = t->b[i].off;
		memcpy(j + (size_t)(1 + i) * KFS_BLOCK, t->b[i].buf, KFS_BLOCK);
	}
	kfs_seal(d);
	c = (struct kfs_jcommit *)(j + (size_t)(t->n + 1) * KFS_BLOCK);
	c->magic = KFS_JCOMMIT_MAGIC;
	c->nblocks = t->n;
	c->seq = d->seq;
	memcpy(c->uuid, fs->sb.uuid, 16);
	c->payload_crc = kfs_crc32c(0, j, (size_t)(t->n + 1) * KFS_BLOCK);
	kfs_seal(c);

	joff = kfs_journal_base(&fs->sb, fs->slot) + KFS_BLOCK;
	if (fs->crash_point == KFS_CRASH_MID_JOURNAL) {
		size_t part = (size_t)(1 + t->n / 2) * KFS_BLOCK;
		kfs_dev_write(&fs->dev, j, part, joff);
		kfs_dev_flush(&fs->dev);
		r = -EIO;
		goto fail;
	}
	r = kfs_dev_write(&fs->dev, j, total, joff);
	if (r)
		goto fail;
	r = kfs_dev_flush(&fs->dev);
	if (r)
		goto fail;
	if (fs->crash_point == KFS_CRASH_AFTER_JOURNAL) {
		r = -EIO;
		goto fail;
	}
	for (unsigned i = 0; i < t->n; i++) {
		if (fs->crash_point == KFS_CRASH_MID_APPLY && i == t->n / 2) {
			kfs_dev_flush(&fs->dev);
			r = -EIO;
			goto fail;
		}
		r = kfs_dev_write(&fs->dev, t->b[i].buf, KFS_BLOCK, t->b[i].off);
		if (r)
			goto fail;
	}
	r = kfs_dev_flush(&fs->dev);
	if (r)
		goto fail;
	fs->seq = d->seq;
	txn_apply_caches(t);
	goto out;

fail:
	/* In-place state may be half written. The journal holds the complete
	 * transaction if step 3 finished, so a remount repairs it. Until then
	 * refuse every further change. */
	fs->broken = 1;
out:
	free(j);
	kfs_txn_free(t);
	return r;
}

int kfs_journal_replay(struct kfs_fs *fs, uint32_t slot)
{
	uint64_t base = kfs_journal_base(&fs->sb, slot);
	struct kfs_jdesc *d;
	struct kfs_jcommit *c;
	uint8_t *j = NULL, *first;
	uint32_t n;
	size_t total;
	int r;

	first = kfs_balloc(KFS_BLOCK);
	if (!first)
		return -ENOMEM;
	r = kfs_dev_read(&fs->dev, first, KFS_BLOCK, base + KFS_BLOCK);
	if (r)
		goto out;
	d = (struct kfs_jdesc *)first;
	if (!kfs_sealed(d) || d->magic != KFS_JDESC_MAGIC ||
	    memcmp(d->uuid, fs->sb.uuid, 16) != 0 || d->nblocks == 0 ||
	    d->nblocks > KFS_JDESC_MAX ||
	    (uint64_t)(d->nblocks + 3) * KFS_BLOCK > fs->sb.journal_bytes)
		goto out;   /* empty or foreign journal: nothing to replay */

	if (slot == fs->slot)
		fs->seq = d->seq;
	n = d->nblocks;
	total = (size_t)(n + 2) * KFS_BLOCK;
	j = kfs_balloc(total);
	if (!j) {
		r = -ENOMEM;
		goto out;
	}
	r = kfs_dev_read(&fs->dev, j, total, base + KFS_BLOCK);
	if (r)
		goto out;
	d = (struct kfs_jdesc *)j;
	c = (struct kfs_jcommit *)(j + (size_t)(n + 1) * KFS_BLOCK);
	if (!kfs_sealed(c) || c->magic != KFS_JCOMMIT_MAGIC || c->seq != d->seq ||
	    c->nblocks != n || memcmp(c->uuid, fs->sb.uuid, 16) != 0 ||
	    c->payload_crc != kfs_crc32c(0, j, (size_t)(n + 1) * KFS_BLOCK))
		goto out;   /* torn record: it was never applied, so skip it */

	for (uint32_t i = 0; i < n; i++) {
		uint64_t off = d->off[i];
		uint8_t *img = j + (size_t)(1 + i) * KFS_BLOCK;
		if (off % KFS_BLOCK || off < KFS_MIB || off + KFS_BLOCK > fs->sb.sb2_off ||
		    !kfs_sealed(img)) {
			r = -EUCLEAN;
			goto out;
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		r = kfs_dev_write(&fs->dev, j + (size_t)(1 + i) * KFS_BLOCK, KFS_BLOCK, d->off[i]);
		if (r)
			goto out;
	}
	r = kfs_dev_flush(&fs->dev);
out:
	free(first);
	free(j);
	return r;
}
