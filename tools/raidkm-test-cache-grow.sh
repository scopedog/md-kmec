#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# raidkm-test-cache-grow.sh — the auto-sized stripe cache grows while requests
# wait for a stripe head, up to its memory budget, and gives the growth back.
#
# A full stripe cache serialises every request on wait_for_stripe, and every
# release wakes all the waiters onto the hash locks: with io_uring (one io-wq
# worker per request in flight) 64 KiB random writes on a 4+2 array with a
# 4096-stripe cache ran at 9.8k IOPS on 35 cores against 26.7k on 11 with
# 16384 stripes.  Stock md grows the cache one stripe head per raid5d pass, and
# only after raid5d's loop ends, which it does not do under steady load.
# raidkm grows an auto-sized cache (default_stripe_cache_size=-1) in batches
# while requests wait, up to rk_grow_max (sysfs rk_stripe_cache_max shows
# "<allocated> <limit>").
#
#   G1  a new array: stripe_cache_size <= allocated < limit (the first writes
#       may already have grown it by a batch)
#   G2  64 KiB random writes, 8 jobs x QD64 (16 stripe heads each, ~8,000 in
#       all), grow the cache past its start and not past the limit (md's own
#       one-at-a-time growth stops there too); the peak sampled during the load
#   G3  the data written while the cache grows verifies (fio crc32c), and a
#       check finds no mismatch
#   G4  after a load that grew it, once the cache is idle, the shrinker gives
#       the growth back down to stripe_cache_size.  raid5 registers it with
#       seeks = 8 x raid_disks, so one drop_caches=2 frees only part of the
#       excess (4+2: ~9,400 -> 6,700 -> 5,400 ...; the floor after ~13)
#   G5  stripe_cache_size written by hand: the limit reads 0 and the same load
#       does not grow the cache past what stock's one-at-a-time path adds
#   G6  stopping the array right after a load that grew the cache: no splat
#   G7  a stripe_cache_size write that is refused (16: too small) changes
#       nothing: the growth limit stays
#   G8  a check through the stripe cache (rk_row_sync=0) and no other I/O:
#       neither its window nor its wait for a head (R5_GAS_NOGROW) grows the
#       cache, in batches or one at a time (a few heads of slack)
#   G9  the same check while 8 x QD64 writers wait for heads of a small cache
#       (256): a check that waits beside them must not spin on its hash lock
#       (it did when it left R5_INACTIVE_BLOCKED set on waking); the check
#       ends, fio verifies, no lockup or splat
#
# Skipped (exit 77) without fio or its libaio engine, or on a module without
# rk_stripe_cache_max.
#
# Usage: bash <this>    (CG_SECS=10 per load)
set -u
[ "$(id -u)" = 0 ] || exec sudo -E bash "$0" "$@"

CHUNK_KB=${CHUNK_KB:-128}
. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

command -v fio >/dev/null || rk_skip "fio not installed"
fio --enghelp 2>/dev/null | grep -qw libaio || rk_skip "fio has no libaio engine"
SECS=${CG_SECS:-10}
RAIDKM_GROW_BATCH=64	# RAIDKM_STRIPE_CACHE_GROW

rk_load_modules || exit 1
rk_setup_brd 6 || exit 1
disks=$(rk_pick_disks 6) || { rk_fail "not enough ramdisks"; rk_summary; exit 1; }
SYS=/sys/block/$MDNAME/md
trap 'rk_stop' EXIT

cmax() { cat "$SYS/rk_stripe_cache_max" 2>/dev/null; }	# "<allocated> <limit>"
# load [fio options...]: 64 KiB random writes, 8 jobs x QD64, each job its own
# 64 MiB region (so verify can check them); prints the peak allocated
load() {
	local peak=0 a rc f=$RK_TMP/cache-grow-peak
	( while :; do read -r a _ <<< "$(cmax)"; echo "$a"; sleep 0.2; done ) > "$f" &
	local sampler=$!
	fio --name=cg --filename="$MD" --rw=randwrite --bs=64k --direct=1 \
		--ioengine=libaio --iodepth=64 --numjobs=8 --size=64M \
		--offset_increment=64M "$@" \
		--output="$RK_TMP/cache-grow-fio.out" >/dev/null 2>&1
	rc=$?
	kill "$sampler" 2>/dev/null; wait "$sampler" 2>/dev/null
	peak=$(sort -n "$f" | tail -1)
	echo "${peak:-0}"
	return $rc
}

mkdir -p "$RK_TMP"
rk_dmesg_clear
# shellcheck disable=SC2086
rk_create 2 $disks || { rk_fail "create"; rk_summary; exit 1; }
[ -r "$SYS/rk_stripe_cache_max" ] || rk_skip "module has no rk_stripe_cache_max"

# ---- G1 --------------------------------------------------------------------------
scs=$(cat "$SYS/stripe_cache_size")
read -r alloc0 limit <<< "$(cmax)"
rk_log "stripe_cache_size $scs, allocated $alloc0, limit $limit"
if [ "$alloc0" -ge "$scs" ] && [ "$limit" -gt "$alloc0" ]; then
	rk_pass "G1: stripe_cache_size $scs <= allocated $alloc0 < limit $limit"
else
	rk_fail "G1: allocated $alloc0, stripe_cache_size $scs, limit $limit"
fi

# ---- G2 / G3 -------------------------------------------------------------------
alloc1=$(load --loops=4 --verify=crc32c --do_verify=1 --verify_fatal=1)
vrc=$?
rk_log "during the load: allocated up to $alloc1"
if [ "$alloc1" -gt "$alloc0" ] && [ "$alloc1" -le "$limit" ]; then
	rk_pass "G2: the cache grew under load ($alloc0 -> $alloc1, limit $limit)"
