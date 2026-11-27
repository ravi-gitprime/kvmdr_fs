/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Read-only consistency check. Reports every problem found and returns
 * the count. It never writes to the device.
 */
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kfs.h"

struct ck {
	struct kfs_fs fs;      /* only dev and sb are used */
	FILE *out;
	int errors;
	uint64_t n_inodes;
	uint8_t *used;         /* per inode */
	uint32_t *mode;
	uint32_t *nlink;
	uint64_t *parent;
	uint32_t *refs;
	uint8_t *calc_bm;      /* AUs referenced by inodes or reserved */
	uint8_t *disk_bm;      /* AUs marked used on disk */
};

static void bad(struct ck *c, const char *fmt, ...)
{
	va_list ap;

	c->errors++;
	if (!c->out)
		return;
	fputs("fsck: ", c->out);
	va_start(ap, fmt);
	vfprintf(c->out, fmt, ap);
	va_end(ap);
	fputc('\n', c->out);
}

static int bit(const uint8_t *bm, uint64_t i)
{
	return (bm[i >> 3] >> (i & 7)) & 1;
}
static void set(uint8_t *bm, uint64_t i)
{
	bm[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static void check_journal(struct ck *c, uint32_t slot)
{
	const struct kfs_super *sb = &c->fs.sb;
	uint64_t base = kfs_journal_base(sb, slot);
	uint8_t *d0 = kfs_balloc(KFS_BLOCK), *j = NULL, *cur = kfs_balloc(KFS_BLOCK);
	struct kfs_jdesc *d = (struct kfs_jdesc *)d0;
	struct kfs_jcommit *cm;
	size_t total;

	if (!d0 || !cur)
		goto out;
	if (kfs_meta_read(&c->fs, base, d0) != 0 ||
	    ((struct kfs_jhdr *)d0)->magic != KFS_JHDR_MAGIC ||
	    ((struct kfs_jhdr *)d0)->slot != slot)
		bad(c, "journal slot %u: bad header", slot);
	if (kfs_dev_read(&c->fs.dev, d0, KFS_BLOCK, base + KFS_BLOCK) != 0)
		goto out;
	if (!kfs_sealed(d) || d->magic != KFS_JDESC_MAGIC || memcmp(d->uuid, sb->uuid, 16) ||
	    d->nblocks == 0 || d->nblocks > KFS_JDESC_MAX)
		goto out;
	total = (size_t)(d->nblocks + 2) * KFS_BLOCK;
	j = kfs_balloc(total);
	if (!j || kfs_dev_read(&c->fs.dev, j, total, base + KFS_BLOCK) != 0)
		goto out;
	cm = (struct kfs_jcommit *)(j + (size_t)(d->nblocks + 1) * KFS_BLOCK);
	if (!kfs_sealed(cm) || cm->magic != KFS_JCOMMIT_MAGIC || cm->seq != d->seq ||
	    cm->payload_crc != kfs_crc32c(0, j, (size_t)(d->nblocks + 1) * KFS_BLOCK))
		goto out;   /* torn: was never applied */
	for (uint32_t i = 0; i < d->nblocks; i++) {
		if (kfs_dev_read(&c->fs.dev, cur, KFS_BLOCK, d->off[i]) != 0 ||
		    memcmp(cur, j + (size_t)(1 + i) * KFS_BLOCK, KFS_BLOCK) != 0) {
			bad(c, "journal slot %u: last transaction not fully applied "
			       "(mounting replays it)", slot);
			break;
		}
	}
out:
	free(d0);
	free(cur);
	free(j);
}

static void check_ags(struct ck *c)
{
	const struct kfs_super *sb = &c->fs.sb;
	uint8_t *b = kfs_balloc(KFS_BLOCK);

	if (!b)
		return;
	for (uint32_t ag = 0; ag < sb->ag_count; ag++) {
		struct kfs_aghdr *h = (struct kfs_aghdr *)b;
		uint64_t len = kfs_ag_len(sb, ag), start = kfs_ag_start(sb, ag), zeros = 0, hdr_free;
		uint64_t nbm = (len + KFS_BITS_PER_BMBLOCK - 1) / KFS_BITS_PER_BMBLOCK;

		if (kfs_meta_read(&c->fs, kfs_ag_hdr_off(sb, ag), b) != 0 ||
		    h->magic != KFS_AG_MAGIC || h->ag != ag || h->start_au != start ||
		    h->nr_aus != len) {
			bad(c, "allocation group %u: bad header", ag);
			continue;
		}
		hdr_free = h->free_aus;
		for (uint64_t k = 0; k < nbm; k++) {
			if (kfs_meta_read(&c->fs, kfs_ag_bm_off(sb, ag, k), b) != 0) {
				bad(c, "allocation group %u: bitmap block %llu unreadable or damaged",
				    ag, (unsigned long long)k);
				continue;
			}
			for (uint64_t i = 0; i < KFS_BITS_PER_BMBLOCK; i++) {
				uint64_t local = k * KFS_BITS_PER_BMBLOCK + i;
				if (local >= len)
					break;
				if (bit(b, i))
					set(c->disk_bm, start + local);
				else
					zeros++;
			}
		}
		if (!bit(c->disk_bm, start))
			bad(c, "allocation group %u: reserved unit not marked used", ag);
		set(c->calc_bm, start);
		if (zeros != hdr_free)
			bad(c, "allocation group %u: header says %llu free units, bitmap has %llu",
			    ag, (unsigned long long)hdr_free, (unsigned long long)zeros);
	}
	free(b);
}

static void check_extents(struct ck *c, const struct kfs_inode *in)
{
	const struct kfs_super *sb = &c->fs.sb;
	uint64_t next_file = 0;

	for (uint32_t i = 0; i < in->nextents; i++) {
		const struct kfs_extent *e = &in->ext[i];
		if (e->count == 0 || e->dev_au + e->count > sb->total_aus ||
		    e->dev_au + e->count < e->dev_au) {
			bad(c, "inode %llu: extent %u out of range", (unsigned long long)in->ino, i);
			continue;
		}
		if (i > 0 && e->file_au < next_file)
			bad(c, "inode %llu: extents overlap or are unsorted",
			    (unsigned long long)in->ino);
		next_file = e->file_au + e->count;
		for (uint64_t a = e->dev_au; a < e->dev_au + e->count; a++) {
			if (a % sb->ag_aus == 0) {
				bad(c, "inode %llu: maps reserved unit %llu", (unsigned long long)in->ino,
				    (unsigned long long)a);
				continue;
			}
			if (bit(c->calc_bm, a))
				bad(c, "inode %llu: unit %llu is also used elsewhere",
				    (unsigned long long)in->ino, (unsigned long long)a);
			set(c->calc_bm, a);
		}
	}
}

static void check_inodes(struct ck *c)
{
	const struct kfs_super *sb = &c->fs.sb;
	const uint64_t per = 256;
	uint8_t *buf = kfs_balloc(per * KFS_BLOCK);

	if (!buf)
		return;
	for (uint64_t first = 1; first <= c->n_inodes; first += per) {
		uint64_t cnt = c->n_inodes - first + 1 > per ? per : c->n_inodes - first + 1;
		if (kfs_dev_read(&c->fs.dev, buf, cnt * KFS_BLOCK, kfs_inode_off(sb, first)) != 0) {
			bad(c, "inode table unreadable at inode %llu", (unsigned long long)first);
			continue;
		}
		for (uint64_t k = 0; k < cnt; k++) {
			const struct kfs_inode *in = (const void *)(buf + k * KFS_BLOCK);
			uint64_t ino = first + k;
			if (!kfs_sealed(in) || in->magic != KFS_INODE_MAGIC || in->ino != ino) {
				bad(c, "inode %llu: damaged block", (unsigned long long)ino);
				continue;
			}
			if (!(in->flags & KFS_INODE_USED)) {
				if (in->nextents)
					bad(c, "inode %llu: free but has extents", (unsigned long long)ino);
				continue;
			}
			c->used[ino - 1] = 1;
			c->mode[ino - 1] = in->mode;
			c->nlink[ino - 1] = in->nlink;
			c->parent[ino - 1] = in->parent;
			if (!S_ISREG(in->mode) && !S_ISDIR(in->mode))
				bad(c, "inode %llu: unknown type", (unsigned long long)ino);
			if (in->nextents > KFS_INLINE_EXTENTS) {
				bad(c, "inode %llu: extent count too large", (unsigned long long)ino);
				continue;
			}
			if (in->vdl > in->size)
				bad(c, "inode %llu: valid data length beyond size", (unsigned long long)ino);
			if (S_ISDIR(in->mode)) {
				uint64_t nb = in->size / KFS_BLOCK, dev, run;
				if (in->size % KFS_BLOCK)
					bad(c, "directory %llu: size not whole blocks", (unsigned long long)ino);
				for (uint64_t b = 0; b < nb; b++)
					if (!kfs_ext_map(in, b * KFS_BLOCK / sb->au_bytes, &dev, &run)) {
						bad(c, "directory %llu: block %llu unmapped",
						    (unsigned long long)ino, (unsigned long long)b);
						break;
					}
			} else if (in->nlink == 0) {
				bad(c, "inode %llu: orphan (unlinked while open); mounting frees it",
				    (unsigned long long)ino);
			}
			check_extents(c, in);
		}
	}
	free(buf);
	if (!c->used[KFS_ROOT_INO - 1] || !S_ISDIR(c->mode[KFS_ROOT_INO - 1]))
		bad(c, "root directory missing");
}

static void check_tree(struct ck *c)
{
	const struct kfs_super *sb = &c->fs.sb;
	uint64_t *queue = calloc(c->n_inodes + 1, sizeof(uint64_t));
	uint8_t *seen = calloc(c->n_inodes + 1, 1);
	struct kfs_inode *dir = kfs_balloc(KFS_BLOCK);
	struct kfs_dirblock *b = kfs_balloc(KFS_BLOCK);
	uint64_t qh = 0, qt = 0;

	if (!queue || !seen || !dir || !b)
		goto out;
	if (!c->used[KFS_ROOT_INO - 1])
		goto out;
	queue[qt++] = KFS_ROOT_INO;
	seen[KFS_ROOT_INO] = 1;
	while (qh < qt) {
		uint64_t d = queue[qh++], nb;
		if (kfs_meta_read(&c->fs, kfs_inode_off(sb, d), dir) != 0)
			continue;
		nb = dir->size / KFS_BLOCK;
		for (uint64_t i = 0; i < nb; i++) {
			uint64_t fo = i * KFS_BLOCK, dev, run, off;
			unsigned used = 0;
			if (!kfs_ext_map(dir, fo / sb->au_bytes, &dev, &run))
				break;   /* reported by check_inodes */
			off = kfs_au_off(sb, dev) + fo % sb->au_bytes;
			if (kfs_meta_read(&c->fs, off, b) != 0 || b->magic != KFS_DIR_MAGIC) {
				bad(c, "directory %llu: block %llu damaged", (unsigned long long)d,
				    (unsigned long long)i);
				continue;
			}
			for (unsigned s = 0; s < KFS_DIRENTS_PER_BLOCK; s++) {
				const struct kfs_dirent *e = &b->e[s];
				uint64_t ch = e->ino;
				if (!ch)
					continue;
				used++;
				if (e->name_len == 0 || memchr(e->name, '/', e->name_len) ||
				    memchr(e->name, '\0', e->name_len)) {
					bad(c, "directory %llu: bad entry name", (unsigned long long)d);
					continue;
				}
				if (ch < 1 || ch > c->n_inodes || !c->used[ch - 1]) {
					bad(c, "directory %llu: entry '%.*s' points to free inode %llu",
					    (unsigned long long)d, e->name_len, e->name,
					    (unsigned long long)ch);
					continue;
				}
				if ((e->type == DT_DIR) != !!S_ISDIR(c->mode[ch - 1]))
					bad(c, "directory %llu: entry '%.*s' has the wrong type",
					    (unsigned long long)d, e->name_len, e->name);
				c->refs[ch - 1]++;
				if (S_ISDIR(c->mode[ch - 1])) {
					if (c->parent[ch - 1] != d)
						bad(c, "directory %llu: parent field is %llu, linked from %llu",
						    (unsigned long long)ch,
						    (unsigned long long)c->parent[ch - 1],
						    (unsigned long long)d);
					if (seen[ch]) {
						bad(c, "directory %llu linked more than once",
						    (unsigned long long)ch);
						continue;
					}
					seen[ch] = 1;
					queue[qt++] = ch;
				}
			}
			if (used != b->used)
				bad(c, "directory %llu: block %llu use count %u, found %u",
				    (unsigned long long)d, (unsigned long long)i, b->used, used);
		}
	}
	for (uint64_t ino = 1; ino <= c->n_inodes; ino++) {
		if (!c->used[ino - 1] || ino == KFS_ROOT_INO)
			continue;
		if (S_ISREG(c->mode[ino - 1]) && c->nlink[ino - 1] == 0)
			continue;   /* orphan, reported already */
		if (c->refs[ino - 1] == 0)
			bad(c, "inode %llu: in use but not in any directory", (unsigned long long)ino);
		else if (c->refs[ino - 1] > 1)
			bad(c, "inode %llu: linked %u times", (unsigned long long)ino, c->refs[ino - 1]);
	}
out:
	free(queue);
	free(seen);
	free(dir);
	free(b);
}

static void check_bitmaps(struct ck *c)
{
	const struct kfs_super *sb = &c->fs.sb;
	uint64_t leaked = 0, first_leak = 0;

	for (uint64_t a = 0; a < sb->total_aus; a++) {
		int on_disk = bit(c->disk_bm, a), used = bit(c->calc_bm, a);
		if (used && !on_disk)
			bad(c, "unit %llu is in use but marked free", (unsigned long long)a);
		else if (on_disk && !used) {
			if (!leaked)
				first_leak = a;
			leaked++;
		}
	}
	if (leaked)
		bad(c, "%llu units marked used but owned by nothing (first %llu)",
		    (unsigned long long)leaked, (unsigned long long)first_leak);
}

int kfs_fsck(const char *path, unsigned flags, FILE *out)
{
	struct ck c;
	struct kfs_super *a = kfs_balloc(KFS_BLOCK), *b = kfs_balloc(KFS_BLOCK);
	int va, vb, r;

	memset(&c, 0, sizeof(c));
	c.out = out;
	if (!a || !b) {
		free(a);
		free(b);
		return -ENOMEM;
	}
	r = kfs_dev_open(&c.fs.dev, path, !(flags & KFS_MNT_NODIRECT));
	if (r) {
		free(a);
		free(b);
		return r;
	}
	va = kfs_dev_read(&c.fs.dev, a, KFS_BLOCK, 0) == 0 && kfs_sb_valid(a, c.fs.dev.bytes);
	vb = 0;
	if (va)
		vb = kfs_dev_read(&c.fs.dev, b, KFS_BLOCK, a->sb2_off) == 0 &&
		     kfs_sb_valid(b, c.fs.dev.bytes);
	if (!va) {
		bad(&c, "primary superblock damaged");
		if (c.fs.dev.bytes >= 2 * KFS_MIB) {
			uint64_t off = c.fs.dev.bytes / KFS_MIB * KFS_MIB - KFS_MIB;
			vb = kfs_dev_read(&c.fs.dev, b, KFS_BLOCK, off) == 0 &&
			     kfs_sb_valid(b, c.fs.dev.bytes);
		}
		if (!vb) {
			if (out)
				fprintf(out, "fsck: no valid kvmdr_fs superblock on %s\n", path);
			r = -EINVAL;
			goto out;
		}
		memcpy(&c.fs.sb, b, sizeof(c.fs.sb));
	} else {
		memcpy(&c.fs.sb, a, sizeof(c.fs.sb));
		if (!vb)
			bad(&c, "backup superblock damaged");
		else if (memcmp(a, b, offsetof(struct kfs_super, pad)) != 0)
			bad(&c, "backup superblock differs from primary");
	}

	{
		const struct kfs_super *sb = &c.fs.sb;
		if (sb->lockspace_off != KFS_MIB || sb->lockslot_off != 2 * KFS_MIB ||
		    sb->journal_off != sb->lockslot_off + (uint64_t)sb->lockslot_count * KFS_MIB ||
		    sb->itable_off != sb->journal_off + (uint64_t)sb->max_hosts * sb->journal_bytes ||
		    sb->ag_off < sb->itable_off + (uint64_t)sb->iseg_count * sb->inodes_per_seg * KFS_BLOCK) {
			bad(&c, "superblock region layout is inconsistent");
			r = c.errors;
			goto out;
		}
	}
	c.n_inodes = (uint64_t)c.fs.sb.iseg_count * c.fs.sb.inodes_per_seg;
	c.used = calloc(c.n_inodes, 1);
	c.mode = calloc(c.n_inodes, sizeof(uint32_t));
	c.nlink = calloc(c.n_inodes, sizeof(uint32_t));
	c.parent = calloc(c.n_inodes, sizeof(uint64_t));
	c.refs = calloc(c.n_inodes, sizeof(uint32_t));
	c.calc_bm = calloc(c.fs.sb.total_aus / 8 + 1, 1);
	c.disk_bm = calloc(c.fs.sb.total_aus / 8 + 1, 1);
	if (!c.used || !c.mode || !c.nlink || !c.parent || !c.refs || !c.calc_bm || !c.disk_bm) {
		r = -ENOMEM;
		goto out;
	}
	for (uint32_t s = 0; s < c.fs.sb.max_hosts; s++)
		check_journal(&c, s);
	check_ags(&c);
	check_inodes(&c);
	check_tree(&c);
	check_bitmaps(&c);
	r = c.errors;
	if (out)
		fprintf(out, "fsck: %s: %d problem%s found\n", path, c.errors,
			c.errors == 1 ? "" : "s");
out:
	free(a);
	free(b);
	free(c.used);
	free(c.mode);
	free(c.nlink);
	free(c.parent);
	free(c.refs);
	free(c.calc_bm);
	free(c.disk_bm);
	kfs_dev_close(&c.fs.dev);
	return r;
}
