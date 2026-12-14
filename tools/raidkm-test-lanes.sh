#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# raidkm-test-lanes.sh — stripe lanes: neighbouring stripes share a lane
# (stripe_lanes_shift), and workers help the longest lane after their own.
#
# What this proves (6 ramdisks, 4+2, chunk 64 KiB, group_thread_cnt 8, so the
# workers take and release stripes through the lanes):
#   L1  rk_lane_stats reads: one "lanes 0:" line with a count per lane, 32
#       free list lengths, the active count
#   L2  16 KiB random writes (8 jobs x QD32, fio crc32c verify) at
#       stripe_lanes_shift 0, 2 (the default) and 10: each verifies, and a
#       check finds mismatch_cnt 0
#   L3  stripe_lanes_shift changed every 0.3 s during the writes (stripes
#       already on a lane keep it): verify clean, mismatch_cnt 0
#   L4  no lane left behind: sampled during the writes, in fewer than half
#       the samples does one lane hold over 4x the mean of the others, or a
#       hash free list run empty while the cache is less than half used
#       (workers that scanned from their own lane up left the last lane
#       almost without help; on a big host it drained its hashes' free
#       lists and their requests waited with the cache mostly free)
#   L5  fewer lanes than workers (stripe_lanes 3, 8 workers: workers share
#       lanes, worker 7's own lane is 7 % 3): the writes verify, mismatch_cnt 0
#   after all: no kernel splat
#
# Usage: bash <this>    (LN_SECS=10 per load)
set -u
[ "$(id -u)" = 0 ] || exec sudo -E bash "$0" "$@"

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

command -v fio >/dev/null || rk_skip "fio not installed"
fio --enghelp 2>/dev/null | grep -qw libaio || rk_skip "fio has no libaio engine"
SECS=${LN_SECS:-10}
P=/sys/module/raidkm/parameters

rk_load_modules || exit 1
[ -w $P/stripe_lanes_shift ] || rk_skip "module has no stripe_lanes_shift"
rk_setup_brd 6 || exit 1
disks=$(rk_pick_disks 6) || { rk_fail "not enough ramdisks"; rk_summary; exit 1; }
SYS=/sys/block/$MDNAME/md
SHIFT0=$(cat $P/stripe_lanes_shift)
LANES0=$(cat $P/stripe_lanes)
BG=
cleanup() {
	[ -n "$BG" ] && { kill "$BG" 2>/dev/null; wait "$BG" 2>/dev/null; }
	echo "$SHIFT0" > $P/stripe_lanes_shift
	echo "$LANES0" > $P/stripe_lanes
	rk_stop
}
trap cleanup EXIT

# load [fio options...]: 16 KiB random writes, 8 jobs x QD32, each job its own
# 64 MiB region (so verify can check them)
load() {
	fio --name=ln --filename="$MD" --rw=randwrite --bs=16k --direct=1 \
		--ioengine=libaio --iodepth=32 --numjobs=8 --size=64M \
		--offset_increment=64M "$@" \
		--output="$RK_TMP/lanes-fio.out" >/dev/null 2>&1
}
verified() {	# verified <case> <fio rc>
	local mm
	mm=$(rk_scrub)
	if [ "$2" = 0 ] && [ "$mm" = 0 ]; then
		rk_pass "$1: fio verify clean, check mismatch_cnt 0"
	else
		rk_fail "$1: fio rc $2 ($(grep -m1 -i 'verify\|err=' "$RK_TMP/lanes-fio.out")), mismatch_cnt $mm"
	fi
}

mkdir -p "$RK_TMP"
rk_dmesg_clear
# shellcheck disable=SC2086
rk_create 2 $disks || { rk_fail "create"; rk_summary; exit 1; }
echo 8 > $SYS/group_thread_cnt
[ -r $SYS/rk_lane_stats ] || rk_skip "module has no rk_lane_stats"

