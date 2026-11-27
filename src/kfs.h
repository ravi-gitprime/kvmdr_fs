/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef KFS_H
#define KFS_H

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>

#include "kfs_format.h"

/* ------------------------------------------------------------------ */
/* CRC32C and block sealing                                            */
/* ------------------------------------------------------------------ */
uint32_t kfs_crc32c(uint32_t crc, const void *buf, size_t len);

static inline void kfs_seal(void *blk)
{
	uint32_t c = kfs_crc32c(0, blk, KFS_CRC_OFF);
	memcpy((uint8_t *)blk + KFS_CRC_OFF, &c, 4);
}

static inline int kfs_sealed(const void *blk)
{
	uint32_t c;
	memcpy(&c, (const uint8_t *)blk + KFS_CRC_OFF, 4);
	return c == kfs_crc32c(0, blk, KFS_CRC_OFF);
}

/* ------------------------------------------------------------------ */
/* Device I/O. All offsets, lengths and buffers are 4096 aligned.      */
/* ------------------------------------------------------------------ */
struct kfs_dev {
	int fd;
	int direct;
	uint64_t bytes;
};

int   kfs_dev_open(struct kfs_dev *d, const char *path, int direct);
void  kfs_dev_close(struct kfs_dev *d);
int   kfs_dev_read(struct kfs_dev *d, void *buf, size_t len, uint64_t off);
int   kfs_dev_write(struct kfs_dev *d, const void *buf, size_t len, uint64_t off);
int   kfs_dev_flush(struct kfs_dev *d);
void *kfs_balloc(size_t len);   /* 4096 aligned, zeroed; NULL on failure */

/* ------------------------------------------------------------------ */
/* Filesystem state                                                    */
/* ------------------------------------------------------------------ */
struct kfs_open {
	uint64_t ino;
	int refs;
	int dirty;               /* size, vdl or times not yet persisted */
	struct kfs_inode img;    /* current inode, including pending fields */
	struct kfs_open *next;
};

/* Test hooks that simulate a crash inside a transaction commit. */
enum {
	KFS_CRASH_NONE = 0,
	KFS_CRASH_MID_JOURNAL,   /* journal record torn, nothing applied */
	KFS_CRASH_AFTER_JOURNAL, /* journal durable, nothing applied in place */
	KFS_CRASH_MID_APPLY,     /* journal durable, half applied in place */
};

struct kfs_fs {
	struct kfs_dev dev;
	struct kfs_super sb;
	uint32_t slot;           /* journal slot of this host */
	uint64_t seq;            /* last transaction sequence number */
	pthread_mutex_t lock;
	uint64_t *ag_free;       /* free AUs per allocation group */
	uint8_t *ino_used;       /* 1 if inode in use, index ino - 1 */
	uint64_t n_inodes;
	uint64_t free_inodes;
	uint64_t ino_hint;
	struct kfs_open *open;
	int broken;              /* set after a failed commit: refuse all writes */
	int crash_point;         /* test hook, KFS_CRASH_* */
};

/* ------------------------------------------------------------------ */
/* Transactions                                                        */
/* ------------------------------------------------------------------ */
struct kfs_txn_blk {
	uint64_t off;
	uint8_t *buf;
};

struct kfs_txn_ino {
	uint64_t ino;
	uint8_t used;
};

struct kfs_txn {
	struct kfs_fs *fs;
	unsigned n;
	struct kfs_txn_blk b[KFS_JDESC_MAX];
	int64_t *ag_delta;       /* applied to fs->ag_free on commit */
	unsigned nino;
	struct kfs_txn_ino ino[64]; /* inode used flag changes, applied on commit */
	unsigned nimg;
	uint64_t img_ino[64];    /* inodes written, cache refreshed on commit */
};

void kfs_txn_init(struct kfs_txn *t, struct kfs_fs *fs);
void kfs_txn_free(struct kfs_txn *t);
/* Get a block for modification. load=1 reads current content first. */
int  kfs_txn_get(struct kfs_txn *t, uint64_t off, void **blk, int load);
/* Read a block as seen by this transaction, without adding it. */
int  kfs_txn_read(struct kfs_txn *t, uint64_t off, void *out);
int  kfs_txn_commit(struct kfs_txn *t);
int  kfs_journal_replay(struct kfs_fs *fs, uint32_t slot);
uint64_t kfs_journal_base(const struct kfs_super *sb, uint32_t slot);

