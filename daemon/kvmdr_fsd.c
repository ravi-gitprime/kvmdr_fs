/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * kvmdr_fsd: mounts a kvmdr_fs LUN through FUSE (low level API).
 *
 *   kvmdr_fsd [options] DEVICE MOUNTPOINT
 *
 * Files are opened in direct I/O mode and attribute/entry caching is off,
 * so the kernel never serves data or names this daemon has not confirmed.
 */
#define FUSE_USE_VERSION 34

#include <errno.h>
#include <fuse_lowlevel.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kfs.h"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif

static struct kfs_fs *FS(fuse_req_t req)
{
	return fuse_req_userdata(req);
}

static void to_st(struct kfs_fs *fs, const struct kfs_stat *k, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = k->ino;
	st->st_mode = k->mode;
	st->st_nlink = k->nlink;
	st->st_uid = k->uid;
	st->st_gid = k->gid;
	st->st_size = (off_t)k->size;
	st->st_blocks = (blkcnt_t)k->blocks;
	st->st_blksize = (blksize_t)fs->sb.au_bytes;
	st->st_atim = k->atime;
	st->st_mtim = k->mtime;
	st->st_ctim = k->ctime;
}

static void reply_entry(fuse_req_t req, const struct kfs_stat *k)
{
	struct fuse_entry_param e;

	memset(&e, 0, sizeof(e));
	e.ino = k->ino;
	e.generation = 1;
	e.attr_timeout = 0.0;
	e.entry_timeout = 0.0;
	to_st(FS(req), k, &e.attr);
	fuse_reply_entry(req, &e);
}

static void op_init(void *userdata, struct fuse_conn_info *conn)
{
	(void)userdata;
	conn->max_write = 1u << 20;
	conn->want &= ~FUSE_CAP_WRITEBACK_CACHE;
}

static void op_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct kfs_stat k;
	int r = kfs_lookup(FS(req), parent, name, &k);

	if (r)
		fuse_reply_err(req, -r);
	else
		reply_entry(req, &k);
}

static void op_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup)
{
	(void)ino;
	(void)nlookup;
	fuse_reply_none(req);
}

static void op_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct kfs_stat k;
	struct stat st;
	int r = kfs_getattr(FS(req), ino, &k);

	(void)fi;
	if (r) {
		fuse_reply_err(req, -r);
		return;
	}
	to_st(FS(req), &k, &st);
	fuse_reply_attr(req, &st, 0.0);
}

static void op_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
		       struct fuse_file_info *fi)
{
	struct kfs_stat a, out;
	struct stat st;
	unsigned set = 0;
	int r;

	(void)fi;
	memset(&a, 0, sizeof(a));
	if (to_set & FUSE_SET_ATTR_MODE) {
		set |= KFS_SET_MODE;
		a.mode = attr->st_mode;
	}
	if (to_set & FUSE_SET_ATTR_UID) {
		set |= KFS_SET_UID;
		a.uid = attr->st_uid;
	}
	if (to_set & FUSE_SET_ATTR_GID) {
		set |= KFS_SET_GID;
		a.gid = attr->st_gid;
	}
	if (to_set & FUSE_SET_ATTR_SIZE) {
		set |= KFS_SET_SIZE;
		a.size = (uint64_t)attr->st_size;
	}
	if (to_set & FUSE_SET_ATTR_ATIME_NOW)
		set |= KFS_SET_ATIME_NOW;
	else if (to_set & FUSE_SET_ATTR_ATIME) {
		set |= KFS_SET_ATIME;
		a.atime = attr->st_atim;
	}
	if (to_set & FUSE_SET_ATTR_MTIME_NOW)
		set |= KFS_SET_MTIME_NOW;
	else if (to_set & FUSE_SET_ATTR_MTIME) {
		set |= KFS_SET_MTIME;
		a.mtime = attr->st_mtim;
	}
	r = kfs_setattr(FS(req), ino, set, &a, &out);
	if (r) {
		fuse_reply_err(req, -r);
		return;
	}
	to_st(FS(req), &out, &st);
	fuse_reply_attr(req, &st, 0.0);
}

static void op_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode)
{
	const struct fuse_ctx *c = fuse_req_ctx(req);
	struct kfs_stat k;
	int r = kfs_mkdir(FS(req), parent, name, mode, c->uid, c->gid, &k);

	if (r)
		fuse_reply_err(req, -r);
	else
		reply_entry(req, &k);
}

