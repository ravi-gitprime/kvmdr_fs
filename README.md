# kvmdr_fs

Shared filesystem for SAN LUNs (iSCSI and FC) across KVM hosts, built on FUSE.

The goal: several Linux hosts mount the same LUN for reading and writing at
the same time, the way they share an NFS export, but with direct block access
and no file server in between. Locks live on the LUN itself (sanlock) and
failed hosts are fenced with SCSI-3 persistent reservations, so hosts need no
network link to each other and no host is ever rebooted to fence it.

## Status

**Early development. Do not use it for data you care about.**

Done (single host):

* `mkfs.kvmdr_fs`, `fsck.kvmdr_fs` (read only check) and `kvmdr_fsd` (FUSE mount)
* files, directories, rename, truncate, sparse files, permissions, timestamps
* metadata journal per host, replayed at mount after a crash
* valid data length tracking, so reused space never shows old data
* CRC32C on every metadata block

Next: the cluster layer (sanlock leases, persistent reservation fencing,
journal replay of a failed host by a survivor).

## Build

Debian or Proxmox VE:

    apt install build-essential pkg-config libfuse3-dev fuse3

RHEL family (oVirt, OLVM, RHV hosts):

    dnf install gcc make pkgconf fuse3-devel fuse3

Then:

    make
    make test          # core tests with sanitizers, file backed device
    make fuse-test     # mounts through FUSE, needs root

## Use

    mkfs.kvmdr_fs /dev/mapper/lun1
    kvmdr_fsd /dev/mapper/lun1 /mnt/shared
    fusermount3 -u /mnt/shared
    fsck.kvmdr_fs /dev/mapper/lun1

## Limits in version 1

* single host only until the cluster layer lands
* 1 MiB allocation unit: every file and directory with data uses at least 1 MiB
* up to 164 extents per file; very fragmented files get EFBIG
* no hard links, symlinks, special files, ACLs or extended attributes
* files are opened in direct I/O mode, so shared mmap is not available

## On-disk format

See [include/kfs_format.h](include/kfs_format.h).

## Licence

GPL-3.0. See [LICENSE](LICENSE).