else
	rk_fail "G2: allocated $alloc0 -> $alloc1, limit $limit"
fi
mm=$(rk_scrub)
if [ "$vrc" = 0 ] && [ "$mm" = 0 ]; then
	rk_pass "G3: fio verify clean, check mismatch_cnt 0"
else
	rk_fail "G3: fio rc $vrc ($(grep -m1 -i 'verify\|err=' "$RK_TMP/cache-grow-fio.out")), mismatch_cnt $mm"
fi

# ---- G4 --------------------------------------------------------------------------
load --runtime="$SECS" --time_based > /dev/null
read -r a _ <<< "$(cmax)"
# the shrinker drops idle stripe heads only, and frees a share of the excess
# per call (high seeks): let the last writes finish, and ask until the floor
for _ in $(seq 50); do
	[ "$(cat "$SYS/stripe_cache_active")" = 0 ] && break; sleep 0.2
done
for _ in $(seq 40); do
	sync; echo 2 > /proc/sys/vm/drop_caches
	read -r alloc2 _ <<< "$(cmax)"
	[ "$alloc2" = "$scs" ] && break
done
if [ "$a" -gt "$scs" ] && [ "$alloc2" = "$scs" ]; then
	rk_pass "G4: drop_caches gave the growth back ($a -> $alloc2)"
else
	rk_fail "G4: allocated $a after a load, $alloc2 after 40 x drop_caches (floor $scs)"
fi

# ---- G5 --------------------------------------------------------------------------
echo 1024 > "$SYS/stripe_cache_size"
read -r a l <<< "$(cmax)"
a2=$(load --runtime="$SECS" --time_based)
read -r _ l2 <<< "$(cmax)"
rk_log "by hand 1024: allocated $a -> $a2, limit $l / $l2"
if [ "$l" = 0 ] && [ "$l2" = 0 ] && [ "$a2" -le 2048 ]; then
	rk_pass "G5: a size set by hand turns growth off ($a -> $a2)"
else
	rk_fail "G5: limit $l/$l2, allocated $a -> $a2 (more than stock's one at a time)"
fi

# ---- G6 --------------------------------------------------------------------------
# shellcheck disable=SC2086
rk_create 2 $disks || { rk_fail "G6: create"; rk_summary; exit 1; }
a=$(load --runtime="$SECS" --time_based)
rk_stop
if rk_dmesg_clean; then
	rk_pass "G6: stopped right after growing to $a, no splat"
else
	rk_fail "G6: splat in dmesg: $(sudo dmesg | grep -m1 -iE 'WARN|BUG|call trace')"
fi

# ---- G7 / G8 -------------------------------------------------------------------
# shellcheck disable=SC2086
rk_create 2 $disks || { rk_fail "G7: create"; rk_summary; exit 1; }
read -r a l <<< "$(cmax)"
echo 16 > "$SYS/stripe_cache_size" 2>/dev/null && rk_log "16 was accepted"
read -r a2 l2 <<< "$(cmax)"
if [ "$l2" = "$l" ] && [ "$l" -gt 0 ] && [ "$(cat "$SYS/stripe_cache_size")" = "$scs" ]; then
	rk_pass "G7: a refused size changes nothing (limit $l)"
else
	rk_fail "G7: after a refused write: limit $l -> $l2, stripe_cache_size $(cat "$SYS/stripe_cache_size")"
fi

if [ -w "$SYS/rk_row_sync" ]; then
	echo 0 > "$SYS/rk_row_sync"
	read -r a _ <<< "$(cmax)"
	f=$RK_TMP/cache-grow-sync
	( while :; do read -r x _ <<< "$(cmax)"; echo "$x"; sleep 0.2; done ) > "$f" &
	sampler=$!
	echo check > "$SYS/sync_action"
	sleep 1; rk_wait_idle
	kill "$sampler" 2>/dev/null; wait "$sampler" 2>/dev/null
	peak=$(sort -n "$f" | tail -1)
	rk_log "check through the stripe cache: allocated $a, up to $peak"
	if [ "${peak:-0}" -le $((a + 4)) ]; then
		rk_pass "G8: a check does not grow the cache ($a -> $peak)"
	else
		rk_fail "G8: a check grew the cache $a -> $peak"
	fi
else
	rk_log "G8: no rk_row_sync on this module"
fi

# ---- G9 --------------------------------------------------------------------------
if [ -w "$SYS/rk_row_sync" ]; then
	echo 0 > "$SYS/rk_row_sync"
	echo 256 > "$SYS/stripe_cache_size"
	rk_dmesg_clear
	echo check > "$SYS/sync_action"
	load --runtime="$SECS" --time_based --verify=crc32c --do_verify=1 \
		--verify_fatal=1 > /dev/null
	vrc=$?
	act=$(cat "$SYS/sync_action")
	for _ in $(seq 600); do
		act=$(cat "$SYS/sync_action"); [ "$act" = idle ] && break; sleep 0.5
	done
	if [ "$vrc" = 0 ] && [ "$act" = idle ] && rk_dmesg_clean; then
		rk_pass "G9: a check beside writers waiting for heads ends, fio verify clean"
	else
		rk_fail "G9: fio rc $vrc, sync_action $act, dmesg: $(dmesg | grep -m1 -iE 'lockup|stall|WARN|BUG|call trace')"
	fi
else
	rk_log "G9: no rk_row_sync on this module"
fi

rk_summary
