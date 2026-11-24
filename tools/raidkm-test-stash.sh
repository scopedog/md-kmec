#!/bin/bash
#
# raidkm-test-stash.sh — the lost list's stash mode (--lost-list=stash): a
# partial-stripe write puts its new data and a version record on the members
# first, so a dirty + degraded start puts half-written stripes right instead
# of listing them.
#
# Same rig and oracle as raidkm-test-lost.sh: a crash image under the
# power-cut harness's workload (raidkm-pc-io.py), members on dm-linear over
# loop files, all suspended (noflush) at once and copied; the image is
# assembled with members missing and judged by the harness's verify (a block
# holds a generation between its durable one and the last issued, or reads
# as an error).  Garbage, a misplaced or a stale block is a failure.
# Cases:
#   S1. create: --examine shows the stash, md/rk_stash counts stashed stripes.
#   S2. m=2, each single member missing: starts, 0 wrong blocks.
#   S3. negative control on the same image: stash_test_no_apply=1 (records
#       found, none applied) leaves more read errors than S2 -- the stash is
#       what put the stripes right.
#   S4. all members present: the strict oracle passes (no read error).
#   S5. read-only start: the stash waits (every block read first, so the
#       stripe cache holds stripes the repair then rewrites under it);
#       --readwrite and the first write
#       apply it; 0 wrong blocks.
#   S6. m=3, one and two members missing: 0 wrong blocks.
#   S7. m=2, two members missing: still refused.
#   S8. mdadm refuses --lost-list=stash with --checksum.
#   S9. a create without --lost-list has neither.
#   S10. --lost-list=stash-meta: the scope is in the superblock and in effect.
#   S11. the crash while ALREADY degraded (a host fails while a member's
#       rack is dark): member 3 fails under the writes, the cut comes
#       later; started without it: 0 wrong blocks, fewer read errors than
#       with the stash not applied; then re-added: 0 wrong blocks; and the
#       stale member offered back at the start is not used.
#   S12. S11's start on a --lost-list=stash-meta image: 0 wrong blocks.
#   S13. the metadata-row map: md/rk_stash_seed marks a row; a 4 KiB write
#       into it is stashed, one into an unmarked row is not
#       (stash_test_no_map=1: neither); the map survives a restart; with
#       every member's map but one zeroed, a start takes the union and
#       writes it back.
#   S14. ext4 on stash-meta: mkfs marks nothing (user space); a mount and
#       some files mark rows (REQ_META); they survive a restart;
#       raidkm-stash-seed.sh adds mkfs's metadata.
#   S15. large members (600 GB sparse, --assume-clean): the map is ~300
#       blocks, read in several pieces at start; a row near the end, seeded,
#       survives a restart.
# Needs ~6 GB in LT_DIR.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

LT_DIR="${LT_DIR:-/var/tmp/raidkm-stash}"
LT_SZ="${LT_SZ:-112M}"	# the 32 MiB stash ring per member needs room
LT_CUT="${LT_CUT:-6}"
LT_CHUNK="${LT_CHUNK:-64}"
LT_SEED="${LT_SEED:-$(date +%s)}"
PCIO="$(dirname "${BASH_SOURCE[0]}")/raidkm-pc-io.py"
LT_BLOCKS=0
LT_JBYTES=0
MD=/dev/md172  # numeric: /dev/md/<name> needs udev's naming rule
MDNAME=
NDEV=0
NOAPPLY=/sys/module/raidkm/parameters/stash_test_no_apply
NOMAP=/sys/module/raidkm/parameters/stash_test_no_map

lt_mdname() { MDNAME=$(basename "$(readlink -f $MD 2>/dev/null)"); }

lt_teardown() {
	local m i
	for m in $(awk '/^md/{print $1}' /proc/mdstat); do
		[ -e /sys/block/$m/md/rk_stash ] && sudo "$MDADM" --stop /dev/$m >/dev/null 2>&1
	done
	sudo udevadm settle 2>/dev/null
	for i in $(seq 0 31); do
		sudo dmsetup remove --retry rkstash$i >/dev/null 2>&1
	done
	for i in $(sudo losetup -a | grep "$LT_DIR" | cut -d: -f1); do
		sudo losetup -d "$i"
	done
}
trap 'lt_teardown; echo 0 | sudo tee $NOAPPLY >/dev/null 2>&1; echo 0 | sudo tee $NOMAP >/dev/null 2>&1; rk_unmask_md_udev' EXIT

