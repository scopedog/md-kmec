#!/bin/bash
#
# raidkm-test-stripe-persist.sh — the stripe unit (md/stripe_size) is kept
# across assembly, in each member's v1 superblock (new_level, tagged
# RAIDKM_SB_UNIT_TAG: md writes and reads that field only while a reshape
# runs), and taken again at the start -- or, when the start leaves something
# at 4 KiB (a dirty start's resync, the lost list's row checks, a read-only
# start's stash recovery), once that is done.
#
#   P1. rotating 4+2: created with no unit kept; 16384 written -> every
#       member's superblock keeps it, the layout word as created, --examine
#       and --detail show it; a restart comes back at 16384 as mdadm
#       returns; the data reads back.
#   P2. the last write is kept: 16384, 4096, 8192 -> 8192; 4096 -> 4096.
#   P3. a reshape is refused while a unit above 4 KiB is kept (md/chunk_size).
#   P4. a member that missed the write (failed and removed first): the
#       array still assembles with it given (md compares the layout word of
#       members, which the unit leaves alone), comes back at 16384, and the
#       member added back is rebuilt at 16384 and keeps it; check finds no
#       mismatch.
#   P5. a dirty start (writes in flight, every member cut at once): 4096
#       while the resync runs, "waits" in dmesg, --detail names the kept
#       unit, a reshape is refused naming it; 16384 by itself after the
#       resync; data intact, no mismatch.
#   P6. a dirty start, 4096 written while the saved unit waits: 4096 is the
#       one kept -- after the resync the array stays at 4096.
#   P7. the lost list: a dirty start, 4096 while the list checks rows, 16384
#       after the resync.
#   P8. stash-meta, a read-only start: 4096 while the stash's start
#       recovery waits for the first write; after --readwrite and a write,
#       16384.
#   P9. declustered (N=8, g=6, s=2): 16384 kept, the layout word as
#       created; a restart comes back at 16384, no mismatch; 4096 kept.
#   P11. with a bitmap: a member missing when 16384 was written (left out at
#       assembly, as mdadm does) is re-added -- its own superblock, without
#       the unit -- and once in sync keeps 16384 too; no mismatch.
#   P12. one member's superblock keeps another unit (none, or 4096) at the
#       same events (a member re-added, written before it was marked): the
#       members in sync outvote it, the array comes back at 16384, and the
#       member keeps 16384 after.
#   P13. read-only: a unit written is taken, kept once the array goes
#       read-write, and not if it is stopped read-only (dmesg says so).
#   P10. (RAIDKM_KO_OLD= a module without this) the old module starts a
#       16384 array at 4096 and keeps the unit through its own superblock
#       writes; back on this module, 16384 again.
#
# Members are dm-linear over brd, so a cut can switch them all to an error
# table at once.  The resync of a dirty start is held at 1 MB/s while the
# start is looked at (speed_limit_max), then let go.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

N=6				# rotating 4+2
DN=8; DG=6; DS=2		# declustered: (N - s) % g == 0
BIG=16384
PATMB=32			# written before each restart, read back after
PAT="$RK_TMP/sp-pat"
RAMS=()
DMS=()
SPEED0=$(cat /proc/sys/dev/raid/speed_limit_max)

sp_dm_teardown() {
	local i
	for i in $(seq 0 $((DN - 1))); do
		sudo dmsetup remove --retry "rksp$i" >/dev/null 2>&1
	done
	DMS=()
}
cleanup() {
	echo "$SPEED0" | sudo tee /proc/sys/dev/raid/speed_limit_max >/dev/null
	rk_stop
	sp_dm_teardown
	rk_unmask_md_udev
}
trap cleanup EXIT

mkdir -p "$RK_TMP"
rk_load_modules || exit 1
rk_setup_brd $DN || exit 1
read -r -a RAMS <<< "$(rk_pick_disks $DN)"
[ "${#RAMS[@]}" -ge $DN ] || { echo "ERROR: need $DN ram disks" >&2; exit 1; }
rk_mask_md_udev
rk_dmesg_clear

