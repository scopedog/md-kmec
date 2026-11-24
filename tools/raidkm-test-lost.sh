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
#   T7. m=3, one and two members missing: start, 0 wrong blocks.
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
	for nmiss in 1 2; do
		if [ "$nmiss" = 1 ]; then
			lt_pick 4 0 1 2 3 5 6 7 8 9
		else
			lt_pick "4 8" "0 5" "1 6" "2 7" "3 9"
		fi
		if [ $? != 0 ]; then
			rk_fail "T7: m=3 with $nmiss member(s) missing did not start"
			lt_teardown
			continue
		fi
		if v=$(lt_oracle --allow-unreadable); then
			rk_pass "T7: m=3 without [$LT_MISS]: oracle: no block wrong ($v; list $(lt_count))"
		else
			rk_fail "T7: m=3 without [$LT_MISS]: oracle: $v"
		fi
		[ "$LT_EIO" = "$(lt_count)" ] &&
			rk_pass "T7: m=3 without [$LT_MISS]: read errors == list count ($LT_EIO)" ||
			rk_fail "T7: m=3 without [$LT_MISS]: $LT_EIO read errors, $(lt_count) on the list"
		lt_teardown
	done
else
	rk_fail "T7: could not create the m=3 image"
fi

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
