/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Layout calculation and formatting. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "kfs.h"

static uint64_t round_up(uint64_t v, uint64_t a)
{
	return (v + a - 1) / a * a;
}

int kfs_layout(uint64_t dev_bytes, const struct kfs_mkfs_opts *o, struct kfs_super *sb,
	       char *err, size_t errlen)
{
	uint32_t au = o->au_bytes ? o->au_bytes : KFS_DEF_AU_BYTES;
	uint32_t hosts = o->max_hosts ? o->max_hosts : KFS_DEF_MAX_HOSTS;
	uint64_t jb = o->journal_bytes ? o->journal_bytes : KFS_DEF_JOURNAL;
	uint32_t ag_aus = o->ag_aus ? o->ag_aus : KFS_DEF_AG_AUS;
	uint64_t usable = dev_bytes / KFS_MIB * KFS_MIB, n_inodes, base, max_ags, total;

	memset(sb, 0, sizeof(*sb));
	if (au < 64u * 1024u || au > 64u * 1024u * 1024u || (au & (au - 1))) {
		snprintf(err, errlen, "allocation unit must be a power of two from 64 KiB to 64 MiB");
		return -EINVAL;
	}
	if (hosts < 1 || hosts > 64) {
		snprintf(err, errlen, "maximum hosts must be 1 to 64");
		return -EINVAL;
	}
	if (jb % KFS_MIB || jb < 4 * KFS_MIB) {
		snprintf(err, errlen, "journal size must be whole MiB, at least 4 MiB");
		return -EINVAL;
	}
	if (ag_aus < 16 ||
	    (1 + (ag_aus + KFS_BITS_PER_BMBLOCK - 1) / KFS_BITS_PER_BMBLOCK) * KFS_BLOCK >
		    (au < KFS_MIB ? au : KFS_MIB)) {
		snprintf(err, errlen, "allocation group size does not fit its bitmap in one unit");
		return -EINVAL;
	}
	if (usable < 64 * KFS_MIB) {
		snprintf(err, errlen, "device too small (minimum 64 MiB)");
		return -EINVAL;
	}

	n_inodes = o->n_inodes ? o->n_inodes : usable / (64 * KFS_MIB);
	if (n_inodes < 1024)
		n_inodes = 1024;
	if (n_inodes > 4194304)
		n_inodes = 4194304;
	n_inodes = round_up(n_inodes, KFS_INODES_PER_SEG);

	sb->magic = KFS_SB_MAGIC;
	sb->version = KFS_VERSION;
	sb->block_size = KFS_BLOCK;
	sb->dev_bytes = dev_bytes;
	sb->au_bytes = au;
	sb->max_hosts = hosts;
	sb->journal_bytes = jb;
	sb->lockspace_off = KFS_MIB;
	sb->lockslot_off = 2 * KFS_MIB;
	sb->lockslot_bytes = KFS_LOCKSLOT_BYTES;
	sb->iseg_count = (uint32_t)(n_inodes / KFS_INODES_PER_SEG);
	sb->inodes_per_seg = KFS_INODES_PER_SEG;
	sb->sb2_off = usable - KFS_MIB;
	sb->root_ino = KFS_ROOT_INO;

	/* Reserve lock slots for the most AGs the device could need. */
	base = sb->lockslot_off + (uint64_t)hosts * jb + n_inodes * KFS_BLOCK +
	       (1ull + sb->iseg_count) * KFS_MIB;
	if (base + 16ull * au >= sb->sb2_off) {
		snprintf(err, errlen, "device too small for %u hosts with %llu MiB journals",
			 hosts, (unsigned long long)(jb / KFS_MIB));
		return -EINVAL;
	}
	max_ags = ((sb->sb2_off - base) / au + ag_aus - 1) / ag_aus;
	sb->lockslot_count = (uint32_t)(1 + max_ags + sb->iseg_count);
	sb->journal_off = sb->lockslot_off + (uint64_t)sb->lockslot_count * KFS_MIB;
	sb->itable_off = sb->journal_off + (uint64_t)hosts * jb;
	sb->ag_off = round_up(sb->itable_off + n_inodes * KFS_BLOCK, au);
	if (sb->ag_off + 16ull * au > sb->sb2_off) {
		snprintf(err, errlen, "device too small");
		return -EINVAL;
	}
	total = (sb->sb2_off - sb->ag_off) / au;
	sb->total_aus = total;
	sb->ag_aus = ag_aus;
	sb->ag_count = (uint32_t)((total + ag_aus - 1) / ag_aus);
	if (sb->ag_count > max_ags) {
		snprintf(err, errlen, "internal layout error");
		return -EINVAL;
	}
	return 0;
}