static void op_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
		     dev_t rdev)
{
	const struct fuse_ctx *c = fuse_req_ctx(req);
	struct kfs_stat k;
	int r;

	(void)rdev;
	if (!S_ISREG(mode)) {
		fuse_reply_err(req, EPERM);   /* special files are not supported */
		return;
	}
	r = kfs_create(FS(req), parent, name, mode, c->uid, c->gid, &k);
	if (r)
		fuse_reply_err(req, -r);
	else
		reply_entry(req, &k);
}

static void op_unlink(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	fuse_reply_err(req, -kfs_unlink(FS(req), parent, name));
}

static void op_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	fuse_reply_err(req, -kfs_rmdir(FS(req), parent, name));
}

static void op_rename(fuse_req_t req, fuse_ino_t parent, const char *name,
		      fuse_ino_t newparent, const char *newname, unsigned int flags)
{
	if (flags & ~RENAME_NOREPLACE) {
		fuse_reply_err(req, EINVAL);
		return;
	}
	fuse_reply_err(req, -kfs_rename(FS(req), parent, name, newparent, newname, flags));
}

static void op_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct kfs_stat k;
	int r = kfs_getattr(FS(req), ino, &k);

	if (!r && S_ISDIR(k.mode))
		r = -EISDIR;
	if (!r)
		r = kfs_open(FS(req), ino);
	if (r) {
		fuse_reply_err(req, -r);
		return;
	}
	fi->direct_io = 1;
	fi->keep_cache = 0;
	fuse_reply_open(req, fi);
}

static void op_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
		      struct fuse_file_info *fi)
{
	const struct fuse_ctx *c = fuse_req_ctx(req);
	struct fuse_entry_param e;
	struct kfs_stat k;
	int r = kfs_create(FS(req), parent, name, mode, c->uid, c->gid, &k);

	if (!r)
		r = kfs_open(FS(req), k.ino);
	if (r) {
		fuse_reply_err(req, -r);
		return;
	}
	memset(&e, 0, sizeof(e));
	e.ino = k.ino;
	e.generation = 1;
	to_st(FS(req), &k, &e.attr);
	fi->direct_io = 1;
	fi->keep_cache = 0;
	fuse_reply_create(req, &e, fi);
}

static void op_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
		    struct fuse_file_info *fi)
{
	char *buf = malloc(size ? size : 1);
	int64_t n;

	(void)fi;
	if (!buf) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	n = kfs_read(FS(req), ino, buf, size, (uint64_t)off);
	if (n < 0)
		fuse_reply_err(req, (int)-n);
	else
		fuse_reply_buf(req, buf, (size_t)n);
	free(buf);
}

static void op_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size,
		     off_t off, struct fuse_file_info *fi)
{
	int64_t n = kfs_write(FS(req), ino, buf, size, (uint64_t)off);

	(void)fi;
	if (n < 0)
		fuse_reply_err(req, (int)-n);
	else
		fuse_reply_write(req, (size_t)n);
}

static void op_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	(void)fi;
	fuse_reply_err(req, -kfs_flush(FS(req), ino));
}

static void op_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	(void)fi;
	fuse_reply_err(req, -kfs_release(FS(req), ino));
}

static void op_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi)
{
	(void)datasync;
	(void)fi;
	fuse_reply_err(req, -kfs_fsync(FS(req), ino));
}

struct rd {
	fuse_req_t req;
	char *buf;
	size_t size, pos;
};

static int rd_fill(void *ctx, const char *name, uint64_t ino, uint32_t mode, uint64_t next)
{
	struct rd *r = ctx;
	struct stat st;
	size_t need = fuse_add_direntry(r->req, NULL, 0, name, NULL, 0);

	if (r->pos + need > r->size)
		return 1;
	memset(&st, 0, sizeof(st));
	st.st_ino = ino;
	st.st_mode = mode;
	fuse_add_direntry(r->req, r->buf + r->pos, r->size - r->pos, name, &st, (off_t)next);
	r->pos += need;
	return 0;
}

static void op_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
		       struct fuse_file_info *fi)
{
	struct rd r = { .req = req, .size = size, .pos = 0 };
	int e;

	(void)fi;
	r.buf = malloc(size ? size : 1);
	if (!r.buf) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	e = kfs_readdir(FS(req), ino, (uint64_t)off, rd_fill, &r);
	if (e)
		fuse_reply_err(req, -e);
	else
		fuse_reply_buf(req, r.buf, r.pos);
	free(r.buf);
}

