/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * kvmdr_fs on-disk format, version 1.
 *
 * All metadata blocks are 4096 bytes, 4096 aligned, and end with a CRC32C
 * of their first 4092 bytes. All integers are little endian.
 *
 * Device layout (byte offsets, every region 1 MiB aligned):
 *
 *   superblock A          1 MiB    at 0
 *   sanlock lockspace     1 MiB    reserved for the cluster layer
 *   lock slots            1 MiB each, reserved for the cluster layer
 *   host journals         journal_bytes per host slot
 *   inode table           one 4096 byte block per inode
 *   allocation groups     data, in au_bytes allocation units (AUs)
 *   superblock B          last whole 1 MiB of the device
 *
 * Each allocation group (AG) reserves its first AU for an AG header block
 * followed by its free space bitmap blocks.
 */
#ifndef KFS_FORMAT_H
#define KFS_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the kvmdr_fs on-disk format is little endian; big endian hosts are not supported"
#endif

#define KFS_BLOCK            4096u
#define KFS_CRC_OFF          (KFS_BLOCK - 4u)
#define KFS_MIB              (1024ull * 1024ull)

#define KFS_SB_MAGIC         0x31534652444d564bull /* "KVMDRFS1" */
#define KFS_VERSION          1u
#define KFS_INODE_MAGIC      0x444f4e49u           /* "INOD" */
#define KFS_AG_MAGIC         0x44484741u           /* "AGHD" */
#define KFS_DIR_MAGIC        0x4b4c4244u           /* "DBLK" */
#define KFS_JHDR_MAGIC       0x5244484au           /* "JHDR" */
#define KFS_JDESC_MAGIC      0x4353444au           /* "JDSC" */
#define KFS_JCOMMIT_MAGIC    0x544d434au           /* "JCMT" */

#define KFS_ROOT_INO         1ull
#define KFS_NAME_MAX         255u

#define KFS_DEF_AU_BYTES     (1u << 20)
#define KFS_DEF_MAX_HOSTS    16u
#define KFS_DEF_JOURNAL      (64ull * KFS_MIB)
#define KFS_LOCKSPACE_BYTES  KFS_MIB
#define KFS_LOCKSLOT_BYTES   KFS_MIB
#define KFS_INODES_PER_SEG   1024u
#define KFS_DEF_AG_AUS       65536u
#define KFS_BITS_PER_BMBLOCK ((KFS_BLOCK - 4u) * 8u) /* 32736 */

/* ------------------------------------------------------------------ */
/* Superblock                                                           */
/* ------------------------------------------------------------------ */
struct kfs_super {
	uint64_t magic;
	uint32_t version;
	uint32_t block_size;      /* always KFS_BLOCK */
	uint8_t  uuid[16];
	char     label[64];
	uint64_t dev_bytes;       /* device size at mkfs time */
	uint64_t created_sec;
	uint32_t au_bytes;        /* allocation unit, power of two */
	uint32_t max_hosts;       /* journal slots */
	uint64_t journal_bytes;   /* per host slot */
	uint64_t lockspace_off;
	uint64_t lockslot_off;
	uint32_t lockslot_count;
	uint32_t lockslot_bytes;
	uint64_t journal_off;
	uint64_t itable_off;
	uint32_t iseg_count;      /* inode table segments */
	uint32_t inodes_per_seg;
	uint64_t ag_off;          /* byte offset of AU 0 */
	uint64_t total_aus;       /* AUs in the data area */
	uint32_t ag_count;
	uint32_t ag_aus;          /* AUs per full allocation group */
	uint64_t sb2_off;
	uint64_t root_ino;
	uint8_t  pad[KFS_BLOCK - 216 - 4];
	uint32_t crc;
};
_Static_assert(offsetof(struct kfs_super, pad) == 216, "superblock fields");
_Static_assert(sizeof(struct kfs_super) == KFS_BLOCK, "superblock size");

/* ------------------------------------------------------------------ */
/* Inode: one per 4096 byte block                                       */
/* ------------------------------------------------------------------ */
#define KFS_INODE_USED       0x1u

/* Maps file AUs [file_au, file_au + count) to device AUs [dev_au, ...). */
struct kfs_extent {
	uint64_t file_au;
	uint64_t dev_au;
	uint32_t count;
	uint32_t flags;
};
_Static_assert(sizeof(struct kfs_extent) == 24, "extent size");

