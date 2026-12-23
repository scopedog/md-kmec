#!/bin/bash
#
# raidkm-test-lost.sh — the lost list (--lost-list): a dirty + degraded start
# that serves read errors instead of wrong data.
#
# A crash image is taken under the power-cut harness's workload
# (raidkm-pc-io.py: self-describing 4 KiB blocks, 1-64 per write, a durable
# journal after every fdatasync): every member sits on dm-linear over a loop
# file, all are suspended (noflush) at once and the files copied.  The image
# is then assembled with members missing and no --force, and judged by the
# same oracle as the harness: every block holds a generation between its
# durable one and the last issued (a write in flight may land or not), or
# reads as an error -- the block is on the list.  Garbage, a misplaced or a
# stale block is a failure.
# Cases:
#   T1. create: --examine shows the list, md/rk_lost count 0.
#   T2. m=2, one member missing: starts, 0 wrong blocks, read errors == count.
#   T3. restart: the list comes back from the members (count, generation).
#   T4. a write over a listed block: reads back, leaves the list.
#   T5. negative control: lost_test_no_check=1 (rows called checked unread)
#       serves wrong blocks on the same image (when it has torn stripes).
#   T6. m=2, two members missing: refused (no parity left to check with).
#   T7. m=3: one member missing: start, 0 wrong blocks; two missing: refused
#       (one parity left over cannot tell every torn stripe).
#   T16. m=3, one missing, every row checked, then a second member fails: the
#       rows checked whole stay readable, 0 wrong.
#   T17. m=3, one missing, 4 KiB of a survivor unreadable: the rest of its
#       chunk is still checked and served.
#   T18. m=2, one missing, every row checked; then a block of another member
#       in each torn stripe cannot be read: an error, never rebuilt from torn
#       parity (and it can be, unchecked).
#   T19. no data member missing (all there, or one parity): a read error that
#       goes away before the row check reads the block again: served, not
#       listed -- in a whole stripe, and in a torn one.
#   T21. a bad sector in a whole stripe of a dirty array, every member there:
#       rebuilt from parity, not listed; in a torn stripe: an error.
#   T20. a torn stripe whose stale parity cannot be read at the row check and
#       can be later: not taken as whole, so a member failing then reads as an
#       error, never rebuilt from that parity.
#   T22. --row-map over members that held data (parity never computed): rows
#       the map has as unwritten are not taken for torn, 0 read errors there.
#   T23. the same dirty array with every member there: rows first written after
#       the start stay readable when a member then fails.
#   T24. mdadm refuses --lost-list --row-map over members that hold data, and
#       takes it with --write-zeroes: then a crash with nothing in flight lists
#       nothing, also in rows written in part.
#   T15. a torn write that one left-over parity cannot see (m=3, two data
#       columns missing): refused at the start, and with the second member
#       failing after it, never wrong data.
#   T8. without --lost-list: the dirty degraded start is refused, as before.
#   T9. a read-only start lists blocks in memory and writes nothing; the
#       first write after --readwrite saves the list.
#   T10. mdadm refuses --lost-list with metadata 1.0 or a write journal,
#       and --add-parity on a lost-list array.
#   T11. the missing member re-added: its listed blocks are restored from
#       it, and the strict oracle passes with no read error.
#   T12. a blank disk in its slot instead: nothing restored.
#   T13. a member that failed before the crash, re-added: nothing restored
#       from its stale copy, the oracle stays clean.
#   T14. a survivor fails reads (dm error over 8 rows of it) during the
#       row check of a read-only start: those rows cannot be checked
#       (rows_unverifiable), their blocks are listed, 0 wrong blocks, and
#       every read error is a listed block.
# Needs ~3 GB in LT_DIR; loop files, not brd: the image is a file copy.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

LT_DIR="${LT_DIR:-/var/tmp/raidkm-lost}"
LT_SZ="${LT_SZ:-48M}"
LT_CUT="${LT_CUT:-6}"
LT_CHUNK="${LT_CHUNK:-64}"
LT_SEED="${LT_SEED:-$(date +%s)}"
PCIO="$(dirname "${BASH_SOURCE[0]}")/raidkm-pc-io.py"
LT_BLOCKS=0
LT_JBYTES=0
P_LOST=/sys/module/raidkm/parameters
MD=/dev/md171  # numeric: /dev/md/<name> needs udev's naming rule
MDNAME=
NDEV=0

lt_mdname() { MDNAME=$(basename "$(readlink -f $MD 2>/dev/null)"); }

lt_teardown() {
	local m i
	for m in $(awk '/^md/{print $1}' /proc/mdstat); do
		[ -e /sys/block/$m/md/rk_lost ] && sudo "$MDADM" --stop /dev/$m >/dev/null 2>&1
	done
	sudo udevadm settle 2>/dev/null
	for i in $(seq 0 31); do
		sudo dmsetup remove --retry rklost$i >/dev/null 2>&1
	done
	for i in $(sudo losetup -a | grep "$LT_DIR" | cut -d: -f1); do
		sudo losetup -d "$i"
	done
}
trap 'lt_teardown; rk_unmask_md_udev' EXIT

# lt_attach <dir> <n>: rklost0..n-1 = dm-linear over loop files <dir>/m$i.img
lt_attach() {
	local i l s
	NDEV=$2
	for i in $(seq 0 $(($2 - 1))); do
		l=$(sudo losetup --direct-io=on -f --show "$1/m$i.img") || return 1
		s=$(sudo blockdev --getsz "$l")
		echo "0 $s linear $l 0" | sudo dmsetup create rklost$i || return 1
	done
}
lt_devs() { local i; for i in "$@"; do echo -n "/dev/mapper/rklost$i "; done; }
lt_all() { seq 0 $((NDEV - 1)); }
lt_without() { lt_all | grep -vxF -f <(printf '%s\n' "$@"); }