static void op_statfs(fuse_req_t req, fuse_ino_t ino)
{
	struct statvfs st;

	(void)ino;
	kfs_statfs(FS(req), &st);
	fuse_reply_statfs(req, &st);
}

static const struct fuse_lowlevel_ops ops = {
	.init = op_init,
	.lookup = op_lookup,
	.forget = op_forget,
	.getattr = op_getattr,
	.setattr = op_setattr,
	.mknod = op_mknod,
	.mkdir = op_mkdir,
	.unlink = op_unlink,
	.rmdir = op_rmdir,
	.rename = op_rename,
	.open = op_open,
	.read = op_read,
	.write = op_write,
	.flush = op_flush,
	.release = op_release,
	.fsync = op_fsync,
	.readdir = op_readdir,
	.statfs = op_statfs,
	.create = op_create,
};

struct conf {
	char *device;
	int nodirect;
};

static const struct fuse_opt conf_opts[] = {
	{ "--no-direct", offsetof(struct conf, nodirect), 1 },
	{ "nodirect", offsetof(struct conf, nodirect), 1 },
	FUSE_OPT_END
};

static int conf_proc(void *data, const char *arg, int key, struct fuse_args *outargs)
{
	struct conf *c = data;

	(void)outargs;
	if (key == FUSE_OPT_KEY_NONOPT && !c->device) {
		c->device = strdup(arg);
		return 0;
	}
	return 1;
}

static void usage(const char *prog)
{
	printf("usage: %s [options] DEVICE MOUNTPOINT\n"
	       "  --no-direct, -o nodirect   buffered device I/O (image files on filesystems\n"
	       "                             without O_DIRECT)\n\n", prog);
}

int main(int argc, char *argv[])
{
	struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
	struct fuse_cmdline_opts opts;
	struct fuse_session *se;
	struct conf conf;
	struct kfs_fs *fs = NULL;
	char *dev = NULL;
	int ret = 1, r;

	memset(&conf, 0, sizeof(conf));
	memset(&opts, 0, sizeof(opts));
	if (fuse_opt_parse(&args, &conf, conf_opts, conf_proc) == -1)
		return 1;
	if (fuse_parse_cmdline(&args, &opts) != 0)
		goto out_args;
	if (opts.show_help) {
		usage(argv[0]);
		fuse_cmdline_help();
		fuse_lowlevel_help();
		ret = 0;
		goto out_args;
	}
	if (opts.show_version) {
		fuse_lowlevel_version();
		ret = 0;
		goto out_args;
	}
	if (!conf.device || !opts.mountpoint) {
		usage(argv[0]);
		goto out_args;
	}
	dev = realpath(conf.device, NULL);
	if (!dev) {
		fprintf(stderr, "kvmdr_fsd: %s: %s\n", conf.device, strerror(errno));
		goto out_args;
	}
	r = kfs_mount(dev, conf.nodirect ? KFS_MNT_NODIRECT : 0, &fs);
	if (r) {
		fprintf(stderr, "kvmdr_fsd: cannot mount %s: %s\n", dev,
			r == -EINVAL ? "not a kvmdr_fs device" : strerror(-r));
		goto out_args;
	}
	if (!strchr(dev, ',')) {
		char *o = malloc(strlen(dev) + 16);
		if (o) {
			sprintf(o, "-ofsname=%s", dev);
			fuse_opt_add_arg(&args, o);
			free(o);
		}
	}
	fuse_opt_add_arg(&args, "-osubtype=kvmdr_fs");
	fuse_opt_add_arg(&args, "-odefault_permissions");

	se = fuse_session_new(&args, &ops, sizeof(ops), fs);
	if (!se)
		goto out_fs;
	if (fuse_set_signal_handlers(se) != 0)
		goto out_se;
	if (fuse_session_mount(se, opts.mountpoint) != 0)
		goto out_sig;
	fuse_daemonize(opts.foreground);
	ret = fuse_session_loop(se) ? 1 : 0;
	fuse_session_unmount(se);
out_sig:
	fuse_remove_signal_handlers(se);
out_se:
	fuse_session_destroy(se);
out_fs:
	r = kfs_unmount(fs);
	if (r) {
		fprintf(stderr, "kvmdr_fsd: unmount: %s\n", strerror(-r));
		ret = 1;
	}
out_args:
	free(dev);
	free(conf.device);
	free(opts.mountpoint);
	fuse_opt_free_args(&args);
	return ret;
}