lt_attach() {
	local i l s
	NDEV=$2
	for i in $(seq 0 $(($2 - 1))); do
		l=$(sudo losetup --direct-io=on -f --show "$1/m$i.img") || return 1
		s=$(sudo blockdev --getsz "$l")
		echo "0 $s linear $l 0" | sudo dmsetup create rkstash$i || return 1
	done
}
lt_devs() { local i; for i in "$@"; do echo -n "/dev/mapper/rkstash$i "; done; }
lt_all() { seq 0 $((NDEV - 1)); }
lt_without() { lt_all | grep -vxF -f <(printf '%s\n' "$@"); }

# lt_image <m> <n> <extra create args...>: $LT_DIR/img = crash image
lt_image() {
	local m=$1 n=$2 i s wl pids=()
	shift 2
	lt_teardown
	sudo rm -rf "$LT_DIR"
	sudo mkdir -p "$LT_DIR/live" "$LT_DIR/img"
	sudo chmod 1777 "$LT_DIR"
	for i in $(seq 0 $((n - 1))); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" "$n" || return 1
	sudo "$MDADM" --create $MD --level=raidkm --parity-count="$m" \
		--layout=rotating --raid-devices="$n" --chunk="$LT_CHUNK" \
		--bitmap=internal "$@" --run --force $(lt_devs $(lt_all)) \
		>/dev/null 2>&1 || return 1
	lt_mdname
	rk_wait_idle
	LT_BLOCKS=$(( $(sudo blockdev --getsize64 $MD) / 4096 * 3 / 4 ))
	sudo rm -f "$LT_DIR/journal" "$LT_DIR/gens"
	sudo python3 "$PCIO" run --dev $MD --blocks "$LT_BLOCKS" --threads 8 \
		--sync-every 16 --seed "$LT_SEED" --seconds 120 --stop-on-error \
		--journal "$LT_DIR/journal" --gens "$LT_DIR/gens" \
		> "$LT_DIR/run.log" 2>&1 &
	wl=$!
	if [ -n "${LT_FAIL_EARLY:-}" ]; then
		# a member that fails while the writes go on (its rack went
		# dark): every write after it goes out degraded, and the cut
		# finds the array already degraded
		sleep 2
		sudo "$MDADM" $MD --fail /dev/mapper/rkstash$LT_FAIL_EARLY >/dev/null 2>&1
		sleep "$((LT_CUT > 2 ? LT_CUT - 2 : 1))"
	else
		sleep "$LT_CUT"
	fi
	LT_STASHED=$(sed -n 's/.* stripes \([0-9]*\) .*/\1/p' /sys/block/$MDNAME/md/rk_stash 2>/dev/null)
	for i in $(lt_all); do
		sudo dmsetup suspend --noflush --nolockfs rkstash$i &
		pids+=($!)
	done
	wait "${pids[@]}"
	LT_JBYTES=$(sudo stat -c %s "$LT_DIR/journal" 2>/dev/null)
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/img/"
	for i in $(lt_all); do
		s=$(sudo blockdev --getsz /dev/mapper/rkstash$i)
		echo "0 $s error" | sudo dmsetup load rkstash$i
	done
	for i in $(lt_all); do
		sudo dmsetup resume --noudevsync rkstash$i
	done
	sudo udevadm settle 2>/dev/null
	wait $wl 2>/dev/null
	lt_teardown
	sudo rm -rf "$LT_DIR/live"
	rk_log "image: seed $LT_SEED, $LT_BLOCKS blocks, ${LT_STASHED:-?} stripes stashed by the cut, $(tail -1 "$LT_DIR/run.log")"
	if [ -z "$LT_JBYTES" ] || [ "$LT_JBYTES" -eq 0 ]; then
		echo "the workload made nothing durable before the cut" >&2
		return 1
	fi
}