# lt_image <m> <n> <extra create args...>: $LT_DIR/img = crash image
lt_image() {
	local m=$1 n=$2 i s wl pids=()
	shift 2
	lt_teardown
	sudo rm -rf "$LT_DIR"
	sudo mkdir -p "$LT_DIR/live" "$LT_DIR/img"
	sudo chmod 1777 "$LT_DIR"	# the workload's log, as the caller
	for i in $(seq 0 $((n - 1))); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" "$n" || return 1
	if [ -n "${LT_FILL:-}" ]; then	# the members hold data already
		for i in $(lt_all); do
			sudo dd if=/dev/urandom of=/dev/mapper/rklost$i bs=1M \
				oflag=direct status=none 2>/dev/null
		done
	fi
	sudo "$MDADM" --create $MD --level=raidkm --parity-count="$m" \
		--layout=rotating --raid-devices="$n" --chunk="$LT_CHUNK" \
		--bitmap=internal "$@" --run --force $(lt_devs $(lt_all)) \
		>/dev/null 2>&1 || return 1
	lt_mdname
	rk_wait_idle
	rk_set_test_stripe_size || return 1
	LT_BLOCKS=$(( $(sudo blockdev --getsize64 $MD) / 4096 * 3 / 4 ))
	sudo rm -f "$LT_DIR/journal" "$LT_DIR/gens"
	sudo python3 "$PCIO" run --dev $MD --blocks "$LT_BLOCKS" --threads 8 \
		--sync-every 16 --seed "$LT_SEED" --seconds 120 --stop-on-error \
		--journal "$LT_DIR/journal" --gens "$LT_DIR/gens" \
		> "$LT_DIR/run.log" 2>&1 &
	wl=$!
	if [ -n "${LT_FAIL_EARLY:-}" ]; then
		# a member that fails while the writes go on: behind at the cut
		sleep 2
		sudo "$MDADM" $MD --fail /dev/mapper/rklost$LT_FAIL_EARLY >/dev/null 2>&1
	fi
	sleep "$LT_CUT"
	for i in $(lt_all); do
		sudo dmsetup suspend --noflush --nolockfs rklost$i &
		pids+=($!)
	done
	wait "${pids[@]}"
	# what the workload had made durable by the cut
	LT_JBYTES=$(sudo stat -c %s "$LT_DIR/journal" 2>/dev/null)
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/img/"
	# every member to an error table, then resumed without waiting for
	# udev: a member resumed while another is still suspended can leave
	# udev probing the array (stuck behind the suspended one) and a synced
	# resume waiting for that udev event
	for i in $(lt_all); do
		s=$(sudo blockdev --getsz /dev/mapper/rklost$i)
		echo "0 $s error" | sudo dmsetup load rklost$i
	done
	for i in $(lt_all); do
		sudo dmsetup resume --noudevsync rklost$i
	done
	sudo udevadm settle 2>/dev/null
	wait $wl 2>/dev/null	# --stop-on-error: its first failed write ends it
	lt_teardown
	sudo rm -rf "$LT_DIR/live"
	rk_log "image: seed $LT_SEED, $LT_BLOCKS blocks, $(tail -1 "$LT_DIR/run.log")"
	# a workload that never ran leaves a clean image: every case would
	# then test nothing
	if [ -z "$LT_JBYTES" ] || [ "$LT_JBYTES" -eq 0 ]; then
		echo "the workload made nothing durable before the cut" >&2
		return 1
	fi
}

# lt_start <missing...>: a fresh copy of the image, assembled without them
lt_start() {
	lt_teardown
	sudo rm -rf "$LT_DIR/deg"
	sudo mkdir -p "$LT_DIR/deg"
	sudo cp --sparse=always "$LT_DIR"/img/m*.img "$LT_DIR/deg/"
	lt_attach "$LT_DIR/deg" "$NDEV" || return 1
	rk_dmesg_clear
	sudo "$MDADM" --assemble --run $MD $(lt_devs $(lt_without "$@")) \
		>/dev/null 2>&1
	lt_mdname
	grep -q "^$MDNAME : active" /proc/mdstat 2>/dev/null
}

# lt_eio -> "blocks-with-read-errors first-such-block" over the whole array
lt_eio() {
	sudo python3 - "$MD" <<'EOF2'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
size = os.lseek(fd, 0, os.SEEK_END)
eio, first = 0, -1
for off in range(0, size, 4096):
    try:
        os.preadv(fd, [buf], off)
    except OSError:
        eio += 1
        if first < 0:
            first = off // 4096
print(eio, first)
EOF2
}

# lt_oracle [--allow-unreadable]: the harness's verify over the workload's
# blocks; prints its last line, returns its status
lt_oracle() {
	local out rc
	out=$(sudo python3 "$PCIO" verify --dev $MD --blocks "$LT_BLOCKS" \
		--journal "$LT_DIR/journal" --journal-bytes "$LT_JBYTES" \
		--gens "$LT_DIR/gens" "$@" 2>&1); rc=$?
	echo "$out" | tail -1
	return $rc
}

# a failing case's crash image and journal, to look at later
lt_keep() {
	local d=${LT_KEEP:-/var/tmp/raidkm-lost-keep}/$1-$LT_SEED
	sudo mkdir -p "$d" && sudo cp -r --sparse=always "$LT_DIR/img" "$LT_DIR/journal" \
		"$LT_DIR/gens" "$d/" &&
		echo "jbytes $LT_JBYTES blocks $LT_BLOCKS missing $LT_MISS" | sudo tee "$d/env" >/dev/null
	rk_log "kept the image in $d"
}

lt_count() { sed -n 's/^count //p' /sys/block/$MDNAME/md/rk_lost 2>/dev/null; }
lt_gen() { sed -n 's/^generation //p' /sys/block/$MDNAME/md/rk_lost 2>/dev/null; }

# lt_pick <set>...: start without the first set (each a quoted member list)
# whose start lists a block once every row is checked (a full read), so the
# case covers torn stripes; else without the first set.  Leaves the array
# running; LT_MISS = the set, LT_EIO / LT_FIRST = the full read's result.
lt_pick() {
	local set
	LT_MISS=""
	for set in "$@"; do
		lt_start $set || continue
		read -r LT_EIO LT_FIRST <<< "$(lt_eio)"
		if [ "$(lt_count)" -gt 0 ]; then
			LT_MISS=$set
			return 0
		fi
		lt_teardown
	done
	LT_MISS=$1
	lt_start $1 || return 1
	read -r LT_EIO LT_FIRST <<< "$(lt_eio)"
}

rk_load_modules || exit 1
rk_mask_md_udev
command -v python3 >/dev/null 2>&1 || rk_skip "python3 not installed"
command -v dmsetup >/dev/null 2>&1 || rk_skip "dmsetup not installed"
[ -e /sys/module/raidkm/parameters/lost_test_no_check ] ||
	rk_skip "this raidkm has no lost list"
rk_dmesg_clear

# ---- T1-T5: m=2 ---------------------------------------------------------
if ! lt_image 2 10 --lost-list; then
	rk_fail "T1: could not create the m=2 image"
	rk_summary
	exit 1
fi
lt_attach "$LT_DIR/img" 10
if sudo "$MDADM" --examine /dev/mapper/rklost0 | grep -q "Lost List : on"; then
	rk_pass "T1: --examine shows the lost list"
else
	rk_fail "T1: --examine does not show the lost list"
fi
lt_teardown