# sp_dm <n>: dm-linear members rksp0..n-1 over the ram disks, in DMS
sp_dm() {
	local i s
	rk_stop
	sp_dm_teardown
	for i in $(seq 0 $(($1 - 1))); do
		s=$(sudo blockdev --getsz "${RAMS[$i]}")
		echo "0 $s linear ${RAMS[$i]} 0" | sudo dmsetup create "rksp$i" || return 1
		DMS+=("/dev/mapper/rksp$i")
	done
	sudo udevadm settle 2>/dev/null
}

# sp_create <mdadm create args...>: over the dm members, initial resync done
sp_create() {
	local d
	rk_stop
	# a write while the array was down made a file of the node
	[ -e "$MD" ] && [ ! -b "$MD" ] && sudo rm -f "$MD"
	for d in "${DMS[@]}"; do
		sudo dd if=/dev/zero of="$d" bs=1M status=none 2>/dev/null
	done
	sudo "$MDADM" --create "$MD" --level=raidkm --parity-count=2 \
		--chunk="$CHUNK_KB" --raid-devices=${#DMS[@]} "$@" "${DMS[@]}" \
		--run --force >"$RK_TMP/create.out" 2>&1 ||
		{ cat "$RK_TMP/create.out" >&2; return 1; }
	rk_wait_idle
}

# asm [mdadm args...]: stop, then assemble the dm members (or those given
# after --, e.g. asm -- /dev/mapper/rksp0 ...)
asm() {
	local args=() devs=("${DMS[@]}")
	while [ $# -gt 0 ]; do
		[ "$1" = -- ] && { shift; devs=("$@"); break; }
		args+=("$1"); shift
	done
	rk_stop
	[ -e "$MD" ] && [ ! -b "$MD" ] && sudo rm -f "$MD"
	sudo "$MDADM" --assemble "$MD" "${args[@]}" "${devs[@]}" \
		>"$RK_TMP/asm.out" 2>&1
}

ss() { cat "/sys/block/$MDNAME/md/stripe_size" 2>/dev/null; }
setss() {
	echo "$1" | sudo tee "/sys/block/$MDNAME/md/stripe_size" >/dev/null 2>&1
	[ "$(ss)" = "$1" ]
}
wait_ss() {	# wait_ss <bytes> [seconds]: the array takes that unit
	local i
	for i in $(seq 1 $(( ${2:-60} * 4 ))); do
		[ "$(ss)" = "$1" ] && return 0
		sleep 0.25
	done
	return 1
}
# sb_word <dev> <byte>: a le32 of a member's v1.2 superblock (4 KiB in), read
# past the page cache (md writes superblocks under it)
sb_word() {
	sudo dd if="$1" bs=4096 skip=1 count=1 iflag=direct status=none |
	python3 -c 'import struct, sys
print(struct.unpack_from("<I", sys.stdin.buffer.read(), int(sys.argv[1]))[0])' "$2"
}
sb_layout() { sb_word "$1" 76; }
# the unit a member's superblock keeps (new_level, byte 100: "RKU" tag +
# log2(unit / 4 KiB)), or "none"
sb_unit() {
	local v
	v=$(sb_word "$1" 100)
	[ $((v & 0xffffff00)) = $((0x524b5500)) ] && echo $((4096 << (v & 0xff))) ||
		echo none
}
sb_units() {	# every member's, one line
	local d
	for d in "${DMS[@]}"; do printf '%s ' "$(sb_unit "$d")"; done
}
# sb_set_unit <dev> <new_level>: rewrite a stopped member's superblock with
# that new_level, its checksum recomputed (as md's calc_sb_1_csum), events
# and everything else as they are
sb_set_unit() {
	sudo dd if="$1" bs=4096 skip=1 count=1 iflag=direct status=none |
	python3 -c 'import struct, sys
b = bytearray(sys.stdin.buffer.read())
struct.pack_into("<I", b, 100, int(sys.argv[1], 0))
struct.pack_into("<I", b, 216, 0)
size = 256 + 2 * struct.unpack_from("<I", b, 220)[0]
s = i = 0
while size >= 4:
	s += struct.unpack_from("<I", b, i)[0]; i += 4; size -= 4
if size == 2:
	s += struct.unpack_from("<H", b, i)[0]
struct.pack_into("<I", b, 216, ((s & 0xffffffff) + (s >> 32)) & 0xffffffff)
sys.stdout.buffer.write(b)' "$2" >"$RK_TMP/sb.blk" &&
	sudo dd if="$RK_TMP/sb.blk" of="$1" bs=4096 seek=1 count=1 oflag=direct \
		conv=notrunc status=none
}
all_units() {	# all_units <unit>: every member keeps it
	[ "$(sb_units)" = "$(for d in "${DMS[@]}"; do printf '%s ' "$1"; done)" ]
}
examine_unit() {	# the "Stripe Unit" line of --examine, or nothing
	sudo "$MDADM" --examine "$1" 2>/dev/null | sed -n 's/^ *Stripe Unit : //p'
}
detail_unit() {
	sudo "$MDADM" --detail "$MD" 2>/dev/null | sed -n 's/^ *Stripe Unit : //p'
}
mark() { MK="stripe-persist $$ $1 $(date +%s%N)"; echo "$MK" | sudo tee /dev/kmsg >/dev/null; }
since() { sudo dmesg | sed -n "/$MK/,\$p"; }

pat_write() {
	[ -b "$MD" ] || { rk_fail "no array to write the pattern to"; return 1; }
	[ -f "$PAT" ] || dd if=/dev/urandom of="$PAT" bs=1M count=$PATMB status=none
	sudo dd if="$PAT" of="$MD" bs=1M oflag=direct conv=fsync status=none
}
pat_check() {	# pat_check <case>
	if sudo dd if="$MD" bs=1M count=$PATMB iflag=direct status=none |
	   cmp -s - "$PAT"; then
		rk_pass "$1: the data reads back"
	else
		rk_fail "$1: the data differs"
	fi
}
scrub0() {	# scrub0 <case>: a check finds no mismatch
	local mm
	rk_wait_idle
	echo check | sudo tee "/sys/block/$MDNAME/md/sync_action" >/dev/null
	sleep 1
	rk_wait_idle
	mm=$(cat "/sys/block/$MDNAME/md/mismatch_cnt")
	[ "$mm" = 0 ] && rk_pass "$1: check finds no mismatch" ||
		rk_fail "$1: mismatch_cnt $mm"
}
hold_sync() { echo 1000 | sudo tee /proc/sys/dev/raid/speed_limit_max >/dev/null; }
free_sync() { echo "$SPEED0" | sudo tee /proc/sys/dev/raid/speed_limit_max >/dev/null; }

# sp_cut: writes in flight past the pattern, then every member to an error
# table at once (suspended without a flush first), the array stopped and the
# members back as they were: every superblock says dirty
sp_cut() {
	local i s w pids=()
	echo 30 | sudo tee "/sys/block/$MDNAME/md/safe_mode_delay" >/dev/null
	sudo fio --name=cut --filename="$MD" --rw=randwrite --bs=16k \
		--offset=$(( (PATMB + 32) << 20 )) --size=256M --direct=1 \
		--ioengine=libaio --iodepth=16 --time_based --runtime=60 \
		>/dev/null 2>&1 &
	w=$!
	sleep 2
	for i in "${!DMS[@]}"; do
		sudo dmsetup suspend --noflush --nolockfs "rksp$i" &
		pids+=($!)
	done
	wait "${pids[@]}"
	for i in "${!DMS[@]}"; do
		s=$(sudo blockdev --getsz "${RAMS[$i]}")
		echo "0 $s error" | sudo dmsetup load "rksp$i"
	done
	for i in "${!DMS[@]}"; do
		sudo dmsetup resume --noudevsync "rksp$i"
	done
	sudo udevadm settle 2>/dev/null
	wait $w 2>/dev/null
	rk_stop
	for i in "${!DMS[@]}"; do
		s=$(sudo blockdev --getsz "${RAMS[$i]}")
		sudo dmsetup suspend "rksp$i"
		echo "0 $s linear ${RAMS[$i]} 0" | sudo dmsetup load "rksp$i"
		sudo dmsetup resume "rksp$i"
	done
	sudo udevadm settle 2>/dev/null
}

# rw_asm: after a cut, read-write at once (an auto-read-only start would
# hold the resync until the first write)
rw_asm() { asm "$@" && { sudo "$MDADM" --readwrite "$MD" >/dev/null 2>&1; true; }; }

# ---- P1: rotating 4+2, 16384 kept ------------------------------------------
sp_dm $N || { rk_fail "dm members"; rk_summary; exit 1; }
if ! sp_create --layout=rotating; then
	rk_fail "P1: create"; rk_summary; exit 1
fi
L0=$(sb_layout "${DMS[0]}")
[ "$(ss)" = 4096 ] && [ -z "$(examine_unit "${DMS[0]}")" ] && all_units none &&
	rk_pass "P1: created at 4096, no unit kept" ||
	rk_fail "P1: created at $(ss), examine '$(examine_unit "${DMS[0]}")', kept $(sb_units)"
pat_write
if setss $BIG; then
	all_units $BIG && rk_pass "P1: every member's superblock keeps $BIG" ||
		rk_fail "P1: kept: $(sb_units)"
	[ "$(sb_layout "${DMS[0]}")" = "$L0" ] &&
		rk_pass "P1: the layout word as created" ||
		rk_fail "P1: layout $(printf %#x "$(sb_layout "${DMS[0]}")"), created $(printf %#x "$L0")"
	[ "$(examine_unit "${DMS[0]}")" = "16 KiB (md/stripe_size, kept across assembly)" ] &&
		rk_pass "P1: --examine shows the unit" ||
		rk_fail "P1: --examine '$(examine_unit "${DMS[0]}")'"
	[ "$(detail_unit)" = 16K ] && rk_pass "P1: --detail shows 16K" ||
		rk_fail "P1: --detail '$(detail_unit)'"
else
	rk_fail "P1: stripe_size $BIG refused: $(sudo dmesg | grep stripe_size | tail -1)"
fi
mark P1
if asm; then
	# no wait: taken at the start, before mdadm returns
	[ "$(ss)" = $BIG ] && rk_pass "P1: a restart comes back at $BIG" ||
		rk_fail "P1: restarted at $(ss)"
	since | grep -q "stripe_size $BIG, [0-9]* stripe heads" &&
		rk_pass "P1: taken at the start (dmesg)" ||
		rk_fail "P1: no 'stripe_size $BIG' line after the start"
	pat_check P1
else
	rk_fail "P1: assemble: $(tail -1 "$RK_TMP/asm.out")"
fi

# ---- P2: the last write is kept --------------------------------------------
setss $BIG && setss 4096 && setss 8192 || rk_fail "P2: a write refused"
asm && [ "$(ss)" = 8192 ] && rk_pass "P2: 16384, 4096, 8192 written: back at 8192" ||
	rk_fail "P2: back at $(ss) ($(tail -1 "$RK_TMP/asm.out"))"
setss 4096 || rk_fail "P2: 4096 refused"
all_units 4096 && [ -z "$(examine_unit "${DMS[0]}")" ] &&
	rk_pass "P2: 4096 written: every member keeps 4096, --examine shows none" ||
	rk_fail "P2: kept $(sb_units), examine '$(examine_unit "${DMS[0]}")'"
asm && [ "$(ss)" = 4096 ] && rk_pass "P2: back at 4096" ||
	rk_fail "P2: back at $(ss)"

# ---- P3: no reshape while a unit above 4 KiB is kept -----------------------
setss $BIG || rk_fail "P3: $BIG refused"
mark P3
ch=$(cat "/sys/block/$MDNAME/md/chunk_size")
if echo $((ch * 2)) | sudo tee "/sys/block/$MDNAME/md/chunk_size" >/dev/null 2>&1; then
	rk_fail "P3: a chunk change (reshape) taken at $(ss)"
else
	since | grep -q "reshape needs stripe_size 4096" &&
		rk_pass "P3: a reshape is refused at $BIG" ||
		rk_fail "P3: refused, but not for the unit: $(since | tail -2 | tr '\n' ' ')"
fi
[ "$(cat "/sys/block/$MDNAME/md/chunk_size")" = "$ch" ] ||
	rk_fail "P3: chunk_size $(cat "/sys/block/$MDNAME/md/chunk_size") after the refusal"

# ---- P4: a member that missed the write ------------------------------------
setss 4096 || rk_fail "P4: 4096 refused"
pat_write
stale=${DMS[$((N - 1))]}
sudo "$MDADM" "$MD" --fail "$stale" >/dev/null 2>&1
sudo "$MDADM" "$MD" --remove "$stale" >/dev/null 2>&1
setss $BIG || rk_fail "P4: $BIG refused, degraded"
[ "$(sb_unit "$stale")" = 4096 ] && [ "$(sb_unit "${DMS[0]}")" = $BIG ] ||
	rk_fail "P4: the setup: kept $(sb_units)"
if asm; then
	rk_pass "P4: assembled with the member that missed the write given"
	[ "$(ss)" = $BIG ] && rk_pass "P4: degraded, back at $BIG" ||
		rk_fail "P4: back at $(ss)"
	pat_check P4
	sudo "$MDADM" "$MD" --add "$stale" >/dev/null 2>&1
	sleep 1
	rk_wait_idle
	[ "$(ss)" = $BIG ] && rk_pass "P4: rebuilt at $BIG" || rk_fail "P4: at $(ss) after the rebuild"
	all_units $BIG && rk_pass "P4: the member added back keeps $BIG too" ||
		rk_fail "P4: kept $(sb_units)"
	scrub0 P4
	pat_check P4
else
	rk_fail "P4: assemble with the member that missed the write: $(tr '\n' ' ' < "$RK_TMP/asm.out")"
fi

# ---- P5: a dirty start: the resync first, at 4 KiB ---------------------------
asm >/dev/null 2>&1 || true
[ -b "$MD" ] && [ "$(ss)" = $BIG ] || { setss $BIG || rk_fail "P5: $BIG refused"; }
pat_write
sp_cut
hold_sync
mark P5
if rw_asm; then
	[ "$(ss)" = 4096 ] && rk_pass "P5: a dirty start runs at 4096" ||
		rk_fail "P5: a dirty start at $(ss)"
	grep -q resync /proc/mdstat || rk_fail "P5: no resync after the cut"
	sleep 1.5
	since | grep -q "saved stripe_size $BIG waits" &&
		rk_pass "P5: the saved unit waits (dmesg)" ||
		rk_fail "P5: no 'waits' line: $(since | grep stripe_size | tail -2 | tr '\n' ' ')"
	case "$(detail_unit)" in
	"4K (16K kept"*) rk_pass "P5: --detail: $(detail_unit)" ;;
	*) rk_fail "P5: --detail '$(detail_unit)'" ;;
	esac
	ch=$(cat "/sys/block/$MDNAME/md/chunk_size")
	echo $((ch * 2)) | sudo tee "/sys/block/$MDNAME/md/chunk_size" >/dev/null 2>&1 &&
		rk_fail "P5: a reshape taken with $BIG kept"
	since | grep -q "reshape needs stripe_size 4096 ($BIG is kept" &&
		rk_pass "P5: a reshape is refused, naming the kept unit" ||
		rk_fail "P5: reshape refusal: $(since | grep reshape | tail -1)"
	[ "$(ss)" = 4096 ] || rk_fail "P5: taken while the resync ran ($(ss))"
	free_sync
	rk_wait_idle
	wait_ss $BIG 30 && rk_pass "P5: $BIG by itself after the resync" ||
		rk_fail "P5: at $(ss) after the resync"
	pat_check P5
	scrub0 P5
