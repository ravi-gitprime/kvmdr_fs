/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Read-only check. Exit 0 clean, 1 problems found, 8 operational error. */
#include <getopt.h>
#include <stdio.h>
#include <string.h>

#include "kfs.h"

int main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "no-direct", no_argument, NULL, 'n' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	unsigned flags = 0;
	int c, r;

	while ((c = getopt_long(argc, argv, "h", lo, NULL)) != -1) {
		switch (c) {
		case 'n': flags |= KFS_MNT_NODIRECT; break;
		case 'h':
			printf("usage: fsck.kvmdr_fs [--no-direct] DEVICE\n");
			return 0;
		default:
			return 8;
		}
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: fsck.kvmdr_fs [--no-direct] DEVICE\n");
		return 8;
	}
	r = kfs_fsck(argv[optind], flags, stdout);
	if (r < 0) {
		fprintf(stderr, "fsck.kvmdr_fs: %s: %s\n", argv[optind], strerror(-r));
		return 8;
	}
	return r ? 1 : 0;
}