# lt_start [--readonly] <missing...>: a fresh copy of the image, assembled
# without them
lt_start() {
	local ro=
	[ "${1:-}" = --readonly ] && { ro=--readonly; shift; }
	lt_teardown
	sudo rm -rf "$LT_DIR/deg"
	sudo mkdir -p "$LT_DIR/deg"
	sudo cp --sparse=always "$LT_DIR"/img/m*.img "$LT_DIR/deg/"
	lt_attach "$LT_DIR/deg" "$NDEV" || return 1
	local t0
	t0=$(date +%s%N)
	sudo "$MDADM" --assemble --run $ro $MD $(lt_devs $(lt_without "$@")) \
		>/dev/null 2>&1
	LT_ASM_MS=$(( ($(date +%s%N) - t0) / 1000000 ))
	lt_mdname
	grep -q "^$MDNAME : active" /proc/mdstat 2>/dev/null
}

lt_eio() {
	sudo python3 - "$MD" <<'EOF2'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
size = os.lseek(fd, 0, os.SEEK_END)
eio = 0
for off in range(0, size, 4096):
    try:
        os.preadv(fd, [buf], off)
    except OSError:
        eio += 1
print(eio)
EOF2
}

lt_oracle() {
	local out rc
	out=$(sudo python3 "$PCIO" verify --dev $MD --blocks "$LT_BLOCKS" \
		--journal "$LT_DIR/journal" --journal-bytes "$LT_JBYTES" \
		--gens "$LT_DIR/gens" "$@" 2>&1); rc=$?
	echo "$out" | tail -1
	return $rc
}

lt_stash() { sed -n "s/.* $1 \([0-9]*\).*/\1/p" /sys/block/$MDNAME/md/rk_stash 2>/dev/null; }
lt_map() { sed -n "s/.* map \([a-z]*\) .*/\1/p" /sys/block/$MDNAME/md/rk_stash 2>/dev/null; }

rk_load_modules || exit 1
rk_mask_md_udev
command -v python3 >/dev/null 2>&1 || rk_skip "python3 not installed"
command -v dmsetup >/dev/null 2>&1 || rk_skip "dmsetup not installed"
[ -e "$NOAPPLY" ] || rk_skip "this raidkm has no stash mode"
echo 0 | sudo tee $NOAPPLY >/dev/null
rk_dmesg_clear

# ---- S1-S4: m=2 ----------------------------------------------------------
if ! lt_image 2 10 --lost-list=stash; then
	rk_fail "S1: could not create the m=2 stash image"
	rk_summary
	exit 1
fi
lt_attach "$LT_DIR/img" 10
if sudo "$MDADM" --examine /dev/mapper/rkstash0 | grep -q "Lost Stash : on" &&
   [ "${LT_STASHED:-0}" -gt 0 ]; then
	rk_pass "S1: --examine shows the stash; $LT_STASHED stripes stashed under the workload"
else
	rk_fail "S1: --examine or md/rk_stash (stashed ${LT_STASHED:-none})"
fi
lt_teardown

s2_bad=0 s2_eio=0 s2_new=0 s2_old=0 s2_uns=0
declare -A EIO_ON
for miss in $(seq 0 9); do
	if ! lt_start $miss; then
		rk_fail "S2: without member $miss: did not start"
		s2_bad=1
		continue
	fi
	e=$(lt_eio)
	EIO_ON[$miss]=$e
	# a start leaves a 2^32 gap above every record it saw: a member
	# missing now may hold newer ones and come back by a re-add
	nr=$(lt_stash next_rseq)
	if [ "${nr:-0}" -lt 4294967296 ]; then
		rk_fail "S2: without member $miss: next_rseq $nr, no start gap"
		s2_bad=1
	fi
	s2_eio=$((s2_eio + e))
	s2_new=$((s2_new + $(lt_stash applied_new)))
	s2_old=$((s2_old + $(lt_stash applied_old)))
	s2_uns=$((s2_uns + $(lt_stash unsolved)))
	if ! v=$(lt_oracle --allow-unreadable); then
		rk_fail "S2: without member $miss: oracle: $v"
		s2_bad=1
	fi
	lt_teardown
