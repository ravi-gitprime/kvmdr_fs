/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Directories are files whose content is a sequence of directory blocks,
 * 15 fixed size entries each. Directory size is always a whole number of
 * blocks. Every change to a directory block goes through a transaction.
 */
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kfs.h"

static int dir_blk_off(const struct kfs_fs *fs, const struct kfs_inode *dir, uint64_t i,
		       uint64_t *off)
{
	uint64_t fo = i * KFS_BLOCK, dev, run;

	if (!kfs_ext_map(dir, fo / fs->sb.au_bytes, &dev, &run))
		return -EUCLEAN;
	*off = kfs_au_off(&fs->sb, dev) + fo % fs->sb.au_bytes;
	return 0;
}

static int dir_read_blk(struct kfs_fs *fs, struct kfs_txn *t, uint64_t off,
			struct kfs_dirblock *b)
{
	int r = t ? kfs_txn_read(t, off, b) : kfs_meta_read(fs, off, b);

	if (r)
		return r;
	return b->magic == KFS_DIR_MAGIC ? 0 : -EUCLEAN;
}

static int name_ok(const char *name, size_t *len)
{
	size_t n = strlen(name);

	if (n == 0 || n > KFS_NAME_MAX)
		return n == 0 ? -EINVAL : -ENAMETOOLONG;
	if (strchr(name, '/'))
		return -EINVAL;
	*len = n;
	return 0;
}

int kfs_dir_find(struct kfs_fs *fs, struct kfs_txn *t, const struct kfs_inode *dir,
		 const char *name, uint64_t *ino, uint8_t *type)
{
	struct kfs_dirblock *b;
	uint64_t nblocks = dir->size / KFS_BLOCK;
	size_t nl;
	int r = name_ok(name, &nl);

	if (r)
		return r == -EINVAL ? -ENOENT : r;
	b = kfs_balloc(KFS_BLOCK);
	if (!b)
		return -ENOMEM;
	r = -ENOENT;
	for (uint64_t i = 0; i < nblocks; i++) {
		uint64_t off;
		int e = dir_blk_off(fs, dir, i, &off);
		if (!e)
			e = dir_read_blk(fs, t, off, b);
		if (e) {
			r = e;
			break;
		}
		if (b->used == 0)
			continue;
		for (unsigned s = 0; s < KFS_DIRENTS_PER_BLOCK; s++) {
			const struct kfs_dirent *d = &b->e[s];
			if (d->ino && d->name_len == nl && memcmp(d->name, name, nl) == 0) {
				*ino = d->ino;
				if (type)
					*type = d->type;
				r = 0;
				goto out;
			}
		}
	}
out:
	free(b);
	return r;
}

static void touch_dir(struct kfs_inode *dir)
{
	kfs_now(&dir->mtime_sec, &dir->mtime_nsec);
	dir->ctime_sec = dir->mtime_sec;
	dir->ctime_nsec = dir->mtime_nsec;
}

int kfs_dir_add(struct kfs_txn *t, struct kfs_inode *dir, const char *name,
		uint64_t ino, uint8_t type)
{
	struct kfs_fs *fs = t->fs;
	struct kfs_dirblock *b, *w;
	uint64_t nblocks = dir->size / KFS_BLOCK, off = 0, fo, dev, run;
	size_t nl;
	int r = name_ok(name, &nl);

	if (r)
		return r;
	b = kfs_balloc(KFS_BLOCK);
	if (!b)
		return -ENOMEM;
	for (uint64_t i = 0; i < nblocks; i++) {
		r = dir_blk_off(fs, dir, i, &off);
		if (!r)
			r = dir_read_blk(fs, t, off, b);
		if (r)
			goto out;
		if (b->used >= KFS_DIRENTS_PER_BLOCK)
			continue;
		for (unsigned s = 0; s < KFS_DIRENTS_PER_BLOCK; s++) {
			if (b->e[s].ino)
				continue;
			r = kfs_txn_get(t, off, (void **)&w, 1);
			if (r)
				goto out;
			memset(&w->e[s], 0, sizeof(w->e[s]));
			w->e[s].ino = ino;
			w->e[s].name_len = (uint8_t)nl;
			w->e[s].type = type;
			memcpy(w->e[s].name, name, nl);
			w->used++;
			touch_dir(dir);
			r = 0;
			goto out;
		}
	}

	/* No free slot: append a block, allocating an AU when needed. */
	fo = nblocks * KFS_BLOCK;
	if (!kfs_ext_map(dir, fo / fs->sb.au_bytes, &dev, &run)) {
		uint64_t hint = 0, start;
		int64_t got;
		if (dir->nextents) {
			const struct kfs_extent *e = &dir->ext[dir->nextents - 1];
			hint = e->dev_au + e->count;
		}
		got = kfs_alloc_run(t, hint, 1, &start);
		if (got < 0) {
			r = (int)got;
			goto out;
		}
		r = kfs_ext_add(dir, fo / fs->sb.au_bytes, start, 1);
		if (r)
			goto out;
		dev = start;
	}
	off = kfs_au_off(&fs->sb, dev) + fo % fs->sb.au_bytes;
	r = kfs_txn_get(t, off, (void **)&w, 0);
	if (r)
		goto out;
	w->magic = KFS_DIR_MAGIC;
	w->used = 1;
	w->e[0].ino = ino;
	w->e[0].name_len = (uint8_t)nl;
	w->e[0].type = type;
	memcpy(w->e[0].name, name, nl);
	dir->size += KFS_BLOCK;
	dir->vdl = dir->size;
	touch_dir(dir);
	r = 0;
out:
	free(b);
	return r;
}