else
	free_sync
	rk_fail "P5: assemble after the cut: $(tail -2 "$RK_TMP/asm.out" | tr '\n' ' ')"
fi

# ---- P6: 4096 written while the saved unit waits ----------------------------
sp_cut
hold_sync
if rw_asm; then
	[ "$(ss)" = 4096 ] || rk_fail "P6: a dirty start at $(ss)"
	setss 4096 || rk_fail "P6: 4096 refused"
	all_units 4096 && rk_pass "P6: 4096 written during the resync is kept" ||
		rk_fail "P6: kept $(sb_units)"
	free_sync
	rk_wait_idle
	sleep 3
	[ "$(ss)" = 4096 ] && rk_pass "P6: stays at 4096 after the resync" ||
		rk_fail "P6: at $(ss) after the resync"
	scrub0 P6
else
	free_sync
	rk_fail "P6: assemble after the cut: $(tail -1 "$RK_TMP/asm.out")"
fi

# ---- P7: the lost list: 4096 while it checks rows ----------------------------
if sp_create --layout=rotating --lost-list; then
	setss $BIG || rk_fail "P7: $BIG refused with the lost list"
	pat_write
	sp_cut
	hold_sync
	mark P7
	if rw_asm; then
		[ "$(ss)" = 4096 ] && rk_pass "P7: a dirty start with the lost list runs at 4096" ||
			rk_fail "P7: at $(ss)"
		free_sync
		rk_wait_idle
		wait_ss $BIG 30 && rk_pass "P7: $BIG by itself after the resync" ||
			rk_fail "P7: at $(ss) after the resync: $(since | grep stripe_size | tail -2 | tr '\n' ' ')"
		pat_check P7
		scrub0 P7
	else
		free_sync
		rk_fail "P7: assemble after the cut: $(tail -1 "$RK_TMP/asm.out")"
	fi