done
[ "$s2_bad" = 0 ] &&
	rk_pass "S2: every single member missing: 0 wrong blocks; stash put right $s2_new stripe(s) new, $s2_old old, $s2_uns left; $s2_eio read errors in all"

# S3: the same image, records found but not applied
echo 1 | sudo tee $NOAPPLY >/dev/null
s3_eio=0
for miss in $(seq 0 9); do
	lt_start $miss || continue
	s3_eio=$((s3_eio + $(lt_eio)))
	lt_teardown
done
echo 0 | sudo tee $NOAPPLY >/dev/null
if [ "$s3_eio" = 0 ]; then
	rk_skip_check "S3: no torn stripe in this image even without the stash (rerun with another LT_SEED)"
elif [ "$s2_eio" -lt "$s3_eio" ]; then
	rk_pass "S3: without applying the stash: $s3_eio read errors; with it: $s2_eio"
else
	rk_fail "S3: the stash did not help: $s2_eio read errors with it, $s3_eio without"
fi

if lt_start; then
	v=$(lt_oracle); rc=$?
	if [ "$rc" = 0 ]; then
		rk_pass "S4: all members, dirty: strict oracle clean ($(lt_stash applied_new) new, $(lt_stash applied_old) old; $v)"
	else
		rk_fail "S4: all members: $v"
	fi
	lt_teardown
fi

# ---- S5: read-only start ---------------------------------------------------
if lt_start --readonly 3; then
	p=$(sed -n 's/.*pending \([0-9]\).*/\1/p' /sys/block/$MDNAME/md/rk_stash)
	lt_eio >/dev/null
	sudo "$MDADM" --readwrite $MD >/dev/null 2>&1
	sudo dd if=/dev/zero of=$MD bs=4096 count=1 seek=$((LT_BLOCKS + 7)) \
		oflag=direct conv=notrunc status=none
	p2=$(sed -n 's/.*pending \([0-9]\).*/\1/p' /sys/block/$MDNAME/md/rk_stash)
	v=$(lt_oracle --allow-unreadable); rc=$?
	if [ "$p" = 1 ] && [ "$p2" = 0 ] && [ "$rc" = 0 ]; then
		rk_pass "S5: read-only: the stash waited, the first write applied it ($(lt_stash applied_new) new); $v"
	else
		rk_fail "S5: read-only: pending $p -> $p2, oracle: $v"
	fi
	lt_teardown
else
	rk_fail "S5: the read-only start failed"
fi

# ---- S7: two missing at m=2 --------------------------------------------------
if lt_start 3 7; then
	rk_fail "S7: m=2 with two members missing started"
else
	rk_pass "S7: m=2 with two members missing is still refused"
fi
lt_teardown

# ---- S6: m=3 -------------------------------------------------------------------
LT_SEED=$((LT_SEED + 1))
if lt_image 3 10 --lost-list=stash; then
	bad=""
	for set in "2" "5" "1 6" "0 9"; do
		if ! lt_start $set; then
			bad="$bad; without $set: did not start"
			continue
		fi
		v=$(lt_oracle --allow-unreadable) || bad="$bad; without $set: $v"
		lt_teardown
	done
	[ -z "$bad" ] && rk_pass "S6: m=3, one and two members missing: 0 wrong blocks" ||
		rk_fail "S6: m=3${bad}"
else
	rk_fail "S6: could not create the m=3 image"
fi