if lt_pick 3 0 1 2 4 5 6 7 8 9; then
	rk_pass "T2: dirty + degraded (m=2, member $LT_MISS missing) started without --force"
	sudo dmesg | grep -q "starting dirty degraded array: each row" &&
		rk_pass "T2: the start says rows are checked" ||
		rk_fail "T2: no 'checked' message at the start"
	if v=$(lt_oracle --allow-unreadable); then
		rk_pass "T2: oracle: no block wrong ($v)"
	else
		rk_fail "T2: oracle: $v"
	fi
	eio=$LT_EIO
	first=$LT_FIRST
	cnt=$(lt_count)
	[ "$eio" = "$cnt" ] && rk_pass "T2: read errors == list count ($cnt)" ||
		rk_fail "T2: $eio read errors but $cnt on the list"
	gen=$(lt_gen)
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo "$MDADM" --assemble --run $MD $(lt_devs $(lt_without $LT_MISS)) >/dev/null 2>&1
	lt_mdname
	if [ "$(lt_count)" = "$cnt" ] && [ "$(lt_gen)" = "$gen" ]; then
		rk_pass "T3: restart: the list came back ($cnt entries, generation $gen)"
	else
		rk_fail "T3: restart: count $(lt_count) gen $(lt_gen), was $cnt / $gen"
	fi
	if [ "$first" -ge 0 ]; then
		sudo dd if=/dev/urandom of="$LT_DIR/blk" bs=4096 count=1 status=none
		sudo dd if="$LT_DIR/blk" of=$MD bs=4096 seek="$first" count=1 \
			oflag=direct conv=notrunc status=none
		sudo dd if=$MD of="$LT_DIR/back" bs=4096 skip="$first" count=1 \
			iflag=direct status=none 2>/dev/null
		if sudo cmp -s "$LT_DIR/blk" "$LT_DIR/back" &&
		   [ "$(lt_count)" = $((cnt - 1)) ]; then
			rk_pass "T4: a write over a listed block reads back and leaves the list"
		else
			rk_fail "T4: listed block $first after a write: count $(lt_count) (was $cnt)"
		fi
	else
		rk_skip_check "T4: no missing member of this image leaves a torn stripe"
	fi
	lt_teardown
	# Negative control: rows called checked without reading them.  A torn
	# stripe whose only damage is a write in flight on the missing member
	# itself serves a valid old or new block, so look for a missing member
	# whose torn stripes hurt a committed neighbour.
	t5=""
	for try in 1 2 3; do
		if [ "$try" -gt 1 ]; then
			# a new image: this one tore only blocks in flight
			LT_SEED=$((LT_SEED + 1))
			lt_image 2 10 --lost-list || break
		fi
		echo 1 | sudo tee /sys/module/raidkm/parameters/lost_test_no_check >/dev/null
		for miss in 3 0 1 2 4 5 6 7 8 9; do
			lt_start $miss || continue
			if ! v=$(lt_oracle --allow-unreadable); then
				t5="image $try, without member $miss: $v"
				break
			fi
			lt_teardown
		done
		echo 0 | sudo tee /sys/module/raidkm/parameters/lost_test_no_check >/dev/null
		lt_teardown
		[ -n "$t5" ] && break
	done
	if [ -n "$t5" ]; then
		rk_pass "T5: negative control: unchecked rows serve wrong blocks ($t5)"
	else
		rk_skip_check "T5: no member of 3 images exposes a committed block (rerun with another LT_SEED)"
	fi
else
	rk_fail "T2: dirty + degraded with the lost list did not start"
	sudo dmesg | tail -4 | sed 's/^/      · /'
fi

# ---- T11/T12: the member comes back ------------------------------------------
# T11: re-added with its data, every restorable block is restored from it
# and the strict oracle (no read error allowed) passes.  T12: a blank disk in
# its slot restores nothing; the blocks stay listed.
if lt_start $LT_MISS; then
	read -r eio first <<< "$(lt_eio)"
	cnt=$(lt_count)
	if [ "$cnt" -gt 0 ]; then
		sudo "$MDADM" $MD --re-add /dev/mapper/rklost$LT_MISS >/dev/null 2>&1
		rk_wait_idle
		v=$(lt_oracle); rc=$?
		rest=$(sed -n 's/^restored //p' /sys/block/$MDNAME/md/rk_lost)
		if [ "$rc" = 0 ] && [ "$(lt_count)" = 0 ]; then
			rk_pass "T11: re-added member $LT_MISS: $rest block(s) restored, strict oracle clean ($v)"
		else
			rk_fail "T11: after the re-add: count $(lt_count), restored $rest, oracle: $v"
		fi
	else
		rk_skip_check "T11: nothing listed to restore"
	fi
	lt_teardown
fi
if [ "${cnt:-0}" -gt 0 ] && lt_start $LT_MISS; then
	read -r eio first <<< "$(lt_eio)"
	cnt=$(lt_count)
	sudo dd if=/dev/zero of=/dev/mapper/rklost$LT_MISS bs=1M count=8 \
		oflag=direct status=none
	sudo "$MDADM" --zero-superblock /dev/mapper/rklost$LT_MISS >/dev/null 2>&1
	sudo "$MDADM" $MD --add /dev/mapper/rklost$LT_MISS >/dev/null 2>&1
	rk_wait_idle
	v=$(lt_oracle --allow-unreadable); rc=$?
	if [ "$rc" = 0 ] && [ "$(lt_count)" = "$cnt" ]; then
		rk_pass "T12: a blank disk in slot $LT_MISS: nothing restored, $cnt still listed ($v)"
	else
		rk_fail "T12: blank disk: count $(lt_count) (was $cnt), oracle: $v"
	fi
	lt_teardown
fi

# ---- T9: read-only start writes nothing; the first write saves ------------
lt_teardown
sudo rm -rf "$LT_DIR/deg"
sudo mkdir -p "$LT_DIR/deg"
sudo cp --sparse=always "$LT_DIR"/img/m*.img "$LT_DIR/deg/"
lt_attach "$LT_DIR/deg" 10
before=$(sudo md5sum "$LT_DIR"/deg/m*.img | awk '{print $1}' | md5sum)
if sudo "$MDADM" --assemble --run --readonly $MD $(lt_devs $(lt_without $LT_MISS)) \
	>/dev/null 2>&1; then
	lt_mdname
	read -r eio first <<< "$(lt_eio)"
	cnt=$(lt_count)
	sudo udevadm settle 2>/dev/null
	after=$(sudo md5sum "$LT_DIR"/deg/m*.img | awk '{print $1}' | md5sum)
	if [ "$before" = "$after" ] && [ "$(lt_gen)" = 0 ]; then
		rk_pass "T9: read-only start: $cnt block(s) listed in memory, nothing written to the members"
	else
		rk_fail "T9: read-only start wrote to the members (generation $(lt_gen))"
	fi
	if [ "$cnt" -gt 0 ]; then
		sudo "$MDADM" --readwrite $MD >/dev/null 2>&1
		# a block that is not listed: the last of the array
		last=$(( $(sudo blockdev --getsize64 $MD) / 4096 - 1 ))
		sudo dd if=/dev/zero of=$MD bs=4096 seek="$last" count=1 \
			oflag=direct conv=notrunc status=none
		[ "$(lt_gen)" -gt 0 ] &&
			rk_pass "T9: the first write after --readwrite saved the list (generation $(lt_gen))" ||
			rk_fail "T9: a write after --readwrite left the list unsaved"
	else
		rk_skip_check "T9: nothing listed to save"
	fi
else
	rk_fail "T9: read-only dirty degraded start failed"
fi
lt_teardown