else
	rk_fail "P7: create --lost-list"
fi

# ---- P8: stash-meta, a read-only start -------------------------------------
if sp_create --layout=rotating --lost-list=stash-meta; then
	setss $BIG || rk_fail "P8: $BIG refused with stash-meta"
	pat_write
	mark P8
	if asm --readonly; then
		[ "$(ss)" = 4096 ] && rk_pass "P8: a read-only start runs at 4096" ||
			rk_fail "P8: a read-only start at $(ss)"
		sleep 1.5
		since | grep -q "saved stripe_size $BIG waits: not with the stash before its start recovery" &&
			rk_pass "P8: waits for the stash's start recovery (dmesg)" ||
			rk_fail "P8: $(since | grep stripe_size | tail -2 | tr '\n' ' ')"
		pat_check P8
		sudo "$MDADM" --readwrite "$MD" >/dev/null 2>&1
		sudo dd if=/dev/urandom of="$MD" bs=4k count=1 seek=$(( (PATMB + 1) * 256 )) \
			oflag=direct status=none
		wait_ss $BIG 30 && rk_pass "P8: $BIG after the first write" ||
			rk_fail "P8: at $(ss) after the first write"
		pat_check P8
		scrub0 P8
	else
		rk_fail "P8: assemble --readonly: $(tail -1 "$RK_TMP/asm.out")"
	fi
