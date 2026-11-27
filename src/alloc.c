/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Allocation groups: free space bitmaps and allocation of AU runs. */
#include <stdlib.h>
#include <string.h>

#include "kfs.h"

static inline int bm_test(const uint8_t *bm, uint64_t bit)
{
	return (bm[bit >> 3] >> (bit & 7)) & 1;
}
static inline void bm_set(uint8_t *bm, uint64_t bit)
{
	bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
}
static inline void bm_clear(uint8_t *bm, uint64_t bit)
{
	bm[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
}

static int delta_init(struct kfs_txn *t)
{
	if (!t->ag_delta) {
		t->ag_delta = calloc(t->fs->sb.ag_count, sizeof(int64_t));
		if (!t->ag_delta)
			return -ENOMEM;
	}
	return 0;
}

static int ag_adjust(struct kfs_txn *t, uint32_t ag, int64_t delta)
{
	struct kfs_aghdr *h;
	int r = kfs_txn_get(t, kfs_ag_hdr_off(&t->fs->sb, ag), (void **)&h, 1);

	if (r)
		return r;
	if (h->magic != KFS_AG_MAGIC || h->ag != ag)
		return -EUCLEAN;
	if (delta < 0 && h->free_aus < (uint64_t)(-delta))
		return -EUCLEAN;
	h->free_aus = (uint64_t)((int64_t)h->free_aus + delta);
	t->ag_delta[ag] += delta;
	return 0;
}

/* First free AU at or after local index `from` in allocation group `ag`.
 * Returns the local index, -ENOSPC if none, or another negative errno. */
static int64_t ag_find_free(struct kfs_txn *t, uint32_t ag, uint64_t from, uint8_t *buf)
{
	const struct kfs_super *sb = &t->fs->sb;
	uint64_t len = kfs_ag_len(sb, ag);
	uint64_t blk = UINT64_MAX;

	for (uint64_t i = from; i < len; i++) {
		uint64_t b = i / KFS_BITS_PER_BMBLOCK, bit = i % KFS_BITS_PER_BMBLOCK;
		if (b != blk) {
			int r = kfs_txn_read(t, kfs_ag_bm_off(sb, ag, b), buf);
			if (r)
				return r;
			blk = b;
		}
		if ((bit & 7) == 0 && buf[bit >> 3] == 0xff && i + 8 <= len) {
			i += 7;
			continue;
		}
		if (!bm_test(buf, bit))
			return (int64_t)i;
	}
	return -ENOSPC;
}

int64_t kfs_alloc_run(struct kfs_txn *t, uint64_t hint, uint64_t want, uint64_t *start)
{
	struct kfs_fs *fs = t->fs;
	const struct kfs_super *sb = &fs->sb;
	uint8_t *buf;
	uint32_t ag0;
	int r;

	if (want == 0)
		return -EINVAL;
	r = delta_init(t);
	if (r)
		return r;
	buf = kfs_balloc(KFS_BLOCK);
	if (!buf)
		return -ENOMEM;
	if (hint >= sb->total_aus)
		hint = 0;
	ag0 = (uint32_t)(hint / sb->ag_aus);

	/* Walk every AG once from the hint, then the start of the hint's AG. */
	for (uint32_t k = 0; k <= sb->ag_count; k++) {
		uint32_t ag = (ag0 + k) % sb->ag_count;
		uint64_t len = kfs_ag_len(sb, ag), base = kfs_ag_start(sb, ag);
		uint64_t from = 0, count = 0, blk = UINT64_MAX;
		int64_t found;

		if ((int64_t)fs->ag_free[ag] + t->ag_delta[ag] <= 0)
			continue;
		if (k == 0)
			from = hint - base;
		found = ag_find_free(t, ag, from, buf);
		if (found == -ENOSPC)
			continue;
		if (found < 0) {
			free(buf);
			return found;
		}
		/* Extend the run and mark it used. */
		for (uint64_t i = (uint64_t)found; i < len && count < want; i++) {
			uint64_t b = i / KFS_BITS_PER_BMBLOCK, bit = i % KFS_BITS_PER_BMBLOCK;
			uint8_t *bm;
			if (b != blk) {
				r = kfs_txn_read(t, kfs_ag_bm_off(sb, ag, b), buf);
				if (r) {
					free(buf);
					return r;
				}
				blk = b;
			}
			if (bm_test(buf, bit))
				break;
			r = kfs_txn_get(t, kfs_ag_bm_off(sb, ag, b), (void **)&bm, 1);
			if (r) {
				free(buf);
				return r;
			}
			bm_set(bm, bit);
			bm_set(buf, bit);
			count++;
		}
		free(buf);
		r = ag_adjust(t, ag, -(int64_t)count);
		if (r)
			return r;
		*start = base + (uint64_t)found;
		return (int64_t)count;
	}
	free(buf);
	return -ENOSPC;
}

int kfs_free_run(struct kfs_txn *t, uint64_t start, uint64_t count)
{
	const struct kfs_super *sb = &t->fs->sb;
	uint32_t cur_ag = UINT32_MAX;
	uint64_t cur_blk = UINT64_MAX, freed = 0;
	uint8_t *bm = NULL;
	int r;

	if (count == 0)
		return 0;
	if (start + count > sb->total_aus || start + count < start)
		return -EUCLEAN;
	r = delta_init(t);
	if (r)
		return r;
	for (uint64_t au = start; au < start + count; au++) {
		uint32_t ag = (uint32_t)(au / sb->ag_aus);
		uint64_t local = au - kfs_ag_start(sb, ag);
		uint64_t b = local / KFS_BITS_PER_BMBLOCK, bit = local % KFS_BITS_PER_BMBLOCK;

		if (local == 0)
			return -EUCLEAN;   /* AU 0 of an AG holds its metadata */
		if (ag != cur_ag) {
			if (cur_ag != UINT32_MAX) {
				r = ag_adjust(t, cur_ag, (int64_t)freed);
				if (r)
					return r;
			}
			cur_ag = ag;
			cur_blk = UINT64_MAX;
			freed = 0;
		}
		if (b != cur_blk) {
			r = kfs_txn_get(t, kfs_ag_bm_off(sb, ag, b), (void **)&bm, 1);
			if (r)
				return r;
			cur_blk = b;
		}
		if (!bm_test(bm, bit))
			return -EUCLEAN;   /* freeing a free AU: metadata is damaged */
		bm_clear(bm, bit);
		freed++;
	}
	return ag_adjust(t, cur_ag, (int64_t)freed);
}