# ---- T14: a survivor read error during the row check ---------------------------
# Read-only: no resync pass checks rows before the error is in place.  A
# member's column of rows 0-7 (chunk-sized each) returns EIO; in a row
# where a missing column holds data, one missing plus one unreadable
# leaves k columns, nothing to compare with: the row must be listed.
lt_teardown
sudo rm -rf "$LT_DIR/deg"
sudo mkdir -p "$LT_DIR/deg"
sudo cp --sparse=always "$LT_DIR"/img/m*.img "$LT_DIR/deg/"
lt_attach "$LT_DIR/deg" 10
t14s=$(lt_without $LT_MISS | head -1)
if sudo "$MDADM" --assemble --run --readonly $MD $(lt_devs $(lt_without $LT_MISS)) \
	>/dev/null 2>&1; then
	lt_mdname
	t14off=$(sudo "$MDADM" --examine /dev/mapper/rklost$t14s |
		 awk '/Data Offset/ {print $4}')
	t14len=$(( LT_CHUNK * 2 * 8 ))
	read -r _ t14sz t14lin t14dev _ <<< "$(sudo dmsetup table rklost$t14s)"
	{
		echo "0 $t14off linear $t14dev 0"
		echo "$t14off $t14len error"
		echo "$((t14off + t14len)) $((t14sz - t14off - t14len)) linear $t14dev $((t14off + t14len))"
	} | sudo dmsetup load rklost$t14s &&
		sudo dmsetup suspend --noflush rklost$t14s &&
		sudo dmsetup resume rklost$t14s
	read -r eio first <<< "$(lt_eio)"
	cnt=$(lt_count)
	unv=$(sed -n 's/^rows_unverifiable //p' /sys/block/$MDNAME/md/rk_lost)
	if ! v=$(lt_oracle --allow-unreadable); then
		rk_fail "T14: survivor $t14s failing reads: oracle: $v"
	elif [ "${unv:-0}" -lt 1 ]; then
		rk_fail "T14: survivor $t14s failing reads, but rows_unverifiable ${unv:-?} (member $LT_MISS missing)"
	elif [ "$eio" != "$cnt" ]; then
		rk_fail "T14: $eio read errors but $cnt on the list"
	else
		rk_pass "T14: survivor $t14s failing reads in rows 0-7: $unv row piece(s) unverifiable, $cnt listed, read errors == list, 0 wrong ($v)"
	fi
else
	rk_fail "T14: read-only dirty degraded start failed"
fi
lt_teardown

# ---- T10: mdadm refuses what the kernel would --------------------------------
sudo mkdir -p "$LT_DIR/small"
for i in 0 1 2 3 4; do sudo truncate -s 32M "$LT_DIR/small/s$i.img"; done
SM=()
for i in 0 1 2 3 4; do SM+=("$(sudo losetup -f --show "$LT_DIR/small/s$i.img")"); done
out=$(sudo "$MDADM" --create /dev/md174 -e 1.0 --level=raidkm --parity-count=2 \
	--raid-devices=4 --lost-list --run --force "${SM[@]:0:4}" 2>&1)
echo "$out" | grep -q "needs metadata 1.1 or 1.2" &&
	rk_pass "T10: --lost-list with metadata 1.0 refused" ||
	rk_fail "T10: metadata 1.0 not refused: $(echo "$out" | tail -1)"
out=$(sudo "$MDADM" --create /dev/md174 --level=raidkm --parity-count=2 \
	--raid-devices=4 --lost-list --write-journal "${SM[4]}" --run --force \
	"${SM[@]:0:4}" 2>&1)
echo "$out" | grep -q "not supported with a write journal or PPL" &&
	rk_pass "T10: --lost-list with a write journal refused" ||
	rk_fail "T10: journal not refused: $(echo "$out" | tail -1)"
if sudo "$MDADM" --create /dev/md174 --level=raidkm --parity-count=2 \
	--layout=parity-last --raid-devices=4 --lost-list --run --force \
	"${SM[@]:0:4}" >/dev/null 2>&1; then
	rk_wait_idle
	out=$(sudo "$MDADM" --grow /dev/md174 --add-parity "${SM[4]}" 2>&1)
	echo "$out" | grep -q "with a lost list is not supported" &&
		rk_pass "T10: --add-parity on a lost-list array refused" ||
		rk_fail "T10: --add-parity not refused: $(echo "$out" | tail -1)"
	sudo "$MDADM" --stop /dev/md174 >/dev/null 2>&1
else
	rk_fail "T10: could not create a 4-member lost-list array"
fi
for d in "${SM[@]}"; do sudo losetup -d "$d"; done
sudo rm -rf "$LT_DIR/small"

if lt_start 3 7; then
	rk_fail "T6: m=2 with two members missing STARTED (must be refused)"
else
	rk_pass "T6: m=2 with two members missing refused"
fi
lt_teardown

# ---- T7: m=3 ------------------------------------------------------------
if lt_image 3 10 --lost-list; then
	for nmiss in 1; do
		lt_pick 4 0 1 2 3 5 6 7 8 9
		if [ $? != 0 ]; then
			rk_fail "T7: m=3 with $nmiss member(s) missing did not start"
			lt_teardown
			continue
		fi
		if v=$(lt_oracle --allow-unreadable); then
			rk_pass "T7: m=3 without [$LT_MISS]: oracle: no block wrong ($v; list $(lt_count))"
		else
			rk_fail "T7: m=3 without [$LT_MISS]: oracle: $v"
			lt_keep T7
		fi
		[ "$LT_EIO" = "$(lt_count)" ] &&
			rk_pass "T7: m=3 without [$LT_MISS]: read errors == list count ($LT_EIO)" ||
			rk_fail "T7: m=3 without [$LT_MISS]: $LT_EIO read errors, $(lt_count) on the list"
		lt_teardown
	done
	bad=""
	for set in "4 8" "0 5" "1 6" "2 7" "3 9"; do
		lt_start $set && bad="$bad [$set]"
		lt_teardown
	done
	[ -z "$bad" ] && rk_pass "T7: m=3 with two members missing refused" ||
		rk_fail "T7: m=3 with two members missing STARTED:$bad"

	# T16, T17: read-auto, so that no resync puts the rows right first
	ro=/sys/module/md_mod/parameters/start_ro
	echo 1 | sudo tee $ro >/dev/null
	if lt_start 4; then
		read -r e1 _ <<< "$(lt_eio)"
		sudo "$MDADM" $MD --fail /dev/mapper/rklost8 >/dev/null 2>&1
		read -r e2 _ <<< "$(lt_eio)"
		v=$(lt_oracle --allow-unreadable) && rc=0 || rc=1
		# a torn row lists its missing blocks whole: 2 x 16 of each; the
		# array has LT_BLOCKS * 4 / 3 blocks
		if [ $rc != 0 ]; then
			rk_fail "T16: a second member failed: oracle: $v"
			lt_keep T16
		elif [ "$e2" -gt $(( (e1 + 8) * 64 )) ] || [ "$e2" -gt $((LT_BLOCKS / 10)) ]; then
			rk_fail "T16: a second member failed: $e2 read errors ($e1 before): rows checked whole were listed"
		else
			rk_pass "T16: a second member failed after the check: $e2 read errors ($e1 before), 0 wrong"
		fi
	else
		rk_fail "T16: did not start"
	fi
	lt_teardown
	if lt_start 4; then
		t=/dev/mapper/rklost1
		o=$(sudo "$MDADM" --examine $t | awk '/Data Offset/ {print $4}')
		read -r _ sz _ dev _ <<< "$(sudo dmsetup table rklost1)"
		b=$((o + 64 * 2 * 300 + 8 * 5))	# row 300, its block 5
		{
			echo "0 $b linear $dev 0"
			echo "$b 8 error"
			echo "$((b + 8)) $((sz - b - 8)) linear $dev $((b + 8))"
		} | sudo dmsetup load rklost1 &&
			sudo dmsetup suspend --noflush rklost1 &&
			sudo dmsetup resume rklost1
		read -r e3 _ <<< "$(lt_eio)"
		v=$(lt_oracle --allow-unreadable) && rc=0 || rc=1
		if [ $rc != 0 ]; then
			rk_fail "T17: 4 KiB of a survivor unreadable: oracle: $v"
		elif [ "$e3" -gt $((e1 + 8)) ]; then
			rk_fail "T17: 4 KiB of a survivor unreadable: $e3 read errors ($e1 without)"
		else
			rk_pass "T17: 4 KiB of a survivor unreadable: $e3 read errors ($e1 without), 0 wrong"
		fi
	else
		rk_fail "T17: did not start"
	fi
	lt_teardown
	echo 0 | sudo tee $ro >/dev/null