else
	rk_fail "P8: create --lost-list=stash-meta"
fi

# ---- P9: declustered: kept in the rkdcl block -------------------------------
sp_dm $DN || rk_fail "P9: dm members"
if sp_create --layout=declustered --group-width=$DG --spare-columns=$DS; then
	L0=$(sb_layout "${DMS[0]}")
	pat_write
	if setss $BIG; then
		all_units $BIG && rk_pass "P9: every member keeps $BIG" ||
			rk_fail "P9: kept $(sb_units)"
		[ "$(sb_layout "${DMS[0]}")" = "$L0" ] &&
			rk_pass "P9: the layout word as created" ||
			rk_fail "P9: layout $(printf %#x "$(sb_layout "${DMS[0]}")"), created $(printf %#x "$L0")"
		[ "$(examine_unit "${DMS[0]}")" = "16 KiB (md/stripe_size, kept across assembly)" ] &&
			rk_pass "P9: --examine shows the unit" ||
			rk_fail "P9: --examine '$(examine_unit "${DMS[0]}")'"
	else
		rk_fail "P9: $BIG refused: $(sudo dmesg | grep stripe_size | tail -1)"
	fi
	if asm; then
		[ "$(ss)" = $BIG ] && rk_pass "P9: a restart comes back at $BIG" ||
			rk_fail "P9: restarted at $(ss)"
		pat_check P9
		scrub0 P9
		setss 4096 || rk_fail "P9: 4096 refused"
		asm && [ "$(ss)" = 4096 ] && [ -z "$(examine_unit "${DMS[0]}")" ] &&
			rk_pass "P9: 4096 kept" || rk_fail "P9: back at $(ss) after 4096"
	else
		rk_fail "P9: assemble: $(tail -1 "$RK_TMP/asm.out")"
	fi