/* Read one metadata block from disk and verify its checksum. */
int kfs_meta_read(struct kfs_fs *fs, uint64_t off, void *out);

/* ------------------------------------------------------------------ */
/* Allocation                                                          */
/* ------------------------------------------------------------------ */
static inline uint64_t kfs_au_off(const struct kfs_super *sb, uint64_t au)
{
	return sb->ag_off + au * (uint64_t)sb->au_bytes;
}
static inline uint64_t kfs_ag_start(const struct kfs_super *sb, uint32_t ag)
{
	return (uint64_t)ag * sb->ag_aus;
}
static inline uint64_t kfs_ag_len(const struct kfs_super *sb, uint32_t ag)
{
	uint64_t s = kfs_ag_start(sb, ag), e = s + sb->ag_aus;
	if (e > sb->total_aus)
		e = sb->total_aus;
	return e - s;
}
static inline uint64_t kfs_ag_hdr_off(const struct kfs_super *sb, uint32_t ag)
{
	return kfs_au_off(sb, kfs_ag_start(sb, ag));
}
static inline uint64_t kfs_ag_bm_off(const struct kfs_super *sb, uint32_t ag, uint64_t bmblk)
{
	return kfs_ag_hdr_off(sb, ag) + (1 + bmblk) * KFS_BLOCK;
}

/* Allocate up to want contiguous AUs, preferring hint. Returns the count
 * allocated (at least 1) and sets *start, or a negative errno. */
int64_t kfs_alloc_run(struct kfs_txn *t, uint64_t hint, uint64_t want, uint64_t *start);
int     kfs_free_run(struct kfs_txn *t, uint64_t start, uint64_t count);

/* ------------------------------------------------------------------ */
/* Inodes and extents                                                  */
/* ------------------------------------------------------------------ */
static inline uint64_t kfs_inode_off(const struct kfs_super *sb, uint64_t ino)
{
	return sb->itable_off + (ino - 1) * KFS_BLOCK;
}

struct kfs_open *kfs_open_find(struct kfs_fs *fs, uint64_t ino);
int  kfs_inode_load(struct kfs_fs *fs, uint64_t ino, struct kfs_inode *out);
int  kfs_inode_txn_load(struct kfs_txn *t, uint64_t ino, struct kfs_inode *out);
int  kfs_inode_store(struct kfs_txn *t, struct kfs_inode *in);
int  kfs_inode_alloc(struct kfs_txn *t, uint32_t mode, uint32_t uid, uint32_t gid,
		     uint64_t parent, struct kfs_inode *out);
int  kfs_inode_release(struct kfs_txn *t, struct kfs_inode *in);
int  kfs_ext_map(const struct kfs_inode *in, uint64_t file_au, uint64_t *dev_au, uint64_t *run);
int  kfs_ext_add(struct kfs_inode *in, uint64_t file_au, uint64_t dev_au, uint64_t count);
int  kfs_ext_trunc(struct kfs_txn *t, struct kfs_inode *in, uint64_t from_au);
uint64_t kfs_ext_total(const struct kfs_inode *in);
void kfs_now(int64_t *sec, uint32_t *nsec);

/* ------------------------------------------------------------------ */
/* Directories                                                         */
/* ------------------------------------------------------------------ */
int kfs_dir_find(struct kfs_fs *fs, struct kfs_txn *t, const struct kfs_inode *dir,
		 const char *name, uint64_t *ino, uint8_t *type);
int kfs_dir_add(struct kfs_txn *t, struct kfs_inode *dir, const char *name,
		uint64_t ino, uint8_t type);
int kfs_dir_remove(struct kfs_txn *t, struct kfs_inode *dir, const char *name);
int kfs_dir_empty(struct kfs_fs *fs, struct kfs_txn *t, const struct kfs_inode *dir);
typedef int (*kfs_filldir_t)(void *ctx, const char *name, uint64_t ino,
			     uint32_t mode, uint64_t next_off);