else
	rk_fail "T7: could not create the m=3 image"
fi

# ---- T15: a tear one left-over parity cannot see ------------------------
# row 0 of 7+3: the write of one block of data column 1 reached the data and
# P1, not P0 and P2; columns 0 and 2 missing decode to blocks never written
lt_blind() {	# the image in $LT_DIR/img, columns' members in B_M0 B_M2
	local i s
	lt_teardown
	sudo rm -rf "$LT_DIR"
	sudo mkdir -p "$LT_DIR/live" "$LT_DIR/img"
	sudo chmod 1777 "$LT_DIR"
	for i in $(seq 0 9); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" 10 || return 1
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=3 --layout=rotating \
		--raid-devices=10 --chunk=64 --bitmap=internal --lost-list \
		--run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 || return 1
	lt_mdname
	rk_wait_idle
	echo 600 | sudo tee /sys/block/$MDNAME/md/safe_mode_delay >/dev/null
	dd if=/dev/urandom of="$LT_DIR/row" bs=448k count=1 status=none
	dd if=/dev/urandom of="$LT_DIR/new" bs=4k count=1 status=none
	sudo dd if="$LT_DIR/row" of=$MD bs=448k oflag=direct status=none
	sudo mkdir -p "$LT_DIR/old"
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/old/"
	sudo dd if="$LT_DIR/new" of=$MD bs=4k seek=16 oflag=direct status=none
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/img/"
	s=$(sudo "$MDADM" --examine /dev/mapper/rklost0)
	echo "$s" | grep -q 'State : active' || { echo "the image is clean" >&2; return 1; }
	B_OFF=$(echo "$s" | awk '/Data Offset/{print $4 * 512}')
	lt_teardown
	# row 0: parity j on member 9 + j, data g on 12 + g (mod 10)
	for i in 9 1; do	# P0 and P2 as they were
		sudo dd if="$LT_DIR/old/m$i.img" of="$LT_DIR/img/m$i.img" bs=4k count=1 \
			iflag=skip_bytes oflag=seek_bytes skip=$B_OFF seek=$B_OFF \
			conv=notrunc status=none
	done
	B_M0=2 B_M2=4
	cmp -s -i 0:$B_OFF -n 4096 "$LT_DIR/new" "$LT_DIR/img/m3.img"
}
# without column 0 and read-auto (no resync puts the stripe right first), then
# column 2's member fails
lt_blind_start() {
	local ro=/sys/module/md_mod/parameters/start_ro rc=0
	echo 1 | sudo tee $ro >/dev/null
	lt_start $B_M0 || rc=1
	echo 0 | sudo tee $ro >/dev/null
	[ $rc = 0 ] && sudo "$MDADM" $MD --fail /dev/mapper/rklost$B_M2 >/dev/null 2>&1
	return $rc
}
lt_blind_read() {	# -> "col0:ok|eio|WRONG col2:..."
	local c
	for c in 0 2; do
		if sudo dd if=$MD of="$LT_DIR/rd" bs=4k skip=$((c * 16)) count=1 \
			iflag=direct status=none 2>/dev/null; then
			cmp -s -n 4096 -i $((c * 65536)):0 "$LT_DIR/row" "$LT_DIR/rd" &&
				echo -n "col$c:ok " || echo -n "col$c:WRONG "
		else
			echo -n "col$c:eio "
		fi
	done
}
if lt_blind; then
	if lt_start $B_M0 $B_M2; then
		rk_fail "T15: columns 0 and 2 missing STARTED: $(lt_blind_read)"
	else
		rk_pass "T15: columns 0 and 2 missing refused"
	fi
	lt_teardown
	if lt_blind_start; then
		v=$(lt_blind_read)
		case "$v" in
		*WRONG*) rk_fail "T15: column 2's member failed after the start: $v" ;;
		*eio*) rk_pass "T15: column 2's member failed after the start: $v(never wrong)" ;;
		*) rk_fail "T15: neither block read as an error: $v(is the tear there?)" ;;
		esac
	else
		rk_fail "T15: column 0 missing did not start"
	fi
	# negative control: without the check the same stripe decodes wrong
	lt_teardown
	echo 1 | sudo tee $P_LOST/lost_test_no_check >/dev/null
	if lt_blind_start; then
		v=$(lt_blind_read)
		case "$v" in
		*WRONG*) rk_pass "T15: negative control: unchecked, it is wrong ($v)" ;;
		*) rk_fail "T15: negative control: unchecked, $v(the tear is not blind)" ;;
		esac
	else
		rk_fail "T15: negative control did not start"
	fi
	echo 0 | sudo tee $P_LOST/lost_test_no_check >/dev/null
else
	rk_fail "T15: could not make the torn image"