else
	rk_fail "P9: create declustered N=$DN g=$DG s=$DS: $(tail -1 "$RK_TMP/create.out")"
fi

# ---- P11: the member that missed the write re-added (bitmap) ---------------
sp_dm $N || rk_fail "P11: dm members"
if sp_create --layout=rotating --bitmap=internal; then
	pat_write
	stale=${DMS[$((N - 1))]}
	if asm --run -- "${DMS[@]:0:$((N - 1))}"; then
		setss $BIG || rk_fail "P11: $BIG refused, degraded"
		sudo dd if=/dev/urandom of="$MD" bs=64k count=64 \
			seek=$(( (PATMB + 1) * 16 )) oflag=direct status=none
		[ "$(sb_unit "$stale")" = none ] && [ "$(sb_unit "${DMS[0]}")" = $BIG ] ||
			rk_fail "P11: the setup: kept $(sb_units)"
		if asm; then
			[ "$(ss)" = $BIG ] && rk_pass "P11: back at $BIG with the member that missed it" ||
				rk_fail "P11: back at $(ss)"
			sudo "$MDADM" "$MD" --re-add "$stale" >"$RK_TMP/readd.out" 2>&1 ||
				rk_fail "P11: --re-add: $(tr '\n' ' ' < "$RK_TMP/readd.out")"
			sleep 1
			rk_wait_idle
			grep -A1 "^$MDNAME " /proc/mdstat | grep -q "\[$N/$N\]" &&
				rk_pass "P11: re-added ($(grep -A1 "^$MDNAME " /proc/mdstat | grep -o '\[[0-9]*/[0-9]*\]'))" ||
				rk_fail "P11: $(grep -A1 "^$MDNAME " /proc/mdstat | tr '\n' ' '); $(tr '\n' ' ' < "$RK_TMP/asm.out")"
			all_units $BIG && rk_pass "P11: every member keeps $BIG" ||
				rk_fail "P11: kept $(sb_units)"
			pat_check P11
			scrub0 P11
		else
			rk_fail "P11: assemble: $(tr '\n' ' ' < "$RK_TMP/asm.out")"
		fi
	else
		rk_fail "P11: degraded assemble: $(tr '\n' ' ' < "$RK_TMP/asm.out")"
	fi