# ---- L1 --------------------------------------------------------------------------
st=$(cat $SYS/rk_lane_stats)
nl=$(echo "$st" | sed -n 's/^lanes 0://p' | wc -w)
nf=$(echo "$st" | sed -n 's/^free//p' | wc -w)
if [ "$nl" -ge 1 ] && [ "$nf" = 32 ] && echo "$st" | grep -q "^active [0-9]*$"; then
	rk_pass "L1: rk_lane_stats: $nl lanes, 32 free lists, active"
else
	rk_fail "L1: rk_lane_stats: $(echo "$st" | tr '\n' '|')"
fi

# ---- L2 --------------------------------------------------------------------------
for s in 0 2 10; do
	echo $s > $P/stripe_lanes_shift
	load --loops=2 --verify=crc32c --do_verify=1 --verify_fatal=1
	verified "L2 shift $s" $?
done

# ---- L3 --------------------------------------------------------------------------
( v=(0 2 10 1 3); i=0
  while :; do echo ${v[$((i++ % 5))]} > $P/stripe_lanes_shift; sleep 0.3; done ) &
BG=$!
load --loops=3 --verify=crc32c --do_verify=1 --verify_fatal=1
rc=$?
kill "$BG"; wait "$BG" 2>/dev/null; BG=
echo "$SHIFT0" > $P/stripe_lanes_shift
verified "L3 shift changed under the writes" $rc

# ---- L4 --------------------------------------------------------------------------
# a lane is behind when it holds more than 4x the mean of the others (and over
# 64 stripes); 4+2, 8 lanes, this load: up to 2.9x with the longest lane
# helped, 6-60x in every sample with the fixed scan order
scs=$(cat $SYS/stripe_cache_size)
load --runtime="$SECS" --time_based &
BG=$!
sleep 2
n=0; dry=0; behind=0; worst=0
while kill -0 "$BG" 2>/dev/null; do
	st=$(cat $SYS/rk_lane_stats)
	act=$(echo "$st" | sed -n 's/^active //p')
	fmin=$(echo "$st" | sed -n 's/^free//p' | tr ' ' '\n' | grep . | sort -n | head -1)
	lanes=$(echo "$st" | sed -n 's/^lanes 0://p')
	[ -n "${LN_DUMP:-}" ] && echo "$lanes" >> "$LN_DUMP"
	read -r lmax lag <<< "$(echo "$lanes" | awk '{
		m = 0; t = 0
		for (i = 1; i <= NF; i++) { t += $i; if ($i > m) m = $i }
		o = NF > 1 ? (t - m) / (NF - 1) : 0
		print m, (m > 64 && m > 4 * o) ? 1 : 0 }')"
	[ "${lmax:-0}" -gt "$worst" ] && worst=$lmax
	n=$((n + 1))
	behind=$((behind + ${lag:-0}))
	[ "${fmin:-1}" = 0 ] && [ "${act:-0}" -lt $((scs / 2)) ] && dry=$((dry + 1))
	sleep 0.5
done
wait "$BG"; BG=
rk_log "$n samples, longest lane $worst; one lane over 4x the others in $behind, a free list empty with the cache under half used in $dry"
if [ "$n" -ge 4 ] && [ $((behind * 2)) -lt "$n" ] && [ $((dry * 2)) -lt "$n" ]; then
	rk_pass "L4: no lane left behind ($behind of $n samples), no free list starved ($dry)"
else
	rk_fail "L4: one lane over 4x the others in $behind of $n samples, a free list starved in $dry"
fi

# ---- L5 --------------------------------------------------------------------------
# stripe_lanes is read when the worker groups are made: write it, then the
# worker count
echo 3 > $P/stripe_lanes
echo 4 > $SYS/group_thread_cnt; echo 8 > $SYS/group_thread_cnt
nl=$(sed -n 's/^lanes 0://p' $SYS/rk_lane_stats | wc -w)
load --loops=2 --verify=crc32c --do_verify=1 --verify_fatal=1
rc=$?
echo "$LANES0" > $P/stripe_lanes
if [ "$nl" = 3 ]; then
	verified "L5 3 lanes, 8 workers" $rc
else
	rk_fail "L5: stripe_lanes 3 gave $nl lanes"
fi

rk_dmesg_clean && rk_pass "no kernel splat" || rk_fail "kernel splat (see dmesg)"
rk_summary
