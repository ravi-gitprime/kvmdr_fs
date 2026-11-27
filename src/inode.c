/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Inodes and their inline extent maps. */
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kfs.h"

void kfs_now(int64_t *sec, uint32_t *nsec)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	*sec = ts.tv_sec;
	*nsec = (uint32_t)ts.tv_nsec;
}

struct kfs_open *kfs_open_find(struct kfs_fs *fs, uint64_t ino)
{
	for (struct kfs_open *o = fs->open; o; o = o->next)
		if (o->ino == ino)
			return o;
	return NULL;
}

static int inode_valid(const struct kfs_fs *fs, uint64_t ino, const struct kfs_inode *in)
{
	if (in->magic != KFS_INODE_MAGIC || in->ino != ino)
		return 0;
	if (in->flags & KFS_INODE_USED) {
		if (!S_ISREG(in->mode) && !S_ISDIR(in->mode))
			return 0;
		if (in->nextents > KFS_INLINE_EXTENTS || in->vdl > in->size)
			return 0;
	}
	(void)fs;
	return 1;
}

static int ino_ok(const struct kfs_fs *fs, uint64_t ino)
{
	return ino >= 1 && ino <= fs->n_inodes;
}

/* Inode as seen outside any transaction: open files come from the cache,
 * which also holds size and times not yet persisted. */
int kfs_inode_load(struct kfs_fs *fs, uint64_t ino, struct kfs_inode *out)
{
	struct kfs_open *o;
	int r;

	if (!ino_ok(fs, ino))
		return -ENOENT;
	o = kfs_open_find(fs, ino);
	if (o) {
		memcpy(out, &o->img, sizeof(*out));
		return 0;
	}
	r = kfs_meta_read(fs, kfs_inode_off(&fs->sb, ino), out);
	if (r)
		return r;
	return inode_valid(fs, ino, out) ? 0 : -EUCLEAN;
}

/* Inode as seen inside transaction t. */
int kfs_inode_txn_load(struct kfs_txn *t, uint64_t ino, struct kfs_inode *out)
{
	struct kfs_fs *fs = t->fs;
	uint64_t off;

	if (!ino_ok(fs, ino))
		return -ENOENT;
	off = kfs_inode_off(&fs->sb, ino);
	for (unsigned i = 0; i < t->n; i++) {
		if (t->b[i].off == off) {
			memcpy(out, t->b[i].buf, sizeof(*out));
			return 0;
		}
	}
	return kfs_inode_load(fs, ino, out);
}

int kfs_inode_store(struct kfs_txn *t, struct kfs_inode *in)
{
	struct kfs_inode *blk;
	unsigned i;
	int r;

	in->generation++;
	r = kfs_txn_get(t, kfs_inode_off(&t->fs->sb, in->ino), (void **)&blk, 0);
	if (r)
		return r;
	memcpy(blk, in, sizeof(*in));
	for (i = 0; i < t->nimg; i++)
		if (t->img_ino[i] == in->ino)
			break;
	if (i == t->nimg) {
		if (t->nimg >= sizeof(t->img_ino) / sizeof(t->img_ino[0]))
			return -EFBIG;
		t->img_ino[t->nimg++] = in->ino;
	}
	return 0;
}

static int note_ino(struct kfs_txn *t, uint64_t ino, uint8_t used)
{
	for (unsigned i = 0; i < t->nino; i++) {
		if (t->ino[i].ino == ino) {
			t->ino[i].used = used;
			return 0;
		}
	}
	if (t->nino >= sizeof(t->ino) / sizeof(t->ino[0]))
		return -EFBIG;
	t->ino[t->nino].ino = ino;
	t->ino[t->nino].used = used;
	t->nino++;
	return 0;
}

static int ino_taken(struct kfs_txn *t, uint64_t ino)
{
	for (unsigned i = 0; i < t->nino; i++)
		if (t->ino[i].ino == ino)
			return t->ino[i].used;
	return t->fs->ino_used[ino - 1];
}

int kfs_inode_alloc(struct kfs_txn *t, uint32_t mode, uint32_t uid, uint32_t gid,
		    uint64_t parent, struct kfs_inode *out)
{
	struct kfs_fs *fs = t->fs;
	uint64_t ino = 0;
	int r;

	for (uint64_t k = 0; k < fs->n_inodes; k++) {
		uint64_t cand = (fs->ino_hint + k) % fs->n_inodes + 1;
		if (!ino_taken(t, cand)) {
			ino = cand;
			break;
		}
	}
	if (!ino)
		return -ENOSPC;
	r = kfs_inode_txn_load(t, ino, out);
	if (r)
		return r;
	if (out->flags & KFS_INODE_USED)
		return -EUCLEAN;   /* cache said free, disk says used */
	memset(out, 0, sizeof(*out));
	out->magic = KFS_INODE_MAGIC;
	out->flags = KFS_INODE_USED;
	out->ino = ino;
	out->mode = mode;
	out->nlink = 1;
	out->uid = uid;
	out->gid = gid;
	out->parent = parent;
	kfs_now(&out->mtime_sec, &out->mtime_nsec);
	out->atime_sec = out->ctime_sec = out->mtime_sec;
	out->atime_nsec = out->ctime_nsec = out->mtime_nsec;
	r = note_ino(t, ino, 1);
	if (r)
		return r;
	fs->ino_hint = ino % fs->n_inodes;
	return kfs_inode_store(t, out);
}