static int write_zero(struct kfs_dev *d, uint8_t *zero, uint64_t off, uint64_t len)
{
	while (len) {
		uint64_t n = len > KFS_MIB ? KFS_MIB : len;
		int r = kfs_dev_write(d, zero, n, off);
		if (r)
			return r;
		off += n;
		len -= n;
	}
	return 0;
}

static void make_uuid(uint8_t *u)
{
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	ssize_t got = -1;

	if (fd >= 0) {
		got = read(fd, u, 16);
		close(fd);
	}
	if (got != 16) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		for (int i = 0; i < 16; i++)
			u[i] = (uint8_t)((ts.tv_nsec >> (i % 8)) ^ (ts.tv_sec >> (i % 4)) ^ (i * 37));
	}
	u[6] = (uint8_t)((u[6] & 0x0f) | 0x40);
	u[8] = (uint8_t)((u[8] & 0x3f) | 0x80);
}

int kfs_mkfs(const char *path, const struct kfs_mkfs_opts *o, FILE *log)
{
	struct kfs_dev dev;
	struct kfs_super *sb = NULL;
	uint8_t *mib = NULL, *blk = NULL;
	char err[160];
	int64_t now_s;
	uint32_t now_ns;
	int r;

	r = kfs_dev_open(&dev, path, !o->nodirect);
	if (r) {
		if (log)
			fprintf(log, "mkfs: cannot open %s: %s\n", path, strerror(-r));
		return r;
	}
	sb = kfs_balloc(KFS_BLOCK);
	mib = kfs_balloc(KFS_MIB);
	blk = kfs_balloc(KFS_BLOCK);
	if (!sb || !mib || !blk) {
		r = -ENOMEM;
		goto out;
	}
	r = kfs_layout(dev.bytes, o, sb, err, sizeof(err));
	if (r) {
		if (log)
			fprintf(log, "mkfs: %s\n", err);
		goto out;
	}
	if (!o->force) {
		r = kfs_dev_read(&dev, blk, KFS_BLOCK, 0);
		if (r)
			goto out;
		if (((struct kfs_super *)blk)->magic == KFS_SB_MAGIC) {
			if (log)
				fprintf(log, "mkfs: %s already holds kvmdr_fs; use --force to overwrite\n",
					path);
			r = -EEXIST;
			goto out;
		}
	}
	make_uuid(sb->uuid);
	if (o->label)
		snprintf(sb->label, sizeof(sb->label), "%s", o->label);
	kfs_now(&now_s, &now_ns);
	sb->created_sec = (uint64_t)now_s;

	/* Superblock region, lockspace and lock slots start zeroed. */
	r = write_zero(&dev, mib, 0, sb->journal_off);
	if (r)
		goto out;

	/* Journal slots: header, and no transaction. */
	for (uint32_t s = 0; s < sb->max_hosts; s++) {
		uint64_t base = kfs_journal_base(sb, s);
		struct kfs_jhdr *h = (struct kfs_jhdr *)blk;
		r = write_zero(&dev, mib, base, KFS_MIB);
		if (r)
			goto out;
		memset(blk, 0, KFS_BLOCK);
		h->magic = KFS_JHDR_MAGIC;
		h->slot = s;
		memcpy(h->uuid, sb->uuid, 16);
		kfs_seal(h);
		r = kfs_dev_write(&dev, blk, KFS_BLOCK, base);
		if (r)
			goto out;
	}

	/* Inode table: every inode free except the root directory. */
	{
		uint64_t n = (uint64_t)sb->iseg_count * sb->inodes_per_seg;
		const uint64_t per = KFS_MIB / KFS_BLOCK;
		for (uint64_t first = 1; first <= n; first += per) {
			uint64_t cnt = n - first + 1 > per ? per : n - first + 1;
			memset(mib, 0, KFS_MIB);
			for (uint64_t k = 0; k < cnt; k++) {
				struct kfs_inode *in = (struct kfs_inode *)(mib + k * KFS_BLOCK);
				in->magic = KFS_INODE_MAGIC;
				in->ino = first + k;
				if (in->ino == KFS_ROOT_INO) {
					in->flags = KFS_INODE_USED;
					in->mode = S_IFDIR | 0755;
					in->nlink = 1;
					in->uid = (uint32_t)getuid();
					in->gid = (uint32_t)getgid();
					in->parent = KFS_ROOT_INO;
					in->generation = 1;
					in->atime_sec = in->mtime_sec = in->ctime_sec = now_s;
					in->atime_nsec = in->mtime_nsec = in->ctime_nsec = now_ns;
				}
				kfs_seal(in);
			}
			r = kfs_dev_write(&dev, mib, cnt * KFS_BLOCK, kfs_inode_off(sb, first));
			if (r)
				goto out;
		}
	}

	/* Allocation groups: header plus bitmap, AU 0 of each AG reserved. */
	for (uint32_t ag = 0; ag < sb->ag_count; ag++) {
		uint64_t len = kfs_ag_len(sb, ag);
		uint64_t nbm = (len + KFS_BITS_PER_BMBLOCK - 1) / KFS_BITS_PER_BMBLOCK;
		struct kfs_aghdr *h = (struct kfs_aghdr *)mib;
		memset(mib, 0, (1 + nbm) * KFS_BLOCK);
		h->magic = KFS_AG_MAGIC;
		h->ag = ag;
		h->start_au = kfs_ag_start(sb, ag);
		h->nr_aus = len;
		h->free_aus = len - 1;
		kfs_seal(h);
		mib[KFS_BLOCK] |= 1;   /* AU 0 of the AG */
		for (uint64_t b = 0; b < nbm; b++)
			kfs_seal(mib + (1 + b) * KFS_BLOCK);
		r = kfs_dev_write(&dev, mib, (1 + nbm) * KFS_BLOCK, kfs_ag_hdr_off(sb, ag));
		if (r)
			goto out;
	}

	/* Backup superblock, then flush, then the primary last. */
	kfs_seal(sb);
	memset(mib, 0, KFS_MIB);
	r = write_zero(&dev, mib, sb->sb2_off, KFS_MIB);
	if (!r)
		r = kfs_dev_write(&dev, sb, KFS_BLOCK, sb->sb2_off);
	if (!r)
		r = kfs_dev_flush(&dev);
	if (!r)
		r = kfs_dev_write(&dev, sb, KFS_BLOCK, 0);
	if (!r)
		r = kfs_dev_flush(&dev);
	if (!r && log) {
		uint64_t data = (sb->total_aus - sb->ag_count) * (uint64_t)sb->au_bytes;
		fprintf(log,
			"kvmdr_fs created on %s\n"
			"  data space      %llu MiB in %u allocation groups\n"
			"  allocation unit %u KiB\n"
			"  inodes          %llu\n"
			"  host slots      %u (journal %llu MiB each)\n",
			path, (unsigned long long)(data / KFS_MIB), sb->ag_count,
			sb->au_bytes / 1024,
			(unsigned long long)sb->iseg_count * sb->inodes_per_seg, sb->max_hosts,
			(unsigned long long)(sb->journal_bytes / KFS_MIB));
	}
out:
	free(sb);
	free(mib);
	free(blk);
	kfs_dev_close(&dev);
	return r;
}