#define KFS_INLINE_EXTENTS   164u

struct kfs_inode {
	uint32_t magic;
	uint32_t flags;           /* KFS_INODE_USED */
	uint64_t ino;
	uint64_t generation;      /* bumped on every metadata change */
	uint32_t mode;            /* S_IFREG or S_IFDIR plus permissions */
	uint32_t nlink;           /* 1 while linked, 0 when unlinked but open */
	uint32_t uid;
	uint32_t gid;
	uint64_t size;
	uint64_t vdl;             /* valid data length: bytes beyond read as zero */
	int64_t  atime_sec;
	int64_t  mtime_sec;
	int64_t  ctime_sec;
	uint32_t atime_nsec;
	uint32_t mtime_nsec;
	uint32_t ctime_nsec;
	uint32_t nextents;
	uint64_t parent;          /* directories: parent directory inode */
	uint64_t write_owner;     /* cluster layer: owning host_id, 0 if none */
	uint64_t write_owner_gen; /* cluster layer: owner's host generation */
	uint64_t reserved[2];
	struct kfs_extent ext[KFS_INLINE_EXTENTS];
	uint8_t  pad[20];
	uint32_t crc;
};
_Static_assert(offsetof(struct kfs_inode, ext) == 136, "inode fields");
_Static_assert(sizeof(struct kfs_inode) == KFS_BLOCK, "inode size");

/* ------------------------------------------------------------------ */
/* Directory block: 15 fixed size entries                               */
/* ------------------------------------------------------------------ */
#define KFS_DIRENTS_PER_BLOCK 15u

struct kfs_dirent {
	uint64_t ino;             /* 0 means free */
	uint8_t  name_len;
	uint8_t  type;            /* DT_REG or DT_DIR */
	uint8_t  pad[6];
	char     name[256];       /* NUL terminated */
};
_Static_assert(sizeof(struct kfs_dirent) == 272, "dirent size");

struct kfs_dirblock {
	uint32_t magic;
	uint32_t used;
	struct kfs_dirent e[KFS_DIRENTS_PER_BLOCK];
	uint32_t pad;
	uint32_t crc;
};
_Static_assert(sizeof(struct kfs_dirblock) == KFS_BLOCK, "dirblock size");

/* ------------------------------------------------------------------ */
/* Allocation group header; bitmap blocks follow it                     */
/* ------------------------------------------------------------------ */
struct kfs_aghdr {
	uint32_t magic;
	uint32_t ag;
	uint64_t start_au;
	uint64_t nr_aus;
	uint64_t free_aus;
	uint8_t  pad[KFS_BLOCK - 32 - 4];
	uint32_t crc;
};
_Static_assert(sizeof(struct kfs_aghdr) == KFS_BLOCK, "ag header size");

/* ------------------------------------------------------------------ */
/* Journal (one slot per host)                                          */
/*   block 0     slot header                                            */
/*   block 1     descriptor of the last transaction                     */
/*   block 2..   block images                                           */
/*   block n+2   commit record                                          */
/* ------------------------------------------------------------------ */
#define KFS_JDESC_MAX        507u

struct kfs_jhdr {
	uint32_t magic;
	uint32_t slot;
	uint8_t  uuid[16];
	uint8_t  pad[KFS_BLOCK - 24 - 4];
	uint32_t crc;
};
_Static_assert(sizeof(struct kfs_jhdr) == KFS_BLOCK, "journal header size");

struct kfs_jdesc {
	uint32_t magic;
	uint32_t nblocks;
	uint64_t seq;
	uint8_t  uuid[16];
	uint64_t off[KFS_JDESC_MAX];
	uint32_t pad;
	uint32_t crc;
};
_Static_assert(sizeof(struct kfs_jdesc) == KFS_BLOCK, "journal descriptor size");

struct kfs_jcommit {
	uint32_t magic;
	uint32_t nblocks;
	uint64_t seq;
	uint8_t  uuid[16];
	uint32_t payload_crc;     /* CRC32C of descriptor plus all images */
	uint8_t  pad[KFS_BLOCK - 36 - 4];
	uint32_t crc;
};
_Static_assert(sizeof(struct kfs_jcommit) == KFS_BLOCK, "journal commit size");

#endif