else
	rk_fail "P11: create --bitmap=internal: $(tail -1 "$RK_TMP/create.out")"
fi

# ---- P12: a member keeping another unit at the same events is outvoted -----
sp_dm $N || rk_fail "P12: dm members"
if sp_create --layout=rotating; then
	setss $BIG || rk_fail "P12: $BIG refused"
	pat_write
	for v in "0:0" "$((N - 1)):0x524b5500"; do
		i=${v%%:*}; nl=${v#*:}
		rk_stop
		sb_set_unit "${DMS[$i]}" "$nl"
		[ "$(sb_unit "${DMS[$i]}")" = "$( [ "$nl" = 0 ] && echo none || echo 4096)" ] ||
			rk_fail "P12: member $i not rewritten: $(sb_units)"
		if asm; then
			[ "$(ss)" = $BIG ] &&
				rk_pass "P12: member $i keeping $([ "$nl" = 0 ] && echo none || echo 4096): back at $BIG" ||
				rk_fail "P12: member $i keeping $nl: back at $(ss)"
			rk_stop
			all_units $BIG && rk_pass "P12: member $i keeps $BIG again" ||
				rk_fail "P12: kept $(sb_units)"
		else
			rk_fail "P12: assemble: $(tr '\n' ' ' < "$RK_TMP/asm.out")"
		fi
	done
	asm || rk_fail "P12: assemble"
	pat_check P12
else
	rk_fail "P12: create"
fi

# ---- P13: read-only: kept once the array goes read-write --------------------
if [ -b "$MD" ] && [ "$(ss)" = $BIG ]; then
	mark P13
	if asm --readonly && [ "$(ss)" = $BIG ]; then
		setss 8192 || rk_fail "P13: 8192 refused, read-only"
		since | grep -q "stripe_size 8192: read-only array, kept once it goes read-write" &&
			rk_pass "P13: read-only: 8192 taken, dmesg says when it is kept" ||
			rk_fail "P13: no read-only notice: $(since | grep stripe_size | tail -2 | tr '\n' ' ')"
		asm && [ "$(ss)" = $BIG ] && all_units $BIG &&
			rk_pass "P13: stopped read-only: not kept, back at $BIG" ||
			rk_fail "P13: stopped read-only: back at $(ss), kept $(sb_units)"
		asm --readonly && setss 8192 && sudo "$MDADM" --readwrite "$MD" >/dev/null 2>&1
		sleep 1
		asm && [ "$(ss)" = 8192 ] && all_units 8192 &&
			rk_pass "P13: read-write after it: kept, back at 8192" ||
			rk_fail "P13: read-write after it: back at $(ss), kept $(sb_units)"
		pat_check P13
	else
		rk_fail "P13: assemble --readonly: at $(ss), $(tr '\n' ' ' < "$RK_TMP/asm.out")"
	fi
else
	rk_fail "P13: no array at $BIG from P12"
fi

# ---- P10: an older module starts at 4096 and keeps the unit -----------------
sp_swap() {	# sp_swap <raidkm.ko>
	rk_stop
	sudo rmmod raidkm && sudo insmod "$1"
}
if [ -n "${RAIDKM_KO_OLD:-}" ] && [ -f "$RAIDKM_KO_OLD" ]; then
	sp_dm $N || rk_fail "P10: dm members"
	if sp_create --layout=rotating; then
		setss $BIG || rk_fail "P10: $BIG refused"
		pat_write
		ev0=$(sb_word "${DMS[0]}" 200)
		if sp_swap "$RAIDKM_KO_OLD" && asm; then
			[ "$(ss)" = 4096 ] && rk_pass "P10: the old module starts at 4096" ||
				rk_fail "P10: the old module started at $(ss)"
			pat_check P10
			sudo dd if=/dev/urandom of="$MD" bs=4k count=16 \
				seek=$(( (PATMB + 1) * 256 )) oflag=direct status=none
			rk_stop
			[ "$(sb_word "${DMS[0]}" 200)" -gt "$ev0" ] && all_units $BIG &&
				rk_pass "P10: its superblock writes keep $BIG" ||
				rk_fail "P10: events $ev0 -> $(sb_word "${DMS[0]}" 200), kept $(sb_units)"
		else
			rk_fail "P10: the old module: $(tr '\n' ' ' < "$RK_TMP/asm.out")"
		fi
		sp_swap "$RAIDKM_KO" || rk_fail "P10: reload $RAIDKM_KO"
		if asm; then
			[ "$(ss)" = $BIG ] && rk_pass "P10: back on this module at $BIG" ||
				rk_fail "P10: back at $(ss)"
			pat_check P10
		else
			rk_fail "P10: assemble: $(tail -1 "$RK_TMP/asm.out")"
		fi
	else
		rk_fail "P10: create"
	fi
else
	echo "  SKIP: P10 (set RAIDKM_KO_OLD= to a module without the kept unit)"
fi

rk_stop
rk_dmesg_clean && rk_pass "no kernel warning" || rk_fail "kernel warnings: $(sudo dmesg | grep -iE 'WARN|BUG|call trace' | head -3 | tr '\n' ' ')"
rk_summary