fi
lt_teardown
# ---- T18: a read error in a torn stripe, after the row was checked ----------------
# 8+2, row 0: the write of one block of data column 1 reached the data, not P
# and Q.  Column 0 missing: its block is listed.  Then column 2 cannot be read.
lt_torn2() {
	local i s
	lt_teardown
	sudo rm -rf "$LT_DIR"
	sudo mkdir -p "$LT_DIR/live" "$LT_DIR/img" "$LT_DIR/old"
	sudo chmod 1777 "$LT_DIR"
	for i in $(seq 0 9); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" 10 || return 1
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=10 --chunk=64 --bitmap=internal --lost-list \
		--run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 || return 1
	lt_mdname
	rk_wait_idle
	echo 600 | sudo tee /sys/block/$MDNAME/md/safe_mode_delay >/dev/null
	dd if=/dev/urandom of="$LT_DIR/row" bs=512k count=1 status=none
	sudo dd if="$LT_DIR/row" of=$MD bs=512k oflag=direct status=none
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/old/"
	sudo dd if=/dev/urandom of=$MD bs=4k seek=16 count=1 oflag=direct status=none
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/img/"
	s=$(sudo "$MDADM" --examine /dev/mapper/rklost0)
	echo "$s" | grep -q 'State : active' || { echo "the image is clean" >&2; return 1; }
	B_OFF=$(echo "$s" | awk '/Data Offset/{print $4 * 512}')
	lt_teardown
	# row 0: P on member 9, Q on 0, data column g on 1 + g
	for i in 9 0; do
		sudo dd if="$LT_DIR/old/m$i.img" of="$LT_DIR/img/m$i.img" bs=4k count=1 \
			iflag=skip_bytes oflag=seek_bytes skip=$B_OFF seek=$B_OFF \
			conv=notrunc status=none
	done
	# column 1 (member 2) holds the new block, P and Q the old ones
	! cmp -s -i $B_OFF:$B_OFF -n 4096 "$LT_DIR/img/m2.img" "$LT_DIR/old/m2.img" &&
		cmp -s -i $B_OFF:$B_OFF -n 4096 "$LT_DIR/img/m9.img" "$LT_DIR/old/m9.img"
}
# column 2 (member 3): its first 4 KiB of row 0 fails from now on
lt_bad3() {
	local t sz dev b=$((B_OFF / 512))
	read -r _ sz _ dev _ <<< "$(sudo dmsetup table rklost3)"
	{
		echo "0 $b linear $dev 0"
		echo "$b 8 error"
		echo "$((b + 8)) $((sz - b - 8)) linear $dev $((b + 8))"
	} | sudo dmsetup load rklost3 &&
		sudo dmsetup suspend --noflush rklost3 && sudo dmsetup resume rklost3
}
lt_t18() {	# -> "ok|eio|WRONG" for column 2 block 0 after the row was checked
	local ro=/sys/module/md_mod/parameters/start_ro rc=0
	echo 1 | sudo tee $ro >/dev/null
	lt_start 1 || rc=1
	echo 0 | sudo tee $ro >/dev/null
	[ $rc = 0 ] || { echo "nostart"; return; }
	# the row checked: column 0 (missing) reads as an error where it is torn
	sudo dd if=$MD of=/dev/null bs=64k count=1 iflag=direct status=none 2>/dev/null
	lt_bad3
	if sudo dd if=$MD of="$LT_DIR/rd" bs=4k skip=32 count=1 iflag=direct status=none 2>/dev/null; then
		cmp -s -n 4096 -i 131072:0 "$LT_DIR/row" "$LT_DIR/rd" && echo ok || echo WRONG
	else
		echo eio
	fi
	lt_teardown
}
if lt_torn2; then
	v=$(lt_t18)
	case "$v" in
	eio) rk_pass "T18: a read error in a torn stripe after the check reads as an error" ;;
	ok) rk_fail "T18: served, as if the stripe were whole (is it torn?)" ;;
	*) rk_fail "T18: a read error in a torn stripe after the check: $v" ;;
	esac
	echo 1 | sudo tee $P_LOST/lost_test_no_check >/dev/null
	v=$(lt_t18)
	echo 0 | sudo tee $P_LOST/lost_test_no_check >/dev/null
	rk_log "T18: the same with no row check: $v"
else
	rk_fail "T18: could not make the torn image"
fi
lt_teardown

# ---- T19: a read error gone by the time the row is checked ------------------------
# The T18 image with no data column missing: block 1 of column 2 (its stripe is
# whole) and block 0 (torn): the check reads the block, so it must not be listed.
lt_t19() {	# <block> <missing...> -> "ok|eio|WRONG parked N count N"
	local ro=/sys/module/md_mod/parameters/start_ro rc=0 t pid r b=$1
	shift
	echo 1 | sudo tee $ro >/dev/null
	lt_start "$@" || rc=1
	echo 0 | sudo tee $ro >/dev/null
	[ $rc = 0 ] || { echo "nostart"; return; }
	# a parity missing: the row is checked now.  Checked with the error
	# there, nothing is left to compare and the block is listed, rightly;
	# whether udev's probe (it reads the first 64 KiB) comes first is a race
	[ $# = 0 ] || sudo dd if=$MD of=/dev/null bs=64k count=1 iflag=direct \
		status=none 2>/dev/null
	t=$(sudo dmsetup table rklost3)
	B_OFF=$((B_OFF + b * 4096)) lt_bad3
	echo 4000 | sudo tee $P_LOST/lost_test_parked_ms >/dev/null
	sudo dd if=$MD of="$LT_DIR/rd" bs=4k skip=$((32 + b)) count=1 iflag=direct status=none 2>/dev/null &
	pid=$!
	sleep 2
	echo "$t" | sudo dmsetup load rklost3 &&
		sudo dmsetup suspend --noflush rklost3 && sudo dmsetup resume rklost3
	r=eio
	wait $pid && { cmp -s -n 4096 -i $((131072 + b * 4096)):0 "$LT_DIR/row" "$LT_DIR/rd" && r=ok || r=WRONG; }
	echo 0 | sudo tee $P_LOST/lost_test_parked_ms >/dev/null
	echo "$r parked $(sed -n 's/^parked //p' /sys/block/$MDNAME/md/rk_lost) count $(lt_count)"
	lt_teardown
}
if [ ! -e $P_LOST/lost_test_parked_ms ]; then
	rk_skip_check "T19: no lost_test_parked_ms in this module"
elif lt_torn2; then
	# every member there (the stripe is held for the check); member 0 (Q of
	# row 0) missing: the gate has checked the row before the error, and a
	# whole stripe then needs no hold
	for c in "1" "1 0" "0" "0 0"; do
		r=$(lt_t19 $c)
		n="block ${c%% *}, missing: $(echo "$c" | sed 's/^. *//;s/^$/none/')"
		case "$c:$r" in
		"1 0:ok parked "*" count 0") rk_pass "T19: ($n) a read error gone at the check: served, not listed" ;;
		*":ok parked 0 "*) rk_fail "T19: ($n) the stripe was never held, nothing tested: $r" ;;
		*":ok parked "*" count 0") rk_pass "T19: ($n) a read error gone at the check: served, not listed" ;;
		*) rk_fail "T19: ($n) a read error gone at the check: $r" ;;
		esac
	done
else
	rk_fail "T19: could not make the image"
fi
lt_teardown

# ---- T20: a parity not compared at the check -----------------------------------
# The T18 image with Q new as well: only P (member 9) is stale.  P's block 0
# cannot be read while the row is checked (the check: a read error of block 1
# that goes away, as T19); then it can, and member 3 fails.
lt_bad() {	# <member> <byte offset>: 4 KiB of it fails
	local sz dev b=$(($2 / 512))
	read -r _ sz _ dev _ <<< "$(sudo dmsetup table rklost$1)"
	printf '0 %d linear %s 0\n%d 8 error\n%d %d linear %s %d\n' $b $dev $b \
		$((b + 8)) $((sz - b - 8)) $dev $((b + 8)) | sudo dmsetup load rklost$1 &&
		sudo dmsetup suspend --noflush rklost$1 && sudo dmsetup resume rklost$1
}
lt_good() {	# <member> <table>
	echo "$2" | sudo dmsetup load rklost$1 &&
		sudo dmsetup suspend --noflush rklost$1 && sudo dmsetup resume rklost$1
}
lt_t20() {	# -> "ok|eio|WRONG parked N"
	local ro=/sys/module/md_mod/parameters/start_ro rc=0 t3 t9 pid r=eio pk
	echo 1 | sudo tee $ro >/dev/null
	lt_start || rc=1
	echo 0 | sudo tee $ro >/dev/null
	[ $rc = 0 ] || { echo "nostart"; return; }
	t3=$(sudo dmsetup table rklost3) t9=$(sudo dmsetup table rklost9)
	lt_bad 9 $B_OFF
	lt_bad 3 $((B_OFF + 4096))
	echo 4000 | sudo tee $P_LOST/lost_test_parked_ms >/dev/null
	sudo dd if=$MD of=/dev/null bs=4k skip=33 count=1 iflag=direct status=none 2>/dev/null &
	pid=$!
	sleep 2
	lt_good 3 "$t3"
	wait $pid
	echo 0 | sudo tee $P_LOST/lost_test_parked_ms >/dev/null
	pk=$(sed -n 's/^parked //p' /sys/block/$MDNAME/md/rk_lost)
	lt_good 9 "$t9"
	sudo "$MDADM" $MD --fail /dev/mapper/rklost3 >/dev/null 2>&1
	[ "$(cat /sys/block/$MDNAME/md/degraded)" = 1 ] || { echo "notfailed"; lt_teardown; return; }
	sudo dd if=$MD of="$LT_DIR/rd" bs=4k skip=32 count=1 iflag=direct status=none 2>/dev/null &&
		{ cmp -s -n 4096 -i 131072:0 "$LT_DIR/row" "$LT_DIR/rd" && r=ok || r=WRONG; }
	echo "$r parked $pk"
	lt_teardown
}
if [ ! -e $P_LOST/lost_test_parked_ms ]; then
	rk_skip_check "T20: no lost_test_parked_ms in this module"
