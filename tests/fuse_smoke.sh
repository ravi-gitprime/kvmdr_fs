#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Mounts a file backed kvmdr_fs through FUSE and exercises it with
# ordinary tools. Needs /dev/fuse and permission to mount (run as root).
set -eu

BIN=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d /tmp/kvmdr_fs_smoke.XXXXXX)
IMG=$WORK/dev.img
MNT=$WORK/mnt
mkdir -p "$MNT"

stop() {
	if mountpoint -q "$MNT" 2>/dev/null; then
		fusermount3 -u "$MNT" 2>/dev/null || umount "$MNT"
	fi
	# wait for the daemon to finish writing
	for _ in 1 2 3 4 5 6 7 8 9 10; do
		pgrep -f "kvmdr_fsd $IMG" >/dev/null || break
		sleep 0.5
	done
}
cleanup() {
	stop
	rm -rf "$WORK"
}
trap cleanup EXIT

ok() { echo "ok   $*"; }
die() { echo "FAIL $*"; exit 1; }

truncate -s 2G "$IMG"
"$BIN/mkfs.kvmdr_fs" -H 2 -j 8 -L smoke "$IMG" >/dev/null
"$BIN/kvmdr_fsd" "$IMG" "$MNT"
mountpoint -q "$MNT" || die "mount"
ok "mounted"

head -c 300M /dev/urandom > "$WORK/src.bin"
cp "$WORK/src.bin" "$MNT/big.bin"
cmp "$WORK/src.bin" "$MNT/big.bin" || die "copy 300 MiB"
ok "copy 300 MiB and compare"

dd if="$WORK/src.bin" of="$MNT/odd.bin" bs=4097 count=3001 status=none
cmp -n $((4097 * 3001)) "$WORK/src.bin" "$MNT/odd.bin" || die "odd block size"
ok "odd block size writes"

mkdir -p "$MNT/d1/d2/d3"
for i in $(seq 1 200); do echo "file $i" > "$MNT/d1/f$i"; done
[ "$(ls "$MNT/d1" | wc -l)" -eq 201 ] || die "listing"
[ "$(cat "$MNT/d1/f137")" = "file 137" ] || die "small file"
ok "200 small files and listing"

mv "$MNT/big.bin" "$MNT/d1/d2/d3/moved.bin"
cmp "$WORK/src.bin" "$MNT/d1/d2/d3/moved.bin" || die "rename"
mv "$MNT/d1/d2" "$MNT/top"
[ -f "$MNT/top/d3/moved.bin" ] || die "directory rename"
ok "rename file and directory"

dd if=/dev/zero of="$MNT/sparse" bs=1 count=1 seek=$((100 * 1024 * 1024)) status=none
[ "$(stat -c %s "$MNT/sparse")" -eq $((100 * 1024 * 1024 + 1)) ] || die "sparse size"
[ "$(head -c 104857600 "$MNT/sparse" | tr -d '\0' | wc -c)" -eq 0 ] || die "sparse not zero"
ok "sparse file reads zero"

truncate -s 10M "$MNT/top/d3/moved.bin"
cmp -n 10485760 "$WORK/src.bin" "$MNT/top/d3/moved.bin" || die "truncate down"
truncate -s 20M "$MNT/top/d3/moved.bin"
[ "$(tail -c 10485760 "$MNT/top/d3/moved.bin" | tr -d '\0' | wc -c)" -eq 0 ] || die "truncate up"
ok "truncate down and up"

chmod 600 "$MNT/d1/f1"
[ "$(stat -c %a "$MNT/d1/f1")" = "600" ] || die "chmod"
touch -d "2020-01-02 03:04:05" "$MNT/d1/f2"
[ "$(stat -c %Y "$MNT/d1/f2")" = "$(date -d '2020-01-02 03:04:05' +%s)" ] || die "utimens"
ok "chmod and timestamps"

if rmdir "$MNT/d1" 2>/dev/null; then die "rmdir non empty"; fi
rm -r "$MNT/d1"
[ ! -e "$MNT/d1" ] || die "rm -r"
ok "rm -r"

df -h "$MNT" | tail -1
stop
"$BIN/fsck.kvmdr_fs" "$IMG" || die "fsck after unmount"
ok "fsck clean after unmount"

"$BIN/kvmdr_fsd" "$IMG" "$MNT"
cmp -n 10485760 "$WORK/src.bin" "$MNT/top/d3/moved.bin" || die "persistence"
cmp "$WORK/src.bin" "$MNT/odd.bin" -n $((4097 * 3001)) || die "persistence odd"
ok "data persists across remount"
rm -f "$MNT/sparse" "$MNT/odd.bin"
stop
"$BIN/fsck.kvmdr_fs" "$IMG" >/dev/null || die "final fsck"
ok "final fsck clean"
echo "fuse smoke test passed"
