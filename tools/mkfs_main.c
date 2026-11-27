/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kfs.h"

static void usage(FILE *f)
{
	fprintf(f,
		"usage: mkfs.kvmdr_fs [options] DEVICE\n"
		"  -L, --label NAME        filesystem label\n"
		"  -a, --au-kib N          allocation unit in KiB (default 1024)\n"
		"  -H, --hosts N           host slots (default 16)\n"
		"  -j, --journal-mib N     journal per host in MiB (default 64)\n"
		"  -i, --inodes N          number of inodes (default: one per 64 MiB, min 1024)\n"
		"  -g, --ag-units N        allocation units per group (default 65536)\n"
		"      --no-direct         use buffered I/O (for files on filesystems without O_DIRECT)\n"
		"  -f, --force             overwrite an existing kvmdr_fs\n");
}

int main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "label", required_argument, NULL, 'L' },
		{ "au-kib", required_argument, NULL, 'a' },
		{ "hosts", required_argument, NULL, 'H' },
		{ "journal-mib", required_argument, NULL, 'j' },
		{ "inodes", required_argument, NULL, 'i' },
		{ "ag-units", required_argument, NULL, 'g' },
		{ "no-direct", no_argument, NULL, 'n' },
		{ "force", no_argument, NULL, 'f' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct kfs_mkfs_opts o;
	int c, r;

	memset(&o, 0, sizeof(o));
	while ((c = getopt_long(argc, argv, "L:a:H:j:i:g:fh", lo, NULL)) != -1) {
		switch (c) {
		case 'L': o.label = optarg; break;
		case 'a': o.au_bytes = (uint32_t)strtoul(optarg, NULL, 10) * 1024u; break;
		case 'H': o.max_hosts = (uint32_t)strtoul(optarg, NULL, 10); break;
		case 'j': o.journal_bytes = strtoull(optarg, NULL, 10) * KFS_MIB; break;
		case 'i': o.n_inodes = strtoull(optarg, NULL, 10); break;
		case 'g': o.ag_aus = (uint32_t)strtoul(optarg, NULL, 10); break;
		case 'n': o.nodirect = 1; break;
		case 'f': o.force = 1; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (optind != argc - 1) {
		usage(stderr);
		return 2;
	}
	r = kfs_mkfs(argv[optind], &o, stdout);
	return r ? 1 : 0;
}