elif lt_torn2 && sudo dd if="$LT_DIR/live/m0.img" of="$LT_DIR/img/m0.img" bs=4k count=1 \
	iflag=skip_bytes oflag=seek_bytes skip=$B_OFF seek=$B_OFF conv=notrunc status=none; then
	v=$(lt_t20)
	case "$v" in
	"eio parked "[1-9]*) rk_pass "T20: a parity not read at the check is not decoded from later ($v)" ;;
	*) rk_fail "T20: a parity not read at the check: $v" ;;
	esac
else
	rk_fail "T20: could not make the image"
fi
lt_teardown

# ---- T21: a sector that stays bad --------------------------------------------------
lt_t21() {	# <block> [load: writes elsewhere, the resync held] -> "ok|eio|WRONG count N"
	local ro=/sys/module/md_mod/parameters/start_ro rc=0 b=$1 r=eio fp=
	echo 1 | sudo tee $ro >/dev/null
	lt_start || rc=1
	echo 0 | sudo tee $ro >/dev/null
	[ $rc = 0 ] || { echo "nostart"; return; }
	if [ -n "${2:-}" ]; then
		echo frozen | sudo tee /sys/block/$MDNAME/md/sync_action >/dev/null
		sudo fio --name=l --filename=$MD --direct=1 --ioengine=libaio --rw=randwrite \
			--bs=4k --iodepth=32 --offset=16m --size=64m --runtime=8 --time_based \
			>/dev/null 2>&1 &
		fp=$!
		sleep 2
	fi
	lt_bad 3 $((B_OFF + b * 4096))
	sudo dd if=$MD of="$LT_DIR/rd" bs=4k skip=$((32 + b)) count=1 iflag=direct status=none 2>/dev/null &&
		{ cmp -s -n 4096 -i $((131072 + b * 4096)):0 "$LT_DIR/row" "$LT_DIR/rd" && r=ok || r=WRONG; }
	echo "$r count $(lt_count)"
	[ -z "$fp" ] || wait $fp
	lt_teardown
}
if lt_torn2; then
	v=$(lt_t21 1)
	[ "$v" = "ok count 0" ] && rk_pass "T21: a bad sector in a whole stripe of a dirty array is rebuilt ($v)" ||
		rk_fail "T21: a bad sector in a whole stripe of a dirty array: $v"
	v=$(lt_t21 1 load)
	[ "$v" = "ok count 0" ] && rk_pass "T21: ... also while the array is writing ($v)" ||
		rk_fail "T21: a bad sector in a whole stripe while the array is writing: $v"
	v=$(lt_t21 0)
	[ "$v" = "eio count 1" ] && rk_pass "T21: a bad sector in a torn stripe reads as an error ($v)" ||
		rk_fail "T21: a bad sector in a torn stripe: $v"
else
	rk_fail "T21: could not make the image"
fi
lt_teardown