# ---- S11/S12: the crash while already degraded ---------------------------------
LT_SEED=$((LT_SEED + 1))
if LT_FAIL_EARLY=3 lt_image 2 10 --lost-list=stash; then
	bad=""
	if lt_start 3; then
		e1=$(lt_eio)
		st="$(lt_stash applied_new) new, $(lt_stash applied_old) old, $(lt_stash unsolved) unsolved"
		v=$(lt_oracle --allow-unreadable) || bad="$bad; started without 3: $v"
		lt_teardown
	else
		bad="$bad; did not start without 3"
	fi
	# control: the records found, none applied
	echo 1 | sudo tee $NOAPPLY >/dev/null
	e0=-1
	if lt_start 3; then e0=$(lt_eio); lt_teardown; fi
	echo 0 | sudo tee $NOAPPLY >/dev/null
	# the rack returns: re-add, recovery, still 0 wrong blocks
	if lt_start 3; then
		sudo "$MDADM" $MD --re-add /dev/mapper/rkstash3 >/dev/null 2>&1 ||
			sudo "$MDADM" $MD --add /dev/mapper/rkstash3 >/dev/null 2>&1
		rk_wait_idle
		v=$(lt_oracle --allow-unreadable) || bad="$bad; after the re-add: $v"
		e2=$(lt_eio)
		lt_teardown
	fi
	# the stale member offered back at the start: not used for data
	if lt_start; then
		v=$(lt_oracle --allow-unreadable) || bad="$bad; with the stale member offered: $v"
		lt_teardown
	else
		bad="$bad; did not start with the stale member offered"
	fi
	if [ -n "$bad" ]; then
		rk_fail "S11: crash while degraded${bad}"
	elif [ "$e0" -gt 0 ] && [ "$e1" -ge "$e0" ]; then
		rk_fail "S11: crash while degraded: the stash did not help ($e1 read errors with it, $e0 without)"
	else
		rk_pass "S11: crash while degraded (stash): 0 wrong blocks; assembled in ${LT_ASM_MS} ms, $e1 read errors (not applied: $e0; after re-add: ${e2:-?}); $st"
	fi
else
	rk_fail "S11: could not create the degraded-crash stash image"
fi
LT_SEED=$((LT_SEED + 1))
if LT_FAIL_EARLY=3 lt_image 2 10 --lost-list=stash-meta; then
	if lt_start 3; then
		e1=$(lt_eio)
		if v=$(lt_oracle --allow-unreadable); then
			rk_pass "S12: crash while degraded (stash-meta): 0 wrong blocks; assembled in ${LT_ASM_MS} ms, $e1 read errors; $v"
		else
			rk_fail "S12: crash while degraded (stash-meta): $v"
		fi
		lt_teardown
	else
		rk_fail "S12: the stash-meta image did not start without member 3"
	fi
else
	rk_fail "S12: could not create the degraded-crash stash-meta image"
fi

