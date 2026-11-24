#!/bin/bash
#
# raidkm-test-stash-fs.sh — the stash under a filesystem: ext4 on 8+2
# rotating raidkm with --lost-list=stash-meta and =stash, a crash under a
# mixed load (small files created / fsynced / renamed / unlinked, plus random
# 4K and 64K O_DIRECT writes into large files), then every member missing in
# turn and once none: assemble (--run, no --force), mount (journal replay),
# read every file, unmount, e2fsck -fn.
#
# A start that does not mount, or an e2fsck that finds what only WRONG data
# explains (garbage inodes, checksum mismatches, invalid entries), fails.
# Read errors are allowed (blocks the stash does not cover stay on the lost
# list).  This load, not the block-level suites, is what found two
# stale-record bugs (a stripe's next write going out without a record; a row
# write over a stripe with a live record).
# Cases:
#   F1. stash-meta: every start mounted, no wrong data.
#   F2. stash: every start mounted, no wrong data, no read error.
# Needs ~3 GB of RAM in /dev/shm (FS_DIR) or disk.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

FS_DIR="${FS_DIR:-/dev/shm/raidkm-stash-fs}"
FS_SZ="${FS_SZ:-192M}"
FS_CUTS="${FS_CUTS:-5}"
FS_CUT_S="${FS_CUT_S:-8}"
MD=/dev/md173  # numeric: /dev/md/<name> needs udev's naming rule
MNT=/mnt/rksfs
N=10
# a read error explains a dirty e2fsck or an ext4 error; anything else is
# wrong data
READERR='error reading|short read|input/output|unable to read|I/O error|IO failure'

fs_teardown() {
	local m i l
	sudo umount -l $MNT 2>/dev/null
	for m in $(awk '/^md/{print $1}' /proc/mdstat); do
		[ -e /sys/block/$m/md/rk_stash ] && sudo "$MDADM" --stop /dev/$m >/dev/null 2>&1
	done
	sudo udevadm settle 2>/dev/null
	for i in $(seq 0 31); do sudo dmsetup remove --retry rksfs$i >/dev/null 2>&1; done
	for l in $(sudo losetup -a | grep "$FS_DIR" | cut -d: -f1); do sudo losetup -d $l; done
}
trap 'fs_teardown; sudo pkill -f "fio --name=rksfs" 2>/dev/null; sudo rm -rf "$FS_DIR"; rk_unmask_md_udev' EXIT

fs_attach() {	# <dir>
	local i l s
	for i in $(seq 0 $((N - 1))); do
		l=$(sudo losetup --direct-io=on -f --show "$1/m$i.img") || return 1
		s=$(sudo blockdev --getsz $l)
		echo "0 $s linear $l 0" | sudo dmsetup create rksfs$i || return 1
	done
}
fs_devs() { local i; for i in "$@"; do echo -n "/dev/mapper/rksfs$i "; done; }

fs_load() {	# until killed
	sudo fio --name=rksfs64 --directory=$MNT --rw=randwrite --bs=64k --size=200M \
		--direct=1 --ioengine=libaio --iodepth=8 --time_based --runtime=600 \
		--output=/dev/null >/dev/null 2>&1 &
	sudo fio --name=rksfs4 --directory=$MNT --rw=randwrite --bs=4k --size=200M \
		--direct=1 --ioengine=libaio --iodepth=16 --time_based --runtime=600 \
		--output=/dev/null >/dev/null 2>&1 &
	sudo python3 - "$MNT" <<'EOF'
import os, sys, random, threading
root = sys.argv[1]
def worker(t):
    r = random.Random(t * 7919 + os.getpid())
    d = os.path.join(root, f"w{t}"); os.makedirs(d, exist_ok=True)
    n = 0
    while True:
        n += 1
        p = os.path.join(d, f"f{n}")
        with open(p, "wb") as f:
            f.write(os.urandom(r.choice([512, 4096, 16384, 65536])))
            if r.random() < 0.3: f.flush(); os.fsync(f.fileno())
        if r.random() < 0.3: os.rename(p, p + ".r")
        if n > 200 and r.random() < 0.5:
            for q in (f"f{n-200}", f"f{n-200}.r"):
                try: os.unlink(os.path.join(d, q))
                except FileNotFoundError: pass
        if r.random() < 0.05: os.makedirs(os.path.join(d, f"sub{n}"), exist_ok=True)
ts = [threading.Thread(target=worker, args=(t,), daemon=True) for t in range(8)]
[t.start() for t in ts]; [t.join() for t in ts]
EOF
}