# ---- T22/T23: the row map's unwritten rows ----------------------------------------
# The workload writes the first three quarters of the array; the rows of the
# last one stay U, and what the members hold there is not a stripe.
lt_uw() {	# read|write <first row>: every block of the rows from there on; write: one block per row
	sudo python3 - "$MD" "$1" "$2" $((LT_CHUNK / 4 * 8)) "$LT_DIR/uw" <<'EOF2'
import mmap, os, sys
dev, mode, row, rb, log = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
nb = os.lseek(fd, 0, os.SEEK_END) // 4096
buf = mmap.mmap(-1, 4096)
pat = lambda b: (b"uw%014d" % b) * 256
if mode == "write":
    mine = [r * rb + (r * 7) % rb for r in range(row, nb // rb)]
    for b in mine:
        buf[:] = pat(b)
        os.pwritev(fd, [buf], b * 4096)
    os.fsync(fd)
    open(log, "w").write("\n".join(map(str, mine)))
else:
    mine = set(map(int, open(log).read().split())) if os.path.exists(log) else set()
    eio = wrong = n = 0
    for b in range(row * rb, nb):
        n += 1
        try:
            os.preadv(fd, [buf], b * 4096)
            wrong += b in mine and buf[:] != pat(b)
        except OSError:
            eio += 1
    print("blocks %d written %d wrong %d eio %d" % (n, len(mine), wrong, eio))
EOF2
}
if [ ! -e /sys/module/raidkm/parameters/rowmap_test_no_rcw ]; then
	rk_skip_check "T22: this raidkm has no row map"
elif LT_FILL=1 lt_image 2 10 --lost-list --row-map; then
	LT_UROW=$((LT_BLOCKS / (LT_CHUNK / 4 * 8) + 1))
	sudo rm -f "$LT_DIR/uw"
	if lt_start 3; then
		uw=$(sed -n 's/^rows_unwritten //p' /sys/block/$MDNAME/md/rk_lost)
		v=$(lt_uw read $LT_UROW)
		o=$(lt_oracle --old-data --allow-unreadable); rc=$?
		if [ "${uw:-0}" -gt 0 ] && [[ "$v" == *"wrong 0 eio 0" ]] && [ $rc = 0 ]; then
			rk_pass "T22: rows never written are not listed ($uw rows; $v; $o)"
		else
			rk_fail "T22: rows never written: ${uw:-no} rows_unwritten, $v; oracle: $o"
		fi
	else
		rk_fail "T22: member 3 missing did not start"
	fi
	lt_teardown
	# every member there: nothing is checked, the rows go U -> N, then one fails
	echo 1 | sudo tee /sys/module/md_mod/parameters/start_ro >/dev/null
	lt_start; rc=$?
	echo 0 | sudo tee /sys/module/md_mod/parameters/start_ro >/dev/null
	if [ $rc = 0 ]; then
		echo frozen | sudo tee /sys/block/$MDNAME/md/sync_action >/dev/null
		lt_uw write $LT_UROW
		sudo "$MDADM" $MD --fail /dev/mapper/rklost3 >/dev/null 2>&1
		c=$(sed -n 's/^checking //p' /sys/block/$MDNAME/md/rk_lost)
		v=$(lt_uw read $LT_UROW)
		if [ "$c" = 1 ] && [[ "$v" == *"wrong 0 eio 0" ]] && [[ "$v" != *"written 0 "* ]]; then
			rk_pass "T23: rows first written after the start stay readable when a member fails ($v)"
		else
			rk_fail "T23: rows first written after the start, then a member failed: checking $c, $v"
		fi
	else
		rk_fail "T23: the dirty array did not start"
	fi
else
	rk_fail "T22: could not make the image"
fi
lt_teardown

# ---- T24: old data on the members, at create ---------------------------------------
lt_t24() {	# <create args>: 4+2 over members with old data -> mdadm's status
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=6 --chunk="$LT_CHUNK" --bitmap=internal --run "$@" \
		$(lt_devs $(lt_all)) >"$LT_DIR/create.log" 2>&1
}
lt_teardown
sudo rm -rf "$LT_DIR"
sudo mkdir -p "$LT_DIR/live" "$LT_DIR/img"
sudo chmod 1777 "$LT_DIR"
for i in $(seq 0 5); do sudo truncate -s 80M "$LT_DIR/live/m$i.img"; done	# mdadm looks at 64 MiB and up
if [ ! -e /sys/module/raidkm/parameters/rowmap_test_no_rcw ]; then
	rk_skip_check "T24: this raidkm has no row map"
elif lt_attach "$LT_DIR/live" 6; then
	for i in $(lt_all); do
		sudo dd if=/dev/urandom of=/dev/mapper/rklost$i bs=1M oflag=direct status=none 2>/dev/null
	done
	if lt_t24 --lost-list --row-map; then
		rk_fail "T24: --lost-list --row-map over members that hold data was not refused"
		sudo "$MDADM" --stop $MD >/dev/null 2>&1
	elif grep -q "members that hold no data" "$LT_DIR/create.log"; then
		rk_pass "T24: --lost-list --row-map over members that hold data is refused"
	else
		rk_fail "T24: --lost-list --row-map failed otherwise: $(tail -1 "$LT_DIR/create.log")"
	fi
	for i in $(seq 0 4); do
		sudo dd if=/dev/zero of=/dev/mapper/rklost$i bs=1M oflag=direct status=none 2>/dev/null
	done
	if sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=5 --spare-devices=1 --chunk="$LT_CHUNK" --bitmap=internal --run \
		--lost-list --row-map $(lt_devs $(lt_all)) >"$LT_DIR/create.log" 2>&1; then
		rk_fail "T24: --lost-list --row-map with a spare that holds data was not refused"
		sudo "$MDADM" --stop $MD >/dev/null 2>&1
	elif grep -q "members that hold no data (/dev/mapper/rklost5" "$LT_DIR/create.log"; then
		rk_pass "T24: --lost-list --row-map with a spare that holds data is refused"
	else
		rk_fail "T24: a spare that holds data: $(tail -1 "$LT_DIR/create.log")"
	fi
	if lt_t24 --lost-list --row-map --write-zeroes; then
		lt_mdname
		rk_wait_idle
		echo 600 | sudo tee /sys/block/$MDNAME/md/safe_mode_delay >/dev/null
		sudo rm -f "$LT_DIR/uw"
		lt_uw write 0
		sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/img/"
		if sudo "$MDADM" --examine /dev/mapper/rklost0 | grep -q 'State : active' && lt_start 3; then
			v=$(lt_uw read 0)
			c=$(lt_count)
			[ "$c" = 0 ] && [[ "$v" == *"wrong 0 eio 0" ]] && [[ "$v" != *"written 0 "* ]] &&
				rk_pass "T24: with --write-zeroes nothing is listed that was not in flight ($v)" ||
				rk_fail "T24: with --write-zeroes: count $c, $v"
			# a used disk back in member 3's place: a warning, and it is taken
			sudo "$MDADM" --zero-superblock /dev/mapper/rklost3 >/dev/null 2>&1
			sudo dd if=/dev/urandom of=/dev/mapper/rklost3 bs=1M oflag=direct status=none 2>/dev/null
			if sudo "$MDADM" $MD --add /dev/mapper/rklost3 >"$LT_DIR/add.log" 2>&1 &&
				grep -q "rklost3 holds data" "$LT_DIR/add.log"; then
				# the resync the start began may have to end first
				for i in $(seq 1 300); do
					[ "$(cat /sys/block/$MDNAME/md/degraded)" = 0 ] && break
					sleep .2
				done
				[ "$(cat /sys/block/$MDNAME/md/degraded)" = 0 ] &&
					rk_pass "T24: --add of a disk that holds data warns, and it is rebuilt" ||
					rk_fail "T24: --add of a disk that holds data: not rebuilt after 60 s ($(cat /sys/block/$MDNAME/md/sync_action))"
			else
				rk_fail "T24: --add of a disk that holds data: $(tail -1 "$LT_DIR/add.log")"
			fi
		else
			rk_fail "T24: with --write-zeroes: no dirty image, or it did not start"
		fi
	else
		rk_fail "T24: --write-zeroes: $(tail -1 "$LT_DIR/create.log")"
	fi
else
	rk_fail "T24: could not attach the members"
fi
lt_teardown

# ---- T8: no lost list ---------------------------------------------------
if lt_image 2 10; then
	if lt_start 3; then
		rk_fail "T8: without --lost-list the dirty degraded start was NOT refused"
	else
		rk_pass "T8: without --lost-list the dirty degraded start is refused"
	fi
	lt_teardown
else
	rk_fail "T8: could not create the image"
fi

# ---- T13: a member that failed before the crash is not restored from -----------
# Its copy is behind every write after its failure; a restore from it would
# undo them.  Re-added after the dirty degraded start, it restores nothing.
if LT_FAIL_EARLY=3 lt_image 2 10 --lost-list && lt_start 3; then
	read -r eio first <<< "$(lt_eio)"
	cnt=$(lt_count)
	sudo "$MDADM" $MD --re-add /dev/mapper/rklost3 >/dev/null 2>&1 ||
		sudo "$MDADM" $MD --add /dev/mapper/rklost3 >/dev/null 2>&1
	rk_wait_idle
	v=$(lt_oracle --allow-unreadable); rc=$?
	rest=$(sed -n 's/^restored //p' /sys/block/$MDNAME/md/rk_lost)
	if [ "$cnt" = 0 ]; then
		rk_skip_check "T13: the image listed nothing for the stale member (rerun with another LT_SEED)"
	elif [ "$rc" = 0 ] && [ "${rest:-0}" = 0 ]; then
		rk_pass "T13: a member that failed before the crash: nothing restored from it ($cnt listed; $v)"
	else
		rk_fail "T13: stale member: restored $rest, oracle: $v"
	fi
	lt_teardown
else
	rk_fail "T13: could not start the image with member 3 failed early"
	lt_teardown
fi

sudo rm -rf "$LT_DIR"
rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
			|| rk_fail "kernel WARN/BUG during the run"
rk_summary