/* Free all extents and mark the inode free. */
int kfs_inode_release(struct kfs_txn *t, struct kfs_inode *in)
{
	int r = kfs_ext_trunc(t, in, 0);
	uint64_t ino = in->ino, gen = in->generation;

	if (r)
		return r;
	memset(in, 0, sizeof(*in));
	in->magic = KFS_INODE_MAGIC;
	in->ino = ino;
	in->generation = gen;
	r = note_ino(t, ino, 0);
	if (r)
		return r;
	return kfs_inode_store(t, in);
}

int kfs_ext_map(const struct kfs_inode *in, uint64_t file_au, uint64_t *dev_au, uint64_t *run)
{
	for (uint32_t i = 0; i < in->nextents; i++) {
		const struct kfs_extent *e = &in->ext[i];
		if (file_au < e->file_au)
			return 0;
		if (file_au < e->file_au + e->count) {
			*dev_au = e->dev_au + (file_au - e->file_au);
			*run = e->count - (file_au - e->file_au);
			return 1;
		}
	}
	return 0;
}

uint64_t kfs_ext_total(const struct kfs_inode *in)
{
	uint64_t n = 0;

	for (uint32_t i = 0; i < in->nextents; i++)
		n += in->ext[i].count;
	return n;
}

/* Insert a mapping for a hole, merging with neighbours where contiguous. */
int kfs_ext_add(struct kfs_inode *in, uint64_t file_au, uint64_t dev_au, uint64_t count)
{
	uint32_t pos = 0;

	while (count > UINT32_MAX) {
		int r = kfs_ext_add(in, file_au, dev_au, UINT32_MAX);
		if (r)
			return r;
		file_au += UINT32_MAX;
		dev_au += UINT32_MAX;
		count -= UINT32_MAX;
	}
	while (pos < in->nextents && in->ext[pos].file_au < file_au)
		pos++;
	/* merge with previous */
	if (pos > 0) {
		struct kfs_extent *p = &in->ext[pos - 1];
		if (p->file_au + p->count == file_au && p->dev_au + p->count == dev_au &&
		    (uint64_t)p->count + count <= UINT32_MAX) {
			p->count += (uint32_t)count;
			/* now maybe merge with next */
			if (pos < in->nextents) {
				struct kfs_extent *n = &in->ext[pos];
				if (p->file_au + p->count == n->file_au &&
				    p->dev_au + p->count == n->dev_au &&
				    (uint64_t)p->count + n->count <= UINT32_MAX) {
					p->count += n->count;
					memmove(&in->ext[pos], &in->ext[pos + 1],
						(in->nextents - pos - 1) * sizeof(in->ext[0]));
					in->nextents--;
				}
			}
			return 0;
		}
	}
	/* merge with next */
	if (pos < in->nextents) {
		struct kfs_extent *n = &in->ext[pos];
		if (file_au + count == n->file_au && dev_au + count == n->dev_au &&
		    (uint64_t)n->count + count <= UINT32_MAX) {
			n->file_au = file_au;
			n->dev_au = dev_au;
			n->count += (uint32_t)count;
			return 0;
		}
	}
	if (in->nextents >= KFS_INLINE_EXTENTS)
		return -EFBIG;   /* file too fragmented for the inline map */
	memmove(&in->ext[pos + 1], &in->ext[pos], (in->nextents - pos) * sizeof(in->ext[0]));
	in->ext[pos].file_au = file_au;
	in->ext[pos].dev_au = dev_au;
	in->ext[pos].count = (uint32_t)count;
	in->ext[pos].flags = 0;
	in->nextents++;
	return 0;
}

/* Drop every mapping at or beyond file AU `from`, freeing the space. */
int kfs_ext_trunc(struct kfs_txn *t, struct kfs_inode *in, uint64_t from)
{
	uint32_t keep = 0;

	for (uint32_t i = 0; i < in->nextents; i++) {
		struct kfs_extent *e = &in->ext[i];
		int r;
		if (e->file_au >= from) {
			r = kfs_free_run(t, e->dev_au, e->count);
			if (r)
				return r;
			continue;
		}
		if (e->file_au + e->count > from) {
			uint64_t cut = from - e->file_au;
			r = kfs_free_run(t, e->dev_au + cut, e->count - cut);
			if (r)
				return r;
			e->count = (uint32_t)cut;
		}
		in->ext[keep++] = *e;
	}
	memset(&in->ext[keep], 0, (in->nextents - keep) * sizeof(in->ext[0]));
	in->nextents = keep;
	return 0;
}