# ---- S13/S14: the metadata-row map ------------------------------------------------
# lt_create_meta: a fresh 6-member stash-meta array on $LT_DIR/live
lt_create_meta() {
	lt_teardown
	sudo rm -rf "$LT_DIR"
	sudo mkdir -p "$LT_DIR/live"
	for i in $(seq 0 5); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" 6 || return 1
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=6 --chunk="$LT_CHUNK" --bitmap=internal \
		--lost-list=stash-meta --run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 || return 1
	lt_mdname
	rk_wait_idle
}
lt_restart() {	# stop and assemble every member of $LT_DIR/live again
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo udevadm settle 2>/dev/null
	sudo "$MDADM" --assemble --run $MD $(lt_devs $(lt_all)) >/dev/null 2>&1
	lt_mdname
	grep -q "^$MDNAME : active" /proc/mdstat 2>/dev/null
}
lt_w4k() {	# one O_DIRECT 4 KiB write at array sector $1
	sudo dd if=/dev/urandom of=$MD bs=4096 count=1 seek=$(($1 / 8)) \
		oflag=direct conv=notrunc status=none
}
if lt_create_meta; then
	bad=""
	RL=$((LT_CHUNK * 2 * 4))	# array sectors per row: 4 data members
	[ "$(lt_map)" = on ] || bad="$bad; map $(lt_map)"
	[ "$(lt_stash rpb)" = 1 ] || bad="$bad; rpb $(lt_stash rpb)"
	[ "$(lt_stash map_bits)" = 0 ] || bad="$bad; $(lt_stash map_bits) bits on a new array"
	echo "$((5 * RL)) 8" | sudo tee /sys/block/$MDNAME/md/rk_stash_seed >/dev/null ||
		bad="$bad; seed refused"
	[ "$(lt_stash map_bits)" = 1 ] || bad="$bad; seed: $(lt_stash map_bits) bits"
	ms=$(lt_stash map_stashed)
	lt_w4k $((5 * RL + 16))
	m1=$(lt_stash map_stashed)
	[ "$m1" -gt "$ms" ] || bad="$bad; a write into the marked row was not stashed"
	lt_w4k $((9 * RL + 16))
	[ "$(lt_stash map_stashed)" = "$m1" ] || bad="$bad; a write into an unmarked row was stashed"
	echo 1 | sudo tee $NOMAP >/dev/null
	lt_w4k $((5 * RL + 24))
	echo 0 | sudo tee $NOMAP >/dev/null
	[ "$(lt_stash map_stashed)" = "$m1" ] || bad="$bad; stash_test_no_map=1 still stashed"
	# a restart: the bit is on disk
	comp=$(cat /sys/block/$MDNAME/md/component_size)	# KiB
	doff=$(cat /sys/block/$MDNAME/md/rd0/offset)		# sectors
	if lt_restart; then
		[ "$(lt_stash map_bits)" = 1 ] || bad="$bad; after a restart: $(lt_stash map_bits) bits"
	else
		bad="$bad; restart 1 failed"
	fi
	# every member's map but member 5's zeroed: the union, written back
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	moff=$((doff + comp * 2 + 2048 + 65536))
	for i in 0 1 2 3 4; do
		sudo dd if=/dev/zero of="$LT_DIR/live/m$i.img" bs=512 seek=$moff \
			count=16384 conv=notrunc status=none
	done
	if lt_restart; then
		[ "$(lt_stash map_bits)" = 1 ] || bad="$bad; from one member's map: $(lt_stash map_bits) bits"
		sudo "$MDADM" --stop $MD >/dev/null 2>&1
		nz=$(sudo dd if="$LT_DIR/live/m0.img" bs=512 skip=$moff count=16384 status=none |
		     tr -d '\0' | wc -c)
		[ "$nz" -gt 0 ] || bad="$bad; the union was not written back to member 0"
	else
		bad="$bad; restart 2 failed"
	fi
	[ -z "$bad" ] && rk_pass "S13: metadata-row map: seed, stash decision, restart, union + write-back ($m1 stashed for the marked row)" ||
		rk_fail "S13: metadata-row map${bad}"
	lt_teardown
else
	rk_fail "S13: could not create the stash-meta array"
fi
SEEDT="$(dirname "${BASH_SOURCE[0]}")/raidkm-stash-seed.sh"
if command -v mkfs.ext4 >/dev/null 2>&1 && lt_create_meta; then
	bad="" mnt=$LT_DIR/mnt
	sudo mkdir -p "$mnt"
	sudo mkfs.ext4 -q -F $MD || bad="$bad; mkfs"
	b0=$(lt_stash map_bits)
	[ "$b0" = 0 ] || bad="$bad; mkfs marked $b0 rows"
	if sudo mount $MD "$mnt"; then
		for d in $(seq 1 20); do
			sudo mkdir -p "$mnt/d$d"
			for f in $(seq 1 20); do echo $d$f | sudo tee "$mnt/d$d/f$f" >/dev/null; done
		done
		sync
		sudo umount "$mnt"
	else
		bad="$bad; mount"
	fi
	b1=$(lt_stash map_bits)
	[ "$b1" -gt 0 ] || bad="$bad; the mount and files marked no row"
	lt_restart || bad="$bad; restart"
	[ "$(lt_stash map_bits)" = "$b1" ] || bad="$bad; restart: $(lt_stash map_bits) bits, was $b1"
	sudo bash "$SEEDT" $MD >/dev/null 2>&1 || bad="$bad; raidkm-stash-seed.sh failed"
	b2=$(lt_stash map_bits)
	[ "$b2" -gt "$b1" ] || bad="$bad; the seed added nothing ($b1 -> $b2)"
	sudo fsck.ext4 -fn $MD >/dev/null 2>&1 || bad="$bad; fsck"
	[ -z "$bad" ] && rk_pass "S14: ext4: mkfs 0 rows, mount + files $b1, kept over a restart, seed -> $b2" ||
		rk_fail "S14: ext4${bad}"
	lt_teardown