int kfs_dir_remove(struct kfs_txn *t, struct kfs_inode *dir, const char *name)
{
	struct kfs_fs *fs = t->fs;
	struct kfs_dirblock *b, *w;
	uint64_t nblocks = dir->size / KFS_BLOCK;
	size_t nl;
	int r = name_ok(name, &nl);

	if (r)
		return r == -EINVAL ? -ENOENT : r;
	b = kfs_balloc(KFS_BLOCK);
	if (!b)
		return -ENOMEM;
	r = -ENOENT;
	for (uint64_t i = 0; i < nblocks; i++) {
		uint64_t off;
		int e = dir_blk_off(fs, dir, i, &off);
		if (!e)
			e = dir_read_blk(fs, t, off, b);
		if (e) {
			r = e;
			break;
		}
		for (unsigned s = 0; s < KFS_DIRENTS_PER_BLOCK; s++) {
			const struct kfs_dirent *d = &b->e[s];
			if (!d->ino || d->name_len != nl || memcmp(d->name, name, nl) != 0)
				continue;
			r = kfs_txn_get(t, off, (void **)&w, 1);
			if (r)
				goto out;
			memset(&w->e[s], 0, sizeof(w->e[s]));
			if (w->used)
				w->used--;
			touch_dir(dir);
			r = 0;
			goto out;
		}
	}
out:
	free(b);
	return r;
}

/* 1 if empty, 0 if not, negative errno on error. */
int kfs_dir_empty(struct kfs_fs *fs, struct kfs_txn *t, const struct kfs_inode *dir)
{
	struct kfs_dirblock *b = kfs_balloc(KFS_BLOCK);
	uint64_t nblocks = dir->size / KFS_BLOCK;
	int r = 1;

	if (!b)
		return -ENOMEM;
	for (uint64_t i = 0; i < nblocks && r == 1; i++) {
		uint64_t off;
		int e = dir_blk_off(fs, dir, i, &off);
		if (!e)
			e = dir_read_blk(fs, t, off, b);
		if (e) {
			r = e;
			break;
		}
		for (unsigned s = 0; s < KFS_DIRENTS_PER_BLOCK; s++)
			if (b->e[s].ino)
				r = 0;
	}
	free(b);
	return r;
}

/*
 * Offsets: 0 is ".", 1 is "..", entry index k (block * 15 + slot) is
 * returned when off <= k + 2, with next offset k + 3.
 */
int kfs_dir_iter(struct kfs_fs *fs, const struct kfs_inode *dir, uint64_t off,
		 kfs_filldir_t cb, void *ctx)
{
	uint64_t nblocks = dir->size / KFS_BLOCK, start;
	struct kfs_dirblock *b;
	int r = 0;

	if (off == 0) {
		if (cb(ctx, ".", dir->ino, S_IFDIR, 1))
			return 0;
		off = 1;
	}
	if (off == 1) {
		if (cb(ctx, "..", dir->parent ? dir->parent : dir->ino, S_IFDIR, 2))
			return 0;
		off = 2;
	}
	start = off - 2;
	b = kfs_balloc(KFS_BLOCK);
	if (!b)
		return -ENOMEM;
	for (uint64_t i = start / KFS_DIRENTS_PER_BLOCK; i < nblocks; i++) {
		uint64_t boff;
		r = dir_blk_off(fs, dir, i, &boff);
		if (!r)
			r = dir_read_blk(fs, NULL, boff, b);
		if (r)
			break;
		for (unsigned s = 0; s < KFS_DIRENTS_PER_BLOCK; s++) {
			uint64_t k = i * KFS_DIRENTS_PER_BLOCK + s;
			const struct kfs_dirent *d = &b->e[s];
			char name[KFS_NAME_MAX + 1];
			if (k < start || !d->ino)
				continue;
			memcpy(name, d->name, d->name_len);
			name[d->name_len] = '\0';
			if (cb(ctx, name, d->ino, d->type == DT_DIR ? S_IFDIR : S_IFREG, k + 3))
				goto out;
		}
	}
out:
	free(b);
	return r;
}