# fs_image <lost-list arg>: $FS_DIR/img = crash image
fs_image() {
	local i s pids=() wl
	fs_teardown
	sudo rm -rf "$FS_DIR"; sudo mkdir -p "$FS_DIR/live" "$FS_DIR/img"
	for i in $(seq 0 $((N - 1))); do sudo truncate -s $FS_SZ "$FS_DIR/live/m$i.img"; done
	fs_attach "$FS_DIR/live" || return 1
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=$N --chunk=64 --bitmap=internal "$1" --run --force \
		$(fs_devs $(seq 0 $((N - 1)))) >/dev/null 2>&1 || return 1
	rk_wait_idle
	sudo mkfs.ext4 -q -F $MD || return 1
	sudo mkdir -p $MNT; sudo mount $MD $MNT || return 1
	fs_load > /dev/null 2>&1 &
	wl=$!
	sleep $FS_CUT_S
	for i in $(seq 0 $((N - 1))); do sudo dmsetup suspend --noflush --nolockfs rksfs$i & pids+=($!); done
	wait "${pids[@]}"
	sudo cp --sparse=always "$FS_DIR"/live/m*.img "$FS_DIR/img/"
	for i in $(seq 0 $((N - 1))); do
		s=$(sudo blockdev --getsz /dev/mapper/rksfs$i)
		echo "0 $s error" | sudo dmsetup load rksfs$i
	done
	for i in $(seq 0 $((N - 1))); do sudo dmsetup resume --noudevsync rksfs$i; done
	kill $wl 2>/dev/null; sudo pkill -f "fio --name=rksfs"; sudo pkill -f "python3 - $MNT"
	wait $wl 2>/dev/null
	for i in $(seq 1 20); do sudo umount $MNT 2>/dev/null || break; done
	fs_teardown
	sudo rm -rf "$FS_DIR/live"
}

# fs_start <missing or -1>: sets FS_MOUNTED FS_WRONG FS_EIO
fs_start() {
	local others
	fs_teardown
	sudo rm -rf "$FS_DIR/deg"; sudo mkdir -p "$FS_DIR/deg"
	sudo cp --sparse=always "$FS_DIR"/img/m*.img "$FS_DIR/deg/"
	fs_attach "$FS_DIR/deg" || return 1
	others=$(seq 0 $((N - 1)) | grep -vx -- "$1")
	FS_MOUNTED=0 FS_WRONG=0 FS_EIO=0
	sudo dmesg -C
	sudo "$MDADM" --assemble --run $MD $(fs_devs $others) >/dev/null 2>&1 || return 1
	dev=$(readlink -f $MD)
	if sudo mount $dev $MNT 2>/dev/null; then
		FS_MOUNTED=1
		FS_EIO=$(sudo find $MNT -type f -print0 2>/dev/null |
			 sudo xargs -0 -r -n 64 cat 2>&1 >/dev/null | grep -c 'Input/output error')
		sudo umount $MNT
	fi
	grep -q "^$dev " /proc/mounts && { FS_WRONG=1; return 0; }
	out=$(sudo fsck.ext4 -fn $dev 2>&1); rc=$?
	if [ $((rc & 4)) != 0 ] && ! echo "$out" | grep -qiE "$READERR"; then
		FS_WRONG=1
	fi
	sudo dmesg | grep "EXT4-fs error" | grep -viqE "$READERR" && FS_WRONG=1
	return 0
}

fs_arm() {	# <case> <lost-list arg> <eio allowed 0|1>
	local tag=$1 arg=$2 eio_ok=$3 c miss bad="" starts=0 eio=0
	for c in $(seq 1 $FS_CUTS); do
		if ! fs_image "$arg"; then
			bad="$bad; cut $c: no image"
			continue
		fi
		for miss in -1 $(seq 0 $((N - 1))); do
			if ! fs_start $miss; then
				bad="$bad; cut $c without $miss: not assembled"
				continue
			fi
			starts=$((starts + 1))
			eio=$((eio + FS_EIO))
			[ "$FS_MOUNTED" = 1 ] || bad="$bad; cut $c without $miss: mount failed"
			[ "$FS_WRONG" = 0 ] || bad="$bad; cut $c without $miss: WRONG data (e2fsck)"
		done
	done
	[ "$eio_ok" = 1 ] || [ "$eio" = 0 ] || bad="$bad; $eio read errors"
	if [ -z "$bad" ]; then
		rk_pass "$tag: $starts starts over $FS_CUTS crash images: all mounted, no wrong data ($eio read errors)"
	else
		rk_fail "$tag:${bad:0:400}"
	fi
}

rk_load_modules || exit 1
rk_mask_md_udev
for t in mkfs.ext4 fsck.ext4 fio python3 dmsetup; do
	command -v $t >/dev/null 2>&1 || rk_skip "$t not installed"
done
[ -e /sys/module/raidkm/parameters/stash_scope ] || rk_skip "this raidkm has no stash mode"
echo -1 | sudo tee /sys/module/raidkm/parameters/stash_scope >/dev/null
rk_dmesg_clear

fs_arm "F1: stash-meta" --lost-list=stash-meta 1
fs_arm "F2: stash" --lost-list=stash 0

rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
			|| rk_fail "kernel WARN/BUG during the run"
rk_summary