else
	rk_skip_check "S14: no mkfs.ext4, or no stash-meta array"
fi

# S15: a map larger than one bio (sparse 600 GB members)
LT_BIG="${LT_BIG:-600G}"
lt_teardown
sudo rm -rf "$LT_DIR"
sudo mkdir -p "$LT_DIR/live"
for i in $(seq 0 5); do sudo truncate -s "$LT_BIG" "$LT_DIR/live/m$i.img"; done
if lt_attach "$LT_DIR/live" 6 &&
   sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
	--raid-devices=6 --chunk="$LT_CHUNK" --bitmap=internal --assume-clean \
	--lost-list=stash-meta --run --force $(lt_devs $(lt_all)) >/dev/null 2>&1; then
	lt_mdname
	bad=""
	nb=$(( ( $(cat /sys/block/$MDNAME/md/component_size) * 2 / (LT_CHUNK * 2) ) / 32512 ))
	end=$(( $(sudo blockdev --getsz $MD) - 4096 ))
	echo "$end 8" | sudo tee /sys/block/$MDNAME/md/rk_stash_seed >/dev/null ||
		bad="$bad; seed refused"
	[ "$(lt_stash map_bits)" = 1 ] || bad="$bad; seed: $(lt_stash map_bits) bits"
	if lt_restart; then
		[ "$(lt_stash map_bits)" = 1 ] || bad="$bad; after a restart: $(lt_stash map_bits) bits"
	else
		bad="$bad; restart failed"
	fi
	[ -z "$bad" ] && rk_pass "S15: a ~$nb-block map (sparse $LT_BIG members): a row near the end survives a restart" ||
		rk_fail "S15: large map${bad}"
else
	rk_fail "S15: could not create the large sparse array"
fi
lt_teardown
sudo rm -rf "$LT_DIR"

# ---- S8: mdadm refusals ----------------------------------------------------------
lt_teardown
sudo rm -rf "$LT_DIR"
sudo mkdir -p "$LT_DIR/live"
for i in $(seq 0 5); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
lt_attach "$LT_DIR/live" 6
if sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --raid-devices=6 \
	--lost-list=stash --checksum --run --force $(lt_devs $(lt_all)) >/dev/null 2>&1; then
	rk_fail "S8: --lost-list=stash with --checksum was created"
else
	rk_pass "S8: mdadm refuses --lost-list=stash with --checksum"
fi
lt_teardown
# S10: --lost-list=stash-meta: the stash for metadata writes, kept in the
# superblock (examine) and in effect (md/rk_stash scope)
lt_attach "$LT_DIR/live" 6
if sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --raid-devices=6 \
	--lost-list=stash-meta --run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 &&
   sudo "$MDADM" --examine /dev/mapper/rkstash0 | grep -q "Lost Stash : on, metadata writes"; then
	lt_mdname
	if grep -q "scope meta" /sys/block/$MDNAME/md/rk_stash && [ "$(lt_map)" = on ]; then
		rk_pass "S10: --lost-list=stash-meta: examine and md/rk_stash say metadata writes, the row map is on"
	else
		rk_fail "S10: md/rk_stash: $(cut -c1-40 /sys/block/$MDNAME/md/rk_stash)"
	fi
else
	rk_fail "S10: --lost-list=stash-meta create or examine"
fi
lt_teardown
# S9: no --lost-list, no list and no stash (the option's default)
lt_attach "$LT_DIR/live" 6
if sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --raid-devices=6 \
	--run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 &&
   ! sudo "$MDADM" --examine /dev/mapper/rkstash0 | grep -qE "Lost List|Lost Stash"; then
	rk_pass "S9: without --lost-list: neither the list nor the stash"
else
	rk_fail "S9: a plain create got the lost list or the stash"
fi
lt_teardown

sudo rm -rf "$LT_DIR"
rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
			|| rk_fail "kernel WARN/BUG during the run"
rk_summary