int kfs_dir_iter(struct kfs_fs *fs, const struct kfs_inode *dir, uint64_t off,
		 kfs_filldir_t cb, void *ctx);

/* ------------------------------------------------------------------ */
/* Public API (fs.c). All calls take the filesystem lock.             */
/* Return 0 or a negative errno unless stated otherwise.              */
/* ------------------------------------------------------------------ */
#define KFS_MNT_NODIRECT 0x1u

struct kfs_stat {
	uint64_t ino;
	uint32_t mode;
	uint32_t nlink;
	uint32_t uid;
	uint32_t gid;
	uint64_t size;
	uint64_t blocks;         /* 512 byte units allocated */
	struct timespec atime, mtime, ctime;
};

#define KFS_SET_MODE      0x01u
#define KFS_SET_UID       0x02u
#define KFS_SET_GID       0x04u
#define KFS_SET_SIZE      0x08u
#define KFS_SET_ATIME     0x10u
#define KFS_SET_MTIME     0x20u
#define KFS_SET_ATIME_NOW 0x40u
#define KFS_SET_MTIME_NOW 0x80u

int  kfs_sb_valid(const struct kfs_super *sb, uint64_t dev_bytes);
int  kfs_mount(const char *path, unsigned flags, struct kfs_fs **out);
int  kfs_unmount(struct kfs_fs *fs);
void kfs_abandon(struct kfs_fs *fs);   /* drop state without writing (tests) */

int kfs_getattr(struct kfs_fs *fs, uint64_t ino, struct kfs_stat *st);
int kfs_lookup(struct kfs_fs *fs, uint64_t dir, const char *name, struct kfs_stat *st);
int kfs_setattr(struct kfs_fs *fs, uint64_t ino, unsigned to_set,
		const struct kfs_stat *attr, struct kfs_stat *out);
int kfs_create(struct kfs_fs *fs, uint64_t dir, const char *name, uint32_t mode,
	       uint32_t uid, uint32_t gid, struct kfs_stat *out);
int kfs_mkdir(struct kfs_fs *fs, uint64_t dir, const char *name, uint32_t mode,
	      uint32_t uid, uint32_t gid, struct kfs_stat *out);
int kfs_unlink(struct kfs_fs *fs, uint64_t dir, const char *name);
int kfs_rmdir(struct kfs_fs *fs, uint64_t dir, const char *name);
int kfs_rename(struct kfs_fs *fs, uint64_t dir, const char *name,
	       uint64_t newdir, const char *newname, unsigned flags);
int kfs_open(struct kfs_fs *fs, uint64_t ino);
int kfs_flush(struct kfs_fs *fs, uint64_t ino);
int kfs_release(struct kfs_fs *fs, uint64_t ino);
int kfs_fsync(struct kfs_fs *fs, uint64_t ino);
/* read and write return bytes transferred or a negative errno */
int64_t kfs_read(struct kfs_fs *fs, uint64_t ino, void *buf, size_t len, uint64_t off);
int64_t kfs_write(struct kfs_fs *fs, uint64_t ino, const void *buf, size_t len, uint64_t off);
int kfs_readdir(struct kfs_fs *fs, uint64_t ino, uint64_t off, kfs_filldir_t cb, void *ctx);
int kfs_statfs(struct kfs_fs *fs, struct statvfs *st);

/* ------------------------------------------------------------------ */
/* mkfs and fsck                                                       */
/* ------------------------------------------------------------------ */
struct kfs_mkfs_opts {
	const char *label;
	uint32_t au_bytes;        /* 0 = default */
	uint32_t max_hosts;       /* 0 = default */
	uint64_t journal_bytes;   /* 0 = default */
	uint64_t n_inodes;        /* 0 = automatic */
	uint32_t ag_aus;          /* 0 = default */
	int nodirect;
	int force;
};

int kfs_layout(uint64_t dev_bytes, const struct kfs_mkfs_opts *o, struct kfs_super *sb,
	       char *err, size_t errlen);
int kfs_mkfs(const char *path, const struct kfs_mkfs_opts *o, FILE *log);
/* Returns the number of problems found (0 = clean) or a negative errno. */
int kfs_fsck(const char *path, unsigned flags, FILE *out);

#endif
