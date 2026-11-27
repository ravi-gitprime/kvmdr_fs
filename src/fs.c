/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Mount, unmount and the file operations used by the FUSE daemon.
 *
 * Single host mode: one big lock serialises every call. File data is not
 * journaled; metadata is. Each file keeps a valid data length (vdl): bytes
 * at or beyond it read as zero, so stale data in reused AUs is never shown.
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kfs.h"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif

#define KFS_IO_CHUNK   (1u << 20)
#define KFS_MAX_FILE   (1ull << 60)

static void to_stat(const struct kfs_fs *fs, const struct kfs_inode *in, struct kfs_stat *st)
{
	memset(st, 0, sizeof(*st));
	st->ino = in->ino;
	st->mode = in->mode;
	st->nlink = in->nlink;
	st->uid = in->uid;
	st->gid = in->gid;
	st->size = in->size;
	st->blocks = kfs_ext_total(in) * (fs->sb.au_bytes / 512u);
	st->atime.tv_sec = in->atime_sec;
	st->atime.tv_nsec = in->atime_nsec;
	st->mtime.tv_sec = in->mtime_sec;
	st->mtime.tv_nsec = in->mtime_nsec;
	st->ctime.tv_sec = in->ctime_sec;
	st->ctime.tv_nsec = in->ctime_nsec;
}

static int load_used(struct kfs_txn *t, uint64_t ino, struct kfs_inode *in)
{
	int r = kfs_inode_txn_load(t, ino, in);

	if (r)
		return r;
	return (in->flags & KFS_INODE_USED) ? 0 : -ENOENT;
}

static int load_dir(struct kfs_txn *t, uint64_t ino, struct kfs_inode *in)
{
	int r = load_used(t, ino, in);

	if (r)
		return r;
	return S_ISDIR(in->mode) ? 0 : -ENOTDIR;
}

