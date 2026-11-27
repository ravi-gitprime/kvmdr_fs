/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Block device access. Everything is 4096 aligned so O_DIRECT works. */
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kfs.h"

int kfs_dev_open(struct kfs_dev *d, const char *path, int direct)
{
	struct stat st;
	int flags = O_RDWR | O_CLOEXEC;

	memset(d, 0, sizeof(*d));
	d->fd = -1;
	if (direct)
		flags |= O_DIRECT;
	d->fd = open(path, flags);
	if (d->fd < 0)
		return -errno;
	d->direct = direct;
	if (fstat(d->fd, &st) < 0)
		goto fail;
	if (S_ISBLK(st.st_mode)) {
		if (ioctl(d->fd, BLKGETSIZE64, &d->bytes) < 0)
			goto fail;
	} else if (S_ISREG(st.st_mode)) {
		d->bytes = (uint64_t)st.st_size;
	} else {
		errno = ENODEV;
		goto fail;
	}
	return 0;
fail: {
		int e = errno;
		close(d->fd);
		d->fd = -1;
		return -e;
	}
}

void kfs_dev_close(struct kfs_dev *d)
{
	if (d->fd >= 0)
		close(d->fd);
	d->fd = -1;
}

static int aligned(const void *buf, size_t len, uint64_t off)
{
	return ((uintptr_t)buf % KFS_BLOCK) == 0 && (len % KFS_BLOCK) == 0 &&
	       (off % KFS_BLOCK) == 0;
}

int kfs_dev_read(struct kfs_dev *d, void *buf, size_t len, uint64_t off)
{
	uint8_t *p = buf;

	if (!aligned(buf, len, off))
		return -EINVAL;
	if (off + len > d->bytes || off + len < off)
		return -EIO;
	while (len) {
		ssize_t r = pread(d->fd, p, len, (off_t)off);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return -EIO;
		p += r;
		len -= (size_t)r;
		off += (uint64_t)r;
	}
	return 0;
}

int kfs_dev_write(struct kfs_dev *d, const void *buf, size_t len, uint64_t off)
{
	const uint8_t *p = buf;

	if (!aligned(buf, len, off))
		return -EINVAL;
	if (off + len > d->bytes || off + len < off)
		return -EIO;
	while (len) {
		ssize_t r = pwrite(d->fd, p, len, (off_t)off);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return -EIO;
		p += r;
		len -= (size_t)r;
		off += (uint64_t)r;
	}
	return 0;
}

int kfs_dev_flush(struct kfs_dev *d)
{
	if (fdatasync(d->fd) < 0)
		return -errno;
	return 0;
}

void *kfs_balloc(size_t len)
{
	void *p = NULL;

	if (len == 0)
		len = KFS_BLOCK;
	if (posix_memalign(&p, KFS_BLOCK, len) != 0)
		return NULL;
	memset(p, 0, len);
	return p;
}
