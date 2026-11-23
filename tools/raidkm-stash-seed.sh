#!/bin/bash
# raidkm-stash-seed.sh — mark an ext4 filesystem's static metadata
# in a stash-meta array's metadata-row map.
#
# Usage: raidkm-stash-seed.sh [-n] <md device> [<fs device>] [<offset>]
#   <fs device>  the filesystem, when it is not on the md device itself
#                (default: the md device)
#   <offset>     where the filesystem starts on the md device, in 512 B
#                sectors (a partition or LV offset; default 0)
#   -n           print the ranges, write nothing
#
# Why: with --lost-list=stash-meta, a partial write into a row that holds
# metadata goes through the stash, so a torn file-data write cannot take
# the metadata at rest beside it down with it.  The kernel marks a row when
# a REQ_META write lands in it.  mkfs, tune2fs and e2fsck write from user
# space, which never sets REQ_META, so the metadata only mkfs wrote --
# superblocks, group descriptors, reserved GDT blocks, block and inode
# bitmaps, inode tables, the internal journal, the blocks of the root and
# lost+found directories and of the quota inodes, the MMP block -- is marked
# by hand: run this
# once after mkfs (after the format, before the first mount).
# Marking is idempotent and only ever adds rows.
set -eu

DRY=0
[ "${1:-}" = -n ] && { DRY=1; shift; }
MD=${1:?usage: raidkm-stash-seed.sh [-n] <md device> [<fs device>] [<offset>]}
FS=${2:-$MD}
OFF=${3:-0}
command -v dumpe2fs >/dev/null || { echo "dumpe2fs not found" >&2; exit 1; }
MDNAME=$(basename "$(readlink -f "$MD")")
SEED=/sys/block/$MDNAME/md/rk_stash_seed
if [ $DRY = 0 ]; then
	[ -e "$SEED" ] || { echo "$MD: no md/rk_stash_seed (not a raidkm array, or an older raidkm)" >&2; exit 1; }
	grep -q " map on " "/sys/block/$MDNAME/md/rk_stash" ||
		{ echo "$MD: the metadata-row map is off (not --lost-list=stash-meta, or no room for it)" >&2; exit 1; }
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
DUMP=$TMP/dumpe2fs
dumpe2fs "$FS" > "$DUMP" 2>/dev/null
# inodes whose blocks mkfs wrote: the journal (8), root (2), lost+found (11),
# and the quota inodes the superblock names
INODES="8 2 11 $(sed -n 's/^\(User\|Group\|Project\) quota inode:[[:space:]]*\([0-9]*\).*/\2/p' "$DUMP" | tr '\n' ' ')"
{
	cat "$DUMP"
	for ino in $INODES; do
		echo "@@BLOCKS"
		debugfs -R "stat <$ino>" "$FS" 2>/dev/null || true
	done
} | python3 -c '
import re, sys
off = int(sys.argv[1])
bs = None
ranges = []            # (first block, block count)
journal = False
for line in sys.stdin:
    if line.startswith("@@BLOCKS"):
        journal = True
        continue
    if journal:
        # debugfs stat: EXTENTS "(0-8191):1081344-1089535, (ETB0):1081340"
        # or BLOCKS "(0-11):1000-1011, (IND):1012"
        for m in re.finditer(r"\(([0-9A-Z]+)(?:-([0-9]+))?\):([0-9]+)(?:-([0-9]+))?", line):
            a = int(m.group(3)); b = int(m.group(4) or a)
            ranges.append((a, b - a + 1))
        continue
    m = re.match(r"MMP block number:\s+([0-9]+)", line)
    if m:
        ranges.append((int(m.group(1)), 1))
        continue
    m = re.match(r"Block size:\s+([0-9]+)", line)
    if m:
        bs = int(m.group(1))
        continue
    for key in (r"superblock at", r"Group descriptors? at", r"Reserved GDT blocks at",
                r"Block bitmap at", r"Inode bitmap at", r"Inode table at"):
        for m in re.finditer(key + r" ([0-9]+)(?:-([0-9]+))?", line):
            a = int(m.group(1)); b = int(m.group(2) or a)
            ranges.append((a, b - a + 1))
if not bs or not ranges:
    sys.exit("no ext4 metadata found (not an ext4 filesystem?)")
spb = bs // 512
ranges.sort()
merged = []
for a, n in ranges:
    if merged and a <= merged[-1][0] + merged[-1][1]:
        e = max(merged[-1][0] + merged[-1][1], a + n)
        merged[-1][1] = e - merged[-1][0]
    else:
        merged.append([a, n])
for a, n in merged:
    print(off + a * spb, n * spb)
' "$OFF" > "$TMP/ranges"

N=$(wc -l < "$TMP/ranges")
if [ $DRY = 1 ]; then
	cat "$TMP/ranges"
	exit 0
fi
# sysfs takes a page: 100 lines per write
split -l 100 "$TMP/ranges" "$TMP/part."
for f in "$TMP"/part.*; do
	cat "$f" > "$SEED"
done
echo "$MD: $N metadata ranges marked; $(sed -n 's/.* map_bits \([0-9]*\) .*/\1/p' /sys/block/$MDNAME/md/rk_stash) rows marked in all"