static int dot_name(const char *name)
{
	return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

/* ------------------------------------------------------------------ */
/* Mount and unmount                                                    */
/* ------------------------------------------------------------------ */
int kfs_sb_valid(const struct kfs_super *sb, uint64_t dev_bytes)
{
	if (!kfs_sealed(sb) || sb->magic != KFS_SB_MAGIC || sb->version != KFS_VERSION ||
	    sb->block_size != KFS_BLOCK)
		return 0;
	if (sb->au_bytes < KFS_BLOCK || (sb->au_bytes & (sb->au_bytes - 1)))
		return 0;
	if (!sb->ag_count || !sb->ag_aus || !sb->total_aus || !sb->max_hosts ||
	    !sb->iseg_count || sb->inodes_per_seg != KFS_INODES_PER_SEG)
		return 0;
	if ((uint64_t)sb->ag_count != (sb->total_aus + sb->ag_aus - 1) / sb->ag_aus)
		return 0;
	if (sb->dev_bytes > dev_bytes || sb->sb2_off + KFS_MIB > sb->dev_bytes)
		return 0;
	if (sb->ag_off + sb->total_aus * (uint64_t)sb->au_bytes > sb->sb2_off)
		return 0;
	if (sb->root_ino != KFS_ROOT_INO)
		return 0;
	return 1;
}

static int read_super(struct kfs_fs *fs)
{
	struct kfs_super *sb = kfs_balloc(KFS_BLOCK);
	int r;

	if (!sb)
		return -ENOMEM;
	r = kfs_dev_read(&fs->dev, sb, KFS_BLOCK, 0);
	if (!r && kfs_sb_valid(sb, fs->dev.bytes))
		goto ok;
	if (fs->dev.bytes >= 2 * KFS_MIB) {
		uint64_t sb2 = (fs->dev.bytes / KFS_MIB) * KFS_MIB - KFS_MIB;
		r = kfs_dev_read(&fs->dev, sb, KFS_BLOCK, sb2);
		if (!r && kfs_sb_valid(sb, fs->dev.bytes)) {
			fprintf(stderr, "kvmdr_fs: primary superblock damaged, using backup\n");
			goto ok;
		}
	}
	free(sb);
	return -EINVAL;
ok:
	memcpy(&fs->sb, sb, sizeof(fs->sb));
	free(sb);
	return 0;
}

static int load_ags(struct kfs_fs *fs)
{
	struct kfs_aghdr *h = kfs_balloc(KFS_BLOCK);
	int r = 0;

	fs->ag_free = calloc(fs->sb.ag_count, sizeof(uint64_t));
	if (!h || !fs->ag_free) {
		free(h);
		return -ENOMEM;
	}
	for (uint32_t ag = 0; ag < fs->sb.ag_count; ag++) {
		r = kfs_meta_read(fs, kfs_ag_hdr_off(&fs->sb, ag), h);
		if (r)
			break;
		if (h->magic != KFS_AG_MAGIC || h->ag != ag ||
		    h->start_au != kfs_ag_start(&fs->sb, ag) ||
		    h->nr_aus != kfs_ag_len(&fs->sb, ag) || h->free_aus >= h->nr_aus) {
			r = -EUCLEAN;
			break;
		}
		fs->ag_free[ag] = h->free_aus;
	}
	free(h);
	return r;
}

static int release_orphan(struct kfs_fs *fs, uint64_t ino)
{
	struct kfs_txn t;
	struct kfs_inode in;
	int r;

	kfs_txn_init(&t, fs);
	r = load_used(&t, ino, &in);
	if (!r)
		r = kfs_inode_release(&t, &in);
	if (r) {
		kfs_txn_free(&t);
		return r;
	}
	return kfs_txn_commit(&t);
}

static int load_inodes(struct kfs_fs *fs)
{
	const uint32_t per = 256;
	uint8_t *buf = kfs_balloc((size_t)per * KFS_BLOCK);
	uint64_t *orphans = NULL;
	size_t norph = 0, cap = 0;
	int r = 0;

	fs->n_inodes = (uint64_t)fs->sb.iseg_count * fs->sb.inodes_per_seg;
	fs->ino_used = calloc(fs->n_inodes, 1);
	if (!buf || !fs->ino_used) {
		free(buf);
		return -ENOMEM;
	}
	for (uint64_t first = 1; first <= fs->n_inodes && !r; first += per) {
		uint64_t cnt = fs->n_inodes - first + 1;
		if (cnt > per)
			cnt = per;
		r = kfs_dev_read(&fs->dev, buf, cnt * KFS_BLOCK, kfs_inode_off(&fs->sb, first));
		for (uint64_t k = 0; k < cnt && !r; k++) {
			const struct kfs_inode *in = (const void *)(buf + k * KFS_BLOCK);
			uint64_t ino = first + k;
			if (!kfs_sealed(in) || in->magic != KFS_INODE_MAGIC || in->ino != ino) {
				r = -EUCLEAN;
				break;
			}
			if (!(in->flags & KFS_INODE_USED)) {
				fs->free_inodes++;
				continue;
			}
			fs->ino_used[ino - 1] = 1;
			if (in->nlink == 0 && S_ISREG(in->mode)) {
				if (norph == cap) {
					uint64_t *n = realloc(orphans, (cap ? cap * 2 : 16) * sizeof(*n));
					if (!n) {
						r = -ENOMEM;
						break;
					}
					orphans = n;
					cap = cap ? cap * 2 : 16;
				}
				orphans[norph++] = ino;
			}
		}
	}
	free(buf);
	if (!r && !fs->ino_used[KFS_ROOT_INO - 1])
		r = -EUCLEAN;
	/* Files unlinked while open when the host died: free them now. */
	for (size_t i = 0; i < norph && !r; i++)
		r = release_orphan(fs, orphans[i]);
	free(orphans);
	return r;
}

static void fs_free(struct kfs_fs *fs)
{
	struct kfs_open *o = fs->open;

	while (o) {
		struct kfs_open *n = o->next;
		free(o);
		o = n;
	}
	kfs_dev_close(&fs->dev);
	free(fs->ag_free);
	free(fs->ino_used);
	pthread_mutex_destroy(&fs->lock);
	free(fs);
}

int kfs_mount(const char *path, unsigned flags, struct kfs_fs **out)
{
	struct kfs_fs *fs = calloc(1, sizeof(*fs));
	int r;

	if (!fs)
		return -ENOMEM;
	pthread_mutex_init(&fs->lock, NULL);
	r = kfs_dev_open(&fs->dev, path, !(flags & KFS_MNT_NODIRECT));
	if (r) {
		pthread_mutex_destroy(&fs->lock);
		free(fs);
		return r;
	}
	r = read_super(fs);
	if (!r) {
		fs->slot = 0;
		r = kfs_journal_replay(fs, fs->slot);
	}
	if (!r)
		r = load_ags(fs);
	if (!r)
		r = load_inodes(fs);
	if (r) {
		fs_free(fs);
		return r;
	}
	*out = fs;
	return 0;
}

static int persist(struct kfs_fs *fs, struct kfs_open *o)
{
	struct kfs_txn t;
	struct kfs_inode in;
	int r;

	if (!o->dirty)
		return 0;
	kfs_txn_init(&t, fs);
	memcpy(&in, &o->img, sizeof(in));
	r = kfs_inode_store(&t, &in);
	if (r) {
		kfs_txn_free(&t);
		return r;
	}
	return kfs_txn_commit(&t);
}

/* Last close: persist pending attributes, free the file if unlinked. */
static int close_open(struct kfs_fs *fs, struct kfs_open *o)
{
	struct kfs_open **pp;
	int r = persist(fs, o);

	if (!r && o->img.nlink == 0) {
		struct kfs_txn t;
		struct kfs_inode in;
		kfs_txn_init(&t, fs);
		memcpy(&in, &o->img, sizeof(in));
		r = kfs_inode_release(&t, &in);
		if (r)
			kfs_txn_free(&t);
		else
			r = kfs_txn_commit(&t);
	}
	for (pp = &fs->open; *pp; pp = &(*pp)->next) {
		if (*pp == o) {
			*pp = o->next;
			break;
		}
	}
	free(o);
	return r;
}

int kfs_unmount(struct kfs_fs *fs)
{
	int r = 0, e;

	pthread_mutex_lock(&fs->lock);
	while (fs->open) {
		e = close_open(fs, fs->open);
		if (e && !r)
			r = e;
	}
	e = kfs_dev_flush(&fs->dev);
	if (e && !r)
		r = e;
	pthread_mutex_unlock(&fs->lock);
	fs_free(fs);
	return r;
}

void kfs_abandon(struct kfs_fs *fs)
{
	fs_free(fs);
}

/* ------------------------------------------------------------------ */
/* Attributes and lookups                                               */
/* ------------------------------------------------------------------ */
int kfs_getattr(struct kfs_fs *fs, uint64_t ino, struct kfs_stat *st)
{
	struct kfs_inode in;
	int r;

	pthread_mutex_lock(&fs->lock);
	r = kfs_inode_load(fs, ino, &in);
	if (!r && !(in.flags & KFS_INODE_USED))
		r = -ENOENT;
	if (!r)
		to_stat(fs, &in, st);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_lookup(struct kfs_fs *fs, uint64_t dir, const char *name, struct kfs_stat *st)
{
	struct kfs_inode d, in;
	uint64_t ino = 0;
	int r;

	pthread_mutex_lock(&fs->lock);
	r = kfs_inode_load(fs, dir, &d);
	if (!r && !(d.flags & KFS_INODE_USED))
		r = -ENOENT;
	if (!r && !S_ISDIR(d.mode))
		r = -ENOTDIR;
	if (!r) {
		if (strcmp(name, ".") == 0)
			ino = d.ino;
		else if (strcmp(name, "..") == 0)
			ino = d.parent ? d.parent : d.ino;
		else
			r = kfs_dir_find(fs, NULL, &d, name, &ino, NULL);
	}
	if (!r)
		r = kfs_inode_load(fs, ino, &in);
	if (!r && !(in.flags & KFS_INODE_USED))
		r = -EUCLEAN;
	if (!r)
		to_stat(fs, &in, st);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_setattr(struct kfs_fs *fs, uint64_t ino, unsigned to_set,
		const struct kfs_stat *attr, struct kfs_stat *out)
{
	struct kfs_txn t;
	struct kfs_inode in;
	int64_t now_s;
	uint32_t now_ns;
	int r;

	pthread_mutex_lock(&fs->lock);
	if (fs->broken) {
		r = -EIO;
		goto unlock;
	}
	kfs_txn_init(&t, fs);
	kfs_now(&now_s, &now_ns);
	r = load_used(&t, ino, &in);
	if (r)
		goto abort;
	if (to_set & KFS_SET_SIZE) {
		uint64_t ns = attr->size;
		if (S_ISDIR(in.mode)) {
			r = -EISDIR;
			goto abort;
		}
		if (ns > KFS_MAX_FILE) {
			r = -EFBIG;
			goto abort;
		}
		if (ns < in.size) {
			uint64_t keep = (ns + fs->sb.au_bytes - 1) / fs->sb.au_bytes;
			r = kfs_ext_trunc(&t, &in, keep);
			if (r)
				goto abort;
			if (in.vdl > ns)
				in.vdl = ns;
		}
		in.size = ns;
		in.mtime_sec = now_s;
		in.mtime_nsec = now_ns;
	}
	if (to_set & KFS_SET_MODE)
		in.mode = (in.mode & S_IFMT) | (attr->mode & 07777);
	if (to_set & KFS_SET_UID)
		in.uid = attr->uid;
	if (to_set & KFS_SET_GID)
		in.gid = attr->gid;
	if (to_set & KFS_SET_ATIME_NOW) {
		in.atime_sec = now_s;
		in.atime_nsec = now_ns;
	} else if (to_set & KFS_SET_ATIME) {
		in.atime_sec = attr->atime.tv_sec;
		in.atime_nsec = (uint32_t)attr->atime.tv_nsec;
	}
	if (to_set & KFS_SET_MTIME_NOW) {
		in.mtime_sec = now_s;
		in.mtime_nsec = now_ns;
	} else if (to_set & KFS_SET_MTIME) {
		in.mtime_sec = attr->mtime.tv_sec;
		in.mtime_nsec = (uint32_t)attr->mtime.tv_nsec;
	}
	in.ctime_sec = now_s;
	in.ctime_nsec = now_ns;
	r = kfs_inode_store(&t, &in);
	if (r)
		goto abort;
	r = kfs_txn_commit(&t);
	if (!r && out)
		to_stat(fs, &in, out);
	goto unlock;
abort:
	kfs_txn_free(&t);
unlock:
	pthread_mutex_unlock(&fs->lock);
	return r;
}

/* ------------------------------------------------------------------ */
/* Namespace changes                                                    */
/* ------------------------------------------------------------------ */
static int do_create(struct kfs_fs *fs, uint64_t dir, const char *name, uint32_t mode,
		     uint32_t uid, uint32_t gid, int is_dir, struct kfs_stat *out)
{
	struct kfs_txn t;
	struct kfs_inode d, in;
	uint64_t x;
	int r;

	if (dot_name(name))
		return -EEXIST;
	if (strlen(name) > KFS_NAME_MAX)
		return -ENAMETOOLONG;
	pthread_mutex_lock(&fs->lock);
	if (fs->broken) {
		r = -EIO;
		goto unlock;
	}
	kfs_txn_init(&t, fs);
	r = load_dir(&t, dir, &d);
	if (r)
		goto abort;
	r = kfs_dir_find(fs, &t, &d, name, &x, NULL);
	if (r == 0) {
		r = -EEXIST;
		goto abort;
	}
	if (r != -ENOENT)
		goto abort;
	r = kfs_inode_alloc(&t, (is_dir ? S_IFDIR : S_IFREG) | (mode & 07777), uid, gid,
			    is_dir ? dir : 0, &in);
	if (r)
		goto abort;
	r = kfs_dir_add(&t, &d, name, in.ino, is_dir ? DT_DIR : DT_REG);
	if (r)
		goto abort;
	r = kfs_inode_store(&t, &d);
	if (r)
		goto abort;
	r = kfs_txn_commit(&t);
	if (!r && out)
		to_stat(fs, &in, out);
	goto unlock;
abort:
	kfs_txn_free(&t);
unlock:
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_create(struct kfs_fs *fs, uint64_t dir, const char *name, uint32_t mode,
	       uint32_t uid, uint32_t gid, struct kfs_stat *out)
{
	return do_create(fs, dir, name, mode, uid, gid, 0, out);
}

int kfs_mkdir(struct kfs_fs *fs, uint64_t dir, const char *name, uint32_t mode,
	      uint32_t uid, uint32_t gid, struct kfs_stat *out)
{
	return do_create(fs, dir, name, mode, uid, gid, 1, out);
}

/* Drop a file's last link: free it now, or at last close if it is open. */
static int drop_file(struct kfs_txn *t, struct kfs_inode *in)
{
	struct kfs_open *o = kfs_open_find(t->fs, in->ino);

	if (o && o->refs > 0) {
		in->nlink = 0;
		kfs_now(&in->ctime_sec, &in->ctime_nsec);
		return kfs_inode_store(t, in);
	}
	return kfs_inode_release(t, in);
}

int kfs_unlink(struct kfs_fs *fs, uint64_t dir, const char *name)
{
	struct kfs_txn t;
	struct kfs_inode d, in;
	uint64_t ino;
	int r;

	if (dot_name(name))
		return -EISDIR;
	pthread_mutex_lock(&fs->lock);
	if (fs->broken) {
		r = -EIO;
		goto unlock;
	}
	kfs_txn_init(&t, fs);
	r = load_dir(&t, dir, &d);
	if (!r)
		r = kfs_dir_find(fs, &t, &d, name, &ino, NULL);
	if (!r)
		r = load_used(&t, ino, &in);
	if (!r && S_ISDIR(in.mode))
		r = -EISDIR;
	if (!r)
		r = kfs_dir_remove(&t, &d, name);
	if (!r)
		r = kfs_inode_store(&t, &d);
	if (!r)
		r = drop_file(&t, &in);
	if (r) {
		kfs_txn_free(&t);
		goto unlock;
	}
	r = kfs_txn_commit(&t);
unlock:
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_rmdir(struct kfs_fs *fs, uint64_t dir, const char *name)
{
	struct kfs_txn t;
	struct kfs_inode d, in;
	uint64_t ino;
	int r;

	if (strcmp(name, ".") == 0)
		return -EINVAL;
	if (strcmp(name, "..") == 0)
		return -ENOTEMPTY;
	pthread_mutex_lock(&fs->lock);
	if (fs->broken) {
		r = -EIO;
		goto unlock;
	}
	kfs_txn_init(&t, fs);
	r = load_dir(&t, dir, &d);
	if (!r)
		r = kfs_dir_find(fs, &t, &d, name, &ino, NULL);
	if (!r)
		r = load_dir(&t, ino, &in);
	if (!r) {
		int e = kfs_dir_empty(fs, &t, &in);
		r = e < 0 ? e : (e ? 0 : -ENOTEMPTY);
	}
	if (!r)
		r = kfs_dir_remove(&t, &d, name);
	if (!r)
		r = kfs_inode_store(&t, &d);
	if (!r)
		r = kfs_inode_release(&t, &in);
	if (r) {
		kfs_txn_free(&t);
		goto unlock;
	}
	r = kfs_txn_commit(&t);
unlock:
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_rename(struct kfs_fs *fs, uint64_t odir, const char *oname,
	       uint64_t ndir, const char *nname, unsigned flags)
{
	struct kfs_txn t;
	struct kfs_inode od, nd, src, dst, *tdir;
	uint64_t sino, dino;
	uint8_t stype, dtype;
	int r, exists;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	if (dot_name(oname) || dot_name(nname))
		return -EINVAL;
	if (strlen(nname) > KFS_NAME_MAX)
		return -ENAMETOOLONG;
	pthread_mutex_lock(&fs->lock);
	if (fs->broken) {
		r = -EIO;
		goto unlock;
	}
	kfs_txn_init(&t, fs);
	r = load_dir(&t, odir, &od);
	if (r)
		goto abort;
	if (ndir != odir) {
		r = load_dir(&t, ndir, &nd);
		if (r)
			goto abort;
		tdir = &nd;
	} else {
		tdir = &od;
	}
	r = kfs_dir_find(fs, &t, &od, oname, &sino, &stype);
	if (r)
		goto abort;
	r = load_used(&t, sino, &src);
	if (r)
		goto abort;

	/* A directory may not move below itself. */
	if (S_ISDIR(src.mode) && ndir != odir) {
		uint64_t p = ndir;
		for (uint64_t steps = 0; ; steps++) {
			struct kfs_inode pi;
			if (p == sino) {
				r = -EINVAL;
				goto abort;
			}
			if (p == KFS_ROOT_INO)
				break;
			if (steps > fs->n_inodes) {
				r = -EUCLEAN;
				goto abort;
			}
			r = load_dir(&t, p, &pi);
			if (r)
				goto abort;
			p = pi.parent;
		}
	}

	r = kfs_dir_find(fs, &t, tdir, nname, &dino, &dtype);
	if (r && r != -ENOENT)
		goto abort;
	exists = (r == 0);
	r = 0;
	if (exists) {
		if (flags & RENAME_NOREPLACE) {
			r = -EEXIST;
			goto abort;
		}
		if (dino == sino)
			goto abort;   /* same file: nothing to do, r == 0 */
		r = load_used(&t, dino, &dst);
		if (r)
			goto abort;
		if (S_ISDIR(src.mode)) {
			int e;
			if (!S_ISDIR(dst.mode)) {
				r = -ENOTDIR;
				goto abort;
			}
			e = kfs_dir_empty(fs, &t, &dst);
			if (e <= 0) {
				r = e < 0 ? e : -ENOTEMPTY;
				goto abort;
			}
		} else if (S_ISDIR(dst.mode)) {
			r = -EISDIR;
			goto abort;
		}
		r = kfs_dir_remove(&t, tdir, nname);
		if (r)
			goto abort;
		r = S_ISDIR(dst.mode) ? kfs_inode_release(&t, &dst) : drop_file(&t, &dst);
		if (r)
			goto abort;
	}
	r = kfs_dir_remove(&t, &od, oname);
	if (!r)
		r = kfs_dir_add(&t, tdir, nname, sino, stype);
	if (r)
		goto abort;
	if (S_ISDIR(src.mode))
		src.parent = ndir;
	kfs_now(&src.ctime_sec, &src.ctime_nsec);
	r = kfs_inode_store(&t, &src);
	if (!r)
		r = kfs_inode_store(&t, &od);
	if (!r && ndir != odir)
		r = kfs_inode_store(&t, &nd);
	if (r)
		goto abort;
	r = kfs_txn_commit(&t);
	goto unlock;
abort:
	kfs_txn_free(&t);
unlock:
	pthread_mutex_unlock(&fs->lock);
	return r;
}

/* ------------------------------------------------------------------ */
/* Open files                                                           */
/* ------------------------------------------------------------------ */
int kfs_open(struct kfs_fs *fs, uint64_t ino)
{
	struct kfs_open *o;
	int r = 0;

	pthread_mutex_lock(&fs->lock);
	o = kfs_open_find(fs, ino);
	if (o) {
		o->refs++;
		goto unlock;
	}
	o = calloc(1, sizeof(*o));
	if (!o) {
		r = -ENOMEM;
		goto unlock;
	}
	r = kfs_inode_load(fs, ino, &o->img);
	if (!r && !(o->img.flags & KFS_INODE_USED))
		r = -ENOENT;
	if (r) {
		free(o);
		goto unlock;
	}
	o->ino = ino;
	o->refs = 1;
	o->next = fs->open;
	fs->open = o;
unlock:
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_flush(struct kfs_fs *fs, uint64_t ino)
{
	struct kfs_open *o;
	int r = 0;

	pthread_mutex_lock(&fs->lock);
	o = kfs_open_find(fs, ino);
	if (o)
		r = persist(fs, o);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_fsync(struct kfs_fs *fs, uint64_t ino)
{
	struct kfs_open *o;
	int r;

	pthread_mutex_lock(&fs->lock);
	o = kfs_open_find(fs, ino);
	if (o && o->dirty)
		r = persist(fs, o);
	else
		r = kfs_dev_flush(&fs->dev);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_release(struct kfs_fs *fs, uint64_t ino)
{
	struct kfs_open *o;
	int r = 0;

	pthread_mutex_lock(&fs->lock);
	o = kfs_open_find(fs, ino);
	if (o && --o->refs == 0)
		r = close_open(fs, o);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

/* ------------------------------------------------------------------ */
/* File data                                                            */
/* ------------------------------------------------------------------ */
/* Zero the part of a block at or beyond the valid data length. */
static void mask_vdl(uint8_t *blk, uint64_t blk_off, uint64_t vdl)
{
	if (vdl <= blk_off)
		memset(blk, 0, KFS_BLOCK);
	else if (vdl < blk_off + KFS_BLOCK)
		memset(blk + (vdl - blk_off), 0, KFS_BLOCK - (vdl - blk_off));
}

/*
 * Write [off, off + len) of a file. src == NULL writes zeros and skips
 * holes; otherwise every AU in the range must be allocated. Partial blocks
 * are read, masked at the valid data length, patched and written back.
 */
static int write_span(struct kfs_fs *fs, const struct kfs_inode *in, const uint8_t *src,
		      uint64_t len, uint64_t off, uint8_t *bounce)
{
	const uint64_t aub = fs->sb.au_bytes;
	uint64_t pos = off, end = off + len;
	int r;

	while (pos < end) {
		uint64_t au = pos / aub, au_start = au * aub;
		uint64_t piece_end = end < au_start + aub ? end : au_start + aub;
		uint64_t dev, run, a0, a1;

		if (!kfs_ext_map(in, au, &dev, &run)) {
			if (src)
				return -EIO;
			pos = piece_end;
			continue;
		}
		a0 = pos & ~(uint64_t)(KFS_BLOCK - 1);
		a1 = (piece_end + KFS_BLOCK - 1) & ~(uint64_t)(KFS_BLOCK - 1);
		for (uint64_t c0 = a0; c0 < a1;) {
			uint64_t c1 = a1 - c0 > KFS_IO_CHUNK ? c0 + KFS_IO_CHUNK : a1;
			uint64_t d0 = pos > c0 ? pos : c0;
			uint64_t d1 = piece_end < c1 ? piece_end : c1;
			uint64_t dev_c0 = kfs_au_off(&fs->sb, dev) + (c0 - au_start);
			int head = d0 > c0, tail = d1 < c1;

			if (head) {
				r = kfs_dev_read(&fs->dev, bounce, KFS_BLOCK, dev_c0);
				if (r)
					return r;
				mask_vdl(bounce, c0, in->vdl);
			}
			if (tail && (!head || c1 - KFS_BLOCK != c0)) {
				uint8_t *tb = bounce + (c1 - KFS_BLOCK - c0);
				r = kfs_dev_read(&fs->dev, tb, KFS_BLOCK, dev_c0 + (c1 - KFS_BLOCK - c0));
				if (r)
					return r;
				mask_vdl(tb, c1 - KFS_BLOCK, in->vdl);
			}
			if (src)
				memcpy(bounce + (d0 - c0), src + (d0 - off), d1 - d0);
			else
				memset(bounce + (d0 - c0), 0, d1 - d0);
			r = kfs_dev_write(&fs->dev, bounce, c1 - c0, dev_c0);
			if (r)
				return r;
			c0 = c1;
		}
		pos = piece_end;
	}
	return 0;
}

static int zero_dev(struct kfs_fs *fs, uint64_t off, uint64_t len, uint8_t **zbuf)
{
	if (!*zbuf) {
		*zbuf = kfs_balloc(KFS_IO_CHUNK);
		if (!*zbuf)
			return -ENOMEM;
	}
	while (len) {
		uint64_t n = len > KFS_IO_CHUNK ? KFS_IO_CHUNK : len;
		int r = kfs_dev_write(&fs->dev, *zbuf, n, off);
		if (r)
			return r;
		off += n;
		len -= n;
	}
	return 0;
}

/*
 * Allocate every hole in [start, end) of an open file. A hole below the
 * valid data length must read as zero once it is mapped, so the new AUs
 * are zeroed up to that length before the allocation is committed.
 * Appends (new AUs at or beyond the valid data length) need no zeroing.
 */
static int ensure_alloc(struct kfs_fs *fs, struct kfs_open *o, uint64_t start, uint64_t end)
{
	const uint64_t aub = fs->sb.au_bytes, old_vdl = o->img.vdl;
	uint64_t au0 = start / aub, au1 = (end - 1) / aub, dev, run;
	uint8_t *zbuf = NULL;
	struct kfs_txn t;
	struct kfs_inode in;
	int need = 0, r;

	for (uint64_t au = au0; au <= au1;) {
		if (!kfs_ext_map(&o->img, au, &dev, &run)) {
			need = 1;
			break;
		}
		au += run;
	}
	if (!need)
		return 0;

	kfs_txn_init(&t, fs);
	memcpy(&in, &o->img, sizeof(in));
	for (uint64_t au = au0; au <= au1;) {
		uint64_t n = 1, hint = 0;
		if (kfs_ext_map(&in, au, &dev, &run)) {
			au += run;
			continue;
		}
		while (au + n <= au1 && !kfs_ext_map(&in, au + n, &dev, &run))
			n++;
		if (au > 0 && kfs_ext_map(&in, au - 1, &dev, &run))
			hint = dev + 1;
		else if (in.nextents)
			hint = in.ext[in.nextents - 1].dev_au + in.ext[in.nextents - 1].count;
		while (n > 0) {
			uint64_t s;
			int64_t got = kfs_alloc_run(&t, hint, n, &s);
			if (got < 0) {
				r = (int)got;
				goto abort;
			}
			if (au * aub < old_vdl) {
				uint64_t zend = (au + (uint64_t)got) * aub;
				if (zend > old_vdl)
					zend = (old_vdl + KFS_BLOCK - 1) & ~(uint64_t)(KFS_BLOCK - 1);
				r = zero_dev(fs, kfs_au_off(&fs->sb, s), zend - au * aub, &zbuf);
				if (r)
					goto abort;
			}
			r = kfs_ext_add(&in, au, s, (uint64_t)got);
			if (r)
				goto abort;
			au += (uint64_t)got;
			n -= (uint64_t)got;
			hint = s + (uint64_t)got;
		}
	}
	free(zbuf);
	r = kfs_inode_store(&t, &in);
	if (r) {
		kfs_txn_free(&t);
		return r;
	}
	return kfs_txn_commit(&t);
abort:
	free(zbuf);
	kfs_txn_free(&t);
	return r;
}

int64_t kfs_write(struct kfs_fs *fs, uint64_t ino, const void *buf, size_t len, uint64_t off)
{
	struct kfs_open *o;
	uint8_t *bounce = NULL;
	int64_t r;

	if (len == 0)
		return 0;
	if (off + len < off || off + len > KFS_MAX_FILE)
		return -EFBIG;
	pthread_mutex_lock(&fs->lock);
	if (fs->broken) {
		r = -EIO;
		goto unlock;
	}
	o = kfs_open_find(fs, ino);
	if (!o) {
		r = -EBADF;
		goto unlock;
	}
	if (S_ISDIR(o->img.mode)) {
		r = -EISDIR;
		goto unlock;
	}
	bounce = kfs_balloc(KFS_IO_CHUNK);
	if (!bounce) {
		r = -ENOMEM;
		goto unlock;
	}
	r = ensure_alloc(fs, o, off, off + len);
	if (r)
		goto unlock;
	/* Bytes between the old valid data length and off must read as zero. */
	if (off > o->img.vdl) {
		r = write_span(fs, &o->img, NULL, off - o->img.vdl, o->img.vdl, bounce);
		if (r)
			goto unlock;
	}
	r = write_span(fs, &o->img, buf, len, off, bounce);
	if (r)
		goto unlock;
	if (off + len > o->img.vdl)
		o->img.vdl = off + len;
	if (off + len > o->img.size)
		o->img.size = off + len;
	kfs_now(&o->img.mtime_sec, &o->img.mtime_nsec);
	o->img.ctime_sec = o->img.mtime_sec;
	o->img.ctime_nsec = o->img.mtime_nsec;
	o->dirty = 1;
	r = (int64_t)len;
unlock:
	free(bounce);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int64_t kfs_read(struct kfs_fs *fs, uint64_t ino, void *buf, size_t len, uint64_t off)
{
	const uint64_t aub = fs->sb.au_bytes;
	struct kfs_inode in;
	uint8_t *out = buf, *bounce = NULL;
	uint64_t pos, end;
	int64_t r;

	pthread_mutex_lock(&fs->lock);
	r = kfs_inode_load(fs, ino, &in);
	if (!r && !(in.flags & KFS_INODE_USED))
		r = -ENOENT;
	if (!r && S_ISDIR(in.mode))
		r = -EISDIR;
	if (r)
		goto unlock;
	if (off >= in.size || len == 0) {
		r = 0;
		goto unlock;
	}
	if (len > in.size - off)
		len = (size_t)(in.size - off);
	bounce = kfs_balloc(KFS_IO_CHUNK);
	if (!bounce) {
		r = -ENOMEM;
		goto unlock;
	}
	pos = off;
	end = off + len;
	while (pos < end) {
		uint64_t au = pos / aub, au_start = au * aub;
		uint64_t piece_end = end < au_start + aub ? end : au_start + aub;
		uint64_t data_end = piece_end < in.vdl ? piece_end : in.vdl;
		uint64_t dev, run;

		if (pos >= in.vdl || !kfs_ext_map(&in, au, &dev, &run)) {
			memset(out + (pos - off), 0, piece_end - pos);
			pos = piece_end;
			continue;
		}
		for (uint64_t p = pos; p < data_end;) {
			uint64_t a0 = p & ~(uint64_t)(KFS_BLOCK - 1);
			uint64_t want_end = data_end - a0 > KFS_IO_CHUNK ? a0 + KFS_IO_CHUNK : data_end;
			uint64_t a1 = (want_end + KFS_BLOCK - 1) & ~(uint64_t)(KFS_BLOCK - 1);
			r = kfs_dev_read(&fs->dev, bounce, a1 - a0,
					 kfs_au_off(&fs->sb, dev) + (a0 - au_start));
			if (r)
				goto unlock;
			memcpy(out + (p - off), bounce + (p - a0), want_end - p);
			p = want_end;
		}
		if (data_end < piece_end)
			memset(out + (data_end - off), 0, piece_end - data_end);
		pos = piece_end;
	}
	r = (int64_t)len;
unlock:
	free(bounce);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

/* ------------------------------------------------------------------ */
/* Directories and statistics                                           */
/* ------------------------------------------------------------------ */
int kfs_readdir(struct kfs_fs *fs, uint64_t ino, uint64_t off, kfs_filldir_t cb, void *ctx)
{
	struct kfs_inode d;
	int r;

	pthread_mutex_lock(&fs->lock);
	r = kfs_inode_load(fs, ino, &d);
	if (!r && !(d.flags & KFS_INODE_USED))
		r = -ENOENT;
	if (!r && !S_ISDIR(d.mode))
		r = -ENOTDIR;
	if (!r)
		r = kfs_dir_iter(fs, &d, off, cb, ctx);
	pthread_mutex_unlock(&fs->lock);
	return r;
}

int kfs_statfs(struct kfs_fs *fs, struct statvfs *st)
{
	uint64_t free_aus = 0;

	pthread_mutex_lock(&fs->lock);
	for (uint32_t ag = 0; ag < fs->sb.ag_count; ag++)
		free_aus += fs->ag_free[ag];
	memset(st, 0, sizeof(*st));
	st->f_bsize = fs->sb.au_bytes;
	st->f_frsize = fs->sb.au_bytes;
	st->f_blocks = fs->sb.total_aus - fs->sb.ag_count;
	st->f_bfree = free_aus;
	st->f_bavail = free_aus;
	st->f_files = fs->n_inodes;
	st->f_ffree = fs->free_inodes;
	st->f_favail = fs->free_inodes;
	st->f_namemax = KFS_NAME_MAX;
	pthread_mutex_unlock(&fs->lock);
	return 0;
}
