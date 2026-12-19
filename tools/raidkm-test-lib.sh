#!/bin/bash
# raidkm-test-lib.sh — shared helpers for the raidkm (md level 71) test scripts.
#
# Source this from a test script; it is not meant to be run directly:
#   . "$(dirname "$0")/raidkm-test-lib.sh"
#
# Configuration (all overridable via the environment):
#   MD          md device to use                  (default /dev/md70)
#   MDADM       path to the raidkm-aware mdadm     (auto: fork, else PATH)
#   RAIDKM_KO   raidkm.ko path                     (default <tree>/km/raidkm.ko;
#               absent -> modprobe raidkm, for packaged installs)
#   ISAL_KO     isal_lib.ko path                   (default <tree>/isa-l/isal_lib.ko)
#   RK_RELOAD   1 = rmmod+insmod raidkm each run   (default 0: load only if absent)
#   BRD_NR      ramdisks to create if none present (default 12)
#   BRD_SIZE_KB ramdisk size in KiB                (default 262144 = 256 MiB)
#   CHUNK_KB    array chunk size in KiB            (default 64)
#   RK_TMP      scratch dir for data checksums     (default /tmp/raidkm-test)
#   RK_DD       the dd to run                      (default gnudd if dd is uutils, else dd)
#
# Tests need root (sudo) for modprobe/insmod, mdadm, sysfs and drop_caches.

# pwd -P: run via the mdraid-super `tools -> md-kmec/tools` symlink, a logical
# path would make <tree> the umbrella root, where km/raidkm.ko does not exist.
RK_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
RK_TREE="$(cd "$RK_LIB_DIR/.." && pwd -P)"       # md-kmec checkout root

MD="${MD:-/dev/md70}"
MDNAME="$(basename "$MD")"
MDADM="${MDADM:-}"                               # resolved by rk_resolve_mdadm
RK_SRC_MD5="${RK_SRC_MD5:-}"
RAIDKM_KO="${RAIDKM_KO:-$RK_TREE/km/raidkm.ko}"
ISAL_KO="${ISAL_KO:-$RK_TREE/isa-l/isal_lib.ko}"
RK_RELOAD="${RK_RELOAD:-0}"
BRD_NR="${BRD_NR:-12}"
BRD_SIZE_KB="${BRD_SIZE_KB:-262144}"
CHUNK_KB="${CHUNK_KB:-64}"
RK_TMP="${RK_TMP:-/tmp/raidkm-test}"

# dd.  Ubuntu 26.04's default dd is uutils coreutils, and its O_DIRECT reads
# fail on md with "IO error: Invalid input" (unaligned buffer, uutils #12085),
# so every iflag=direct readback comes back empty: a compare against the
# written data fails, and a compare of two readbacks passes (empty == empty).
# GNU dd is installed beside it as gnudd.  RK_DD is the dd the tests run:
# gnudd when dd is uutils, else dd.  The dd() and sudo() wrappers send every
# `dd` and `sudo dd` in the sourcing script to it (sudo itself would look dd
# up in its secure_path, so RK_DD is resolved to a full path); rk_check_dd
# refuses a uutils or broken RK_DD, from rk_load_modules and from the first
# rk_write / rk_readback / rk_md5.  The detection runs the dd binary, never a
# dd() function a script defined before sourcing this.
rk_dd_is_uutils() { command "$1" --version 2>/dev/null | head -1 | grep -qi uutils; }
if [ -z "${RK_DD:-}" ]; then
	RK_DD=dd
	rk_dd_is_uutils dd && type -P gnudd >/dev/null 2>&1 && RK_DD=gnudd
fi
RK_DD=$(type -P "$RK_DD" 2>/dev/null || echo "$RK_DD")
if [ "$RK_DD" != "$(type -P dd 2>/dev/null)" ]; then
	dd() { command "$RK_DD" "$@"; }
	sudo() {
		if [ "${1:-}" = dd ]; then shift; command sudo "$RK_DD" "$@"
		else command sudo "$@"; fi
	}
fi
RK_DD_OK=
rk_check_dd() {
	[ -n "$RK_DD_OK" ] && return "$RK_DD_OK"
	if ! command "$RK_DD" --version >/dev/null 2>&1; then
		echo "ERROR: dd '$RK_DD' does not run: set RK_DD=<GNU dd>." >&2
		RK_DD_OK=1; return 1
	fi
	if rk_dd_is_uutils "$RK_DD" && [ "${RK_ALLOW_UUTILS_DD:-0}" != 1 ]; then
		echo "ERROR: $RK_DD is uutils ($("$RK_DD" --version 2>/dev/null | head -1)): its O_DIRECT" \
		     "reads fail on md, so readbacks would be empty. Install GNU dd (gnudd)," \
		     "or set RK_DD=<GNU dd> (RK_ALLOW_UUTILS_DD=1 to run anyway)." >&2
		RK_DD_OK=1; return 1
	fi
	RK_DD_OK=0
}

RK_PASS=0
RK_FAIL=0
RK_SKIPPED=0

rk_log()  { echo "    $*"; }
rk_pass() { RK_PASS=$((RK_PASS + 1)); echo "  PASS: $*"; }
rk_fail() { RK_FAIL=$((RK_FAIL + 1)); echo "  FAIL: $*" >&2; }

# The kernel or host lacks something the whole suite needs (a config option, a
# tool): say why and exit 77, which raidkm-test-ci.sh reports as skipped rather
# than passed or failed.
RK_SKIP=77
rk_skip() { echo "SKIP: $*"; exit "$RK_SKIP"; }

# One CHECK the environment cannot express, in a suite whose other checks still
# mean something -- e.g. a sub-block read on a device whose logical block is
# already the block size.  Counted and printed, never a pass and never a fail:
# a premise the hardware denies is not a result either way.
rk_skip_check() { RK_SKIPPED=$((RK_SKIPPED + 1)); echo "  SKIP: $*"; }

# Print a summary and return non-zero if anything failed (use as the exit code).
# raidkm-test-ci.sh parses this line, so keep the wording in step with it.
rk_summary() {
	echo
	if [ "$RK_SKIPPED" -gt 0 ]; then
		echo "==== $(basename "$0"): $RK_PASS passed, $RK_FAIL failed, $RK_SKIPPED skipped ===="
	else
		echo "==== $(basename "$0"): $RK_PASS passed, $RK_FAIL failed ===="
	fi
	[ "$RK_FAIL" -eq 0 ]
}

# Resolve a *raidkm-aware* mdadm and verify it (a stock mdadm rejects level 71).
# Candidates: $MDADM, the invoking user's fork checkout (sudo resets $HOME to
# root's, so use SUDO_USER's home), a sibling checkout, then PATH.  Each is
# accepted only if its binary actually contains the "raidkm" literal — that
# weeds out a stock /sbin/mdadm silently shadowing the fork.
rk_resolve_mdadm() {
	local c home cand
	home=$(getent passwd "${SUDO_USER:-$USER}" 2>/dev/null | cut -d: -f6)
	[ -n "$home" ] || home="$HOME"
	# The checkout's own sibling mdadm (the mdraid-super layout) comes right
	# after an explicit MDADM: an older fork build elsewhere in $home also
	# contains "raidkm" but can predate options the suites need (declustered
	# and --checksum creates failed that way against a June build).
	cand=( "$MDADM"
	       "$RK_TREE/../mdadm/mdadm"
	       "$home/projects/mdraid/mdadm/mdadm"
	       "$home/mdadm/mdadm"
	       "$(command -v mdadm 2>/dev/null)" )
	for c in "${cand[@]}"; do
		[ -n "$c" ] && [ -x "$c" ] && grep -qa raidkm "$c" && { MDADM="$c"; return 0; }
	done
	echo "ERROR: no raidkm-aware mdadm found — set MDADM=/path/to/fork/mdadm" >&2
	echo "       (a stock mdadm rejects --level=raidkm). tried: ${cand[*]}" >&2
	return 1
}

# Load raidkm + its deps (the async_tx family is NOT pulled in by raid6_pq).
# Guard against the stale-module trap.  rk_load_modules() only insmods a module
# when it is absent, so a stale module left loaded from an earlier run (e.g. a
# pre-fix raidkm.ko) would be exercised SILENTLY — a real foot-gun that has
# masked a parity-rebuild bug before.  Compare the loaded module's srcversion
# (/sys/module/<mod>/srcversion) against the .ko the test intends to use; on a
# mismatch fail loudly (or warn, for non-critical modules).
#   rk_verify_srcversion <module> <ko-path> [warn]
# Override with RK_SKIP_SRCVERSION=1.
rk_verify_srcversion() {
	local mod="$1" ko="$2" mode="${3:-fail}" loaded want
	[ "${RK_SKIP_SRCVERSION:-0}" = 1 ] && return 0
	loaded="$(cat "/sys/module/$mod/srcversion" 2>/dev/null)" || return 0
	[ -n "$loaded" ] || return 0            # builtin or no modversions: nothing to check
	if [ -f "$ko" ]; then
		want="$(modinfo -F srcversion "$ko" 2>/dev/null)"
	else
		want="$(modinfo -F srcversion "$mod" 2>/dev/null)"   # fall back to depmod'd module
	fi
	[ -n "$want" ] || return 0
	if [ "$loaded" = "$want" ]; then
		rk_log "$mod srcversion $loaded matches $(basename "${ko:-$mod}")"
		return 0
	fi
	if [ "$mode" = warn ]; then
		echo "  WARN: loaded $mod srcversion $loaded != ${ko:-$mod} ($want)" >&2
		return 0
	fi
	echo "ERROR: a stale $mod is loaded: srcversion $loaded != ${ko:-$mod} ($want)." >&2
	echo "       rmmod it (or run with RK_RELOAD=1) so the .ko under test is the one exercised." >&2
	echo "       Set RK_SKIP_SRCVERSION=1 to bypass this check." >&2
	return 1
}

rk_load_modules() {
	rk_check_dd || return 1
	rk_resolve_mdadm || { echo "ERROR: no mdadm found (set MDADM=)" >&2; return 1; }
	if [ "$RK_RELOAD" = 1 ]; then
		sudo rmmod raidkm 2>/dev/null || true
	fi
	if ! lsmod | grep -q '^raidkm '; then
		local m
		# md_mod + libcrc32c: builtin on RHEL (these modprobes no-op), but a
		# loadable module on mainline/Debian — raidkm pulls md_*/crc32c symbols
		# from them, so they must be loaded first or insmod fails Unknown-symbol.
		for m in md_mod libcrc32c async_tx async_memcpy async_xor async_pq \
			 async_raid6_recov raid6_pq xor; do
			sudo modprobe "$m" 2>/dev/null || true
		done
		if [ -f "$ISAL_KO" ]; then
			sudo insmod "$ISAL_KO" 2>/dev/null || true
		else
			sudo modprobe isal_lib 2>/dev/null || true
		fi
		if [ -f "$RAIDKM_KO" ]; then
			sudo insmod "$RAIDKM_KO" 2>/dev/null || true
		else
			# packaged install: no build tree, the module is depmod'd
			sudo modprobe raidkm 2>/dev/null || true
		fi
	fi
	lsmod | grep -q '^raidkm ' || {
		echo "ERROR: raidkm not loaded (RAIDKM_KO=$RAIDKM_KO, ISAL_KO=$ISAL_KO)" >&2
		return 1
	}
	# The loaded module must be the .ko under test, not a stale leftover.
	rk_verify_srcversion raidkm   "$RAIDKM_KO" fail || return 1
	rk_verify_srcversion isal_lib "$ISAL_KO"   warn || return 1
	mkdir -p "$RK_TMP"
}

# Ensure at least <need> (default $BRD_NR) block-device ram* nodes exist.
# RK_DEVS: space-separated list of REAL block devices to test on instead of brd
# (real-HW gating: NVMe timing exercises the store-vs-worker/drain windows that
# a ramdisk's ~microsecond latency hides).  When set, rk_setup_brd is a no-op
# and rk_pick_disks serves from this list.  The caller is responsible for the
# devices being wipeable (rk_create zeroes them).
RK_DEVS="${RK_DEVS:-}"

rk_setup_brd() {
	local need="${1:-$BRD_NR}" have want
	if [ -n "$RK_DEVS" ]; then
		# rk_pick_disks is all-or-nothing -- it prints nothing when it
		# cannot fill the request -- so count separately, or the skip
		# note below says "0 devices" on a rig that has eleven.
		have=$(rk_count_disks)
		[ "$have" -ge "$need" ] && return 0
		# Real devices cannot be conjured the way ram disks can, so a
		# short RK_DEVS is the rig being smaller than this suite, not a
		# defect: skip, or the widest suites turn a 12-disk rig into a
		# tier with failures in it that nobody can act on.
		rk_skip "RK_DEVS has $have usable device(s), this suite needs $need"
	fi
	have=$(rk_pick_disks "$need" 2>/dev/null | wc -w)
	# Enough ram devices, but brd loaded at another size (an earlier caller
	# or a hand run) changes every size-derived address a test computes;
	# reload it at BRD_SIZE_KB below unless something still holds a device.
	if [ "$have" -ge "$need" ] &&
	   [ "$(cat /sys/module/brd/parameters/rd_size 2>/dev/null)" != "$BRD_SIZE_KB" ]; then
		want=$need; [ "${BRD_NR:-0}" -gt "$want" ] && want=$BRD_NR
		if sudo rmmod brd 2>/dev/null; then
			sudo modprobe brd rd_nr="$want" rd_size="$BRD_SIZE_KB" 2>/dev/null || true
			have=$(rk_pick_disks "$need" 2>/dev/null | wc -w)
		fi
	fi
	[ "$have" -ge "$need" ] && return 0
	# Too few ram devices.  brd may already be loaded at a smaller rd_nr from a
	# prior (smaller-NDISK) test -- a plain modprobe is then a no-op, the count
	# never grows, and the caller fails "need N, found M" (e.g. mparity needs 11
	# ram disks but a preceding NDISK=6 test left brd at 6).  Force a reload at a
	# count covering this caller (the larger of $need and $BRD_NR).  rmmod fails
	# harmlessly if a stale array still holds a ram dev, in which case we fall
	# back to the plain modprobe -- no worse than before.
	want=$need; [ "${BRD_NR:-0}" -gt "$want" ] && want=$BRD_NR
	lsmod | grep -q '^brd ' && sudo rmmod brd 2>/dev/null
	sudo modprobe brd rd_nr="$want" rd_size="$BRD_SIZE_KB" 2>/dev/null || true
	have=$(rk_pick_disks "$need" 2>/dev/null | wc -w)
	[ "$have" -ge "$need" ]
}

# How many of the candidate devices are actually usable (RK_DEVS, else ram*).
rk_count_disks() {
	local d n=0
	for d in ${RK_DEVS:-/dev/ram*}; do
		[ -b "$d" ] || continue
		sudo blockdev --getsize64 "$d" >/dev/null 2>&1 || continue
		n=$((n + 1))
	done
	echo "$n"
}

# Echo the first <n> working /dev/ram* block devices (skips broken nodes).
rk_pick_disks() {
	local need="$1" picked=() d
	for d in ${RK_DEVS:-/dev/ram*}; do
		[ -b "$d" ] || continue
		sudo blockdev --getsize64 "$d" >/dev/null 2>&1 || continue
		picked+=("$d")
		[ "${#picked[@]}" -ge "$need" ] && break
	done
	[ "${#picked[@]}" -ge "$need" ] || {
		echo "ERROR: need $need devices, found only ${#picked[@]} (RK_DEVS='${RK_DEVS:-}')" >&2
		return 1
	}
	echo "${picked[@]}"
}

# Numeric parity count m from a layout string ("3" or "3r" -> 3).
rk_m_of() { echo "${1//[!0-9]/}"; }

rk_stop() {
	sudo "$MDADM" --stop "$MD" 2>/dev/null
	sudo "$MDADM" --stop /dev/md127 2>/dev/null
	return 0
}

# rk_create <layout> <dev...> : wipe the members and create a raidkm array.
rk_create() {
	local layout="$1"; shift
	local n=$#
	rk_stop
	# A prior run may have left $MD as a regular file (a dd to $MD while the
	# array was down creates one); mdadm then refuses "not an md array".
	[ -e "$MD" ] && [ ! -b "$MD" ] && sudo rm -f "$MD"
	local d
	# With native integrity, zero the whole member so a prior array's checksum
	# region can't leave stale CRCs behind (mdadm zeroing the reserved region at
	# create is the product-side follow-up); otherwise just wipe the head.
	for d in "$@"; do
		if [[ "${RK_CREATE_EXTRA:-}" == *integrity* || \
		      "${RK_CREATE_EXTRA:-}" == *checksum* ]]; then
			sudo dd if=/dev/zero of="$d" bs=1M status=none 2>/dev/null || true
		else
			sudo dd if=/dev/zero of="$d" bs=1M count=4 status=none 2>/dev/null
		fi
	done
	# layout arg stays "N"/"Nr" for callers; translate to the current CLI
	# (--parity-count + --layout=rotating|parity-last).
	local m place
	m=$(rk_m_of "$layout")
	[ "${layout: -1}" = r ] && place=rotating || place=parity-last
	sudo "$MDADM" --create "$MD" --level=raidkm \
		--parity-count="$m" --layout="$place" \
		--raid-devices="$n" --chunk="$CHUNK_KB" ${RK_CREATE_EXTRA:-} "$@" --run --force \
		>/dev/null 2>&1 || return 1
	rk_wait_idle
	# RK_TEST_STRIPE_SIZE: the suite runs at that unit (kept across
	# assembly; set again after each one all the same)
	rk_set_test_stripe_size
}

# rk_assemble <dev...> : re-assemble an existing raidkm array (persistence tests).
rk_assemble() {
	sudo "$MDADM" --assemble "$MD" "$@" >/dev/null 2>&1 || return 1
	rk_wait_idle
	# not a failure: a state that keeps 4 KiB (a declustered population
	# armed at the start, a lost list still listing) goes on at 4 KiB
	rk_set_test_stripe_size 2>/dev/null ||
		echo "  note: stripe_size stays $(cat /sys/block/$MDNAME/md/stripe_size 2>/dev/null) after this assembly" >&2
	return 0
}

# Wait for any background resync/recovery/reshape/check to finish.
# udev's incremental assembly (64-md-raid-assembly.rules) grabs members as
# their devices appear and starts what it can -- a suite that assembles crash
# images itself would find them busy, and a dirty degraded array never starts
# that way.  rk_mask_md_udev turns it off for the run with a runtime rule
# (/run overrides /usr/lib and works on a read-only root; an /etc override,
# e.g. an admin's mask, is left alone); rk_unmask_md_udev (EXIT trap) undoes it.
RK_UDEV_MASKED=0
rk_mask_md_udev() {
	[ -e /etc/udev/rules.d/64-md-raid-assembly.rules ] && return 0
	sudo mkdir -p /run/udev/rules.d &&
		sudo ln -sf /dev/null /run/udev/rules.d/64-md-raid-assembly.rules &&
		sudo udevadm control --reload 2>/dev/null
	RK_UDEV_MASKED=1
}
rk_unmask_md_udev() {
	[ "$RK_UDEV_MASKED" = 1 ] || return 0
	sudo rm -f /run/udev/rules.d/64-md-raid-assembly.rules
	sudo udevadm control --reload 2>/dev/null
	RK_UDEV_MASKED=0
}

rk_wait_idle() {
	local i
	for i in $(seq 1 1200); do
		grep -qiE 'resync|recovery|reshape|check' /proc/mdstat || break
		sleep 0.5
	done
}

# RK_TEST_STRIPE_SIZE=16384 (or 8192): the suite's writes run at that stripe
# unit -- md/stripe_size, set once the new array is idle.  The array keeps
# it across assembly, but a start still runs its recovery at 4 KiB and takes
# the kept unit after (a dirty start's resync first), so this writes it after
# each assembly all the same.  A refusal fails the caller: never a quiet run
# at 4 KiB.  [md device, default $MD]
rk_set_test_stripe_size() {
	local ss=${RK_TEST_STRIPE_SIZE:-} md name
	[ -n "$ss" ] || return 0
	md=${1:-$MD}
	name=$(basename "$(readlink -f "$md")")
	rk_wait_idle
	if ! echo "$ss" | sudo tee "/sys/block/$name/md/stripe_size" >/dev/null 2>&1 ||
	   [ "$(cat "/sys/block/$name/md/stripe_size" 2>/dev/null)" != "$ss" ]; then
		echo "stripe_size $ss refused on $name: $(sudo dmesg | grep stripe_size | tail -1)" >&2
		return 1
	fi
}

# rk_freeze_sync / rk_thaw_sync: hold md's sync thread (resync, reshape,
# a failed reshape band's automatic retry) off the array and let it go again.
# "frozen" stops the running sync thread before the write returns; "idle"
# clears the freeze, and md restarts an unfinished reshape by itself.
rk_freeze_sync() {
	echo frozen | sudo tee "/sys/block/$MDNAME/md/sync_action" >/dev/null
}
rk_thaw_sync() {
	echo idle | sudo tee "/sys/block/$MDNAME/md/sync_action" >/dev/null
}

# rk_wait_full : wait until the array is fully in-sync — no recovery in flight
# AND no degraded/rebuilding slot.  Robust against the gap between issuing
# --add / --replace and md actually starting the recovery (rk_wait_idle alone
# returns early in that window because the recovery string isn't there yet).
rk_wait_full() {
	local i
	# give md up to ~5s to notice the event and start a sync action
	for i in $(seq 1 20); do
		grep -qiE 'recovery|resync|reshape|check' /proc/mdstat && break
		[ "$(cat "/sys/block/$MDNAME/md/degraded" 2>/dev/null)" = "0" ] || break
		sleep 0.25
	done
	# then wait for it to finish and for every slot to be in-sync
	for i in $(seq 1 1200); do
		if ! grep -qiE 'recovery|resync|reshape|check' /proc/mdstat &&
		   [ "$(cat "/sys/block/$MDNAME/md/degraded" 2>/dev/null)" = "0" ]; then
			break
		fi
		sleep 0.5
	done
}

# rk_wait_populated : wait for an armed declustered population to reach the
# "populated" state.  A plain rk_wait_idle is WRONG here for the same reason
# rk_wait_full exists: after --assemble --run ARMS a resume, md starts the
# population sync via deferred md_start_sync work and rides the idempotent
# raid5d re-arm across md_check_recovery reap cycles — so /proc/mdstat is
# momentarily idle both before the first pass appears AND between passes.
# rk_wait_idle samples that window and returns early, yielding a spurious
# "did not complete" with the mark frozen at exactly the resume value
# (observed once on a heavily-loaded GCP box; see notes).  Here LIVENESS is
# the pop mark advancing: a transient idle window is fine as long as the mark
# is still climbing (or a sync is visibly running); only a mark that stays put
# for RK_POP_STALL seconds while mdstat is idle is a genuine kernel stall.
# returns 0 iff populated, 1 on a real stall (caller dumps DIAG).
RK_POP_STALL=${RK_POP_STALL:-60}
rk_wait_populated() {	# [index]: that assignment (default: any)
	local last=-1 mk stall=0 i want="^populated${1:+ $1 }" sel="^[a-z]*${1:+ $1 }"
	for i in $(seq 1 2400); do		# ~20 min hard ceiling
		rk_pop_show | grep -q "$want" && return 0
		mk=$(rk_pop_show | grep "$sel" | sed -n 's/.*mark \([0-9]*\)\/.*/\1/p' | head -1); : "${mk:=0}"
		if [ "$mk" -gt "$last" ]; then
			last=$mk; stall=0		# forward progress
		elif grep -qiE 'resync|recovery|reshape|check' /proc/mdstat; then
			stall=0				# sync running (slow/throttled), not stalled
		else
			stall=$((stall + 1))		# idle AND no progress
			[ "$stall" -ge $((RK_POP_STALL * 2)) ] && return 1
		fi
		sleep 0.5
	done
	return 1
}

# rk_write <MiB> : fill the array with random data, remember its checksum.
# A failed dd says so and returns 1, and leaves RK_SRC_MD5 a token no
# readback can match.
rk_write() {
	RK_SRC_MD5="write-failed:$$:$RANDOM$RANDOM"
	rk_check_dd || return 1
	sudo dd if=/dev/urandom of="$RK_TMP/src" bs=1M count="$1" iflag=fullblock status=none ||
		{ echo "rk_write: dd from /dev/urandom failed" >&2; return 1; }
	sudo dd if="$RK_TMP/src" of="$MD" bs=1M count="$1" oflag=direct status=none ||
		{ echo "rk_write: dd to $MD failed" >&2; return 1; }
	sync
	RK_SRC_MD5=$(md5sum "$RK_TMP/src" | cut -d' ' -f1)
}

# rk_readback <MiB> : drop caches, read back, return 0 iff it matches rk_write.
# A failed dd says so and returns 1 without comparing.
rk_readback() {
	rk_check_dd || return 1
	sync; echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null 2>&1
	sudo dd if="$MD" of="$RK_TMP/rd" bs=1M count="$1" iflag=direct status=none ||
		{ echo "rk_readback: dd from $MD failed" >&2; return 1; }
	[ "$(md5sum "$RK_TMP/rd" | cut -d' ' -f1)" = "$RK_SRC_MD5" ]
}

# rk_md5 <dev> [dd operands...] : md5 of an O_DIRECT read of <dev>.  A failed
# read says so and prints a unique "readfail:" token instead of a checksum, so
# two failed reads never compare equal (two empty reads would).
rk_md5() {
	local dev=$1 s; shift
	if rk_check_dd && s=$(set -o pipefail; sudo dd if="$dev" iflag=direct status=none "$@" | md5sum); then
		echo "${s%% *}"
	else
		echo "rk_md5: read of $dev failed" >&2
		echo "readfail:$dev:$$:$RANDOM$RANDOM"
	fi
}

# Wait for the pass just started through sync_action to end.  sync_action
# reads the pass from the write on (md sets RUNNING before it clears NEEDED,
# and clears RUNNING only when it reaps the finished pass, mismatch_cnt final),
# but /proc/mdstat shows the pass only once md's thread has started it, which
# on a busy array can come after rk_wait_idle's first look: rk_wait_idle alone
# then returns at once, and the caller reads the mismatch_cnt of a pass that
# has not run yet.
rk_wait_pass() {	# rk_wait_pass [<the action written>]
	local i
	# A written resync only sets MD_RECOVERY_NEEDED, which sync_action shows
	# as idle until md's thread starts the pass (check/repair show at once):
	# see a resync start before waiting for it to end.
	if [ "${1:-}" = resync ]; then
		for i in $(seq 1 100); do
			[ "$(cat "/sys/block/$MDNAME/md/sync_action" 2>/dev/null)" != idle ] && break
			sleep 0.05
		done
	fi
	for i in $(seq 1 2400); do
		case $(cat "/sys/block/$MDNAME/md/sync_action" 2>/dev/null) in
		check|repair|resync|recover|reshape) sleep 0.25 ;;
		*) break ;;
		esac
	done
	rk_wait_idle
}

# Run a parity scrub and echo the resulting mismatch_cnt, or
# "check-never-completed" (never 0, so a caller's "= 0" test fails) when no
# check ran to its end.
#
# A check must be seen to COMPLETE: md's own "md: <dev>: check done." (older
# kernels: "data-check done.") after our trigger.  Right after a reshape,
# md's reap of the reshape thread is still pending: the write of "check"
# gets EBUSY, or the check starts and is INTR'd ~0.1 s in, and an
# interrupted check leaves a garbage mismatch_cnt -- a whole-device count on
# a correct array or a 0 on a bad one.  So: drop a marker into the kernel
# log, trigger, wait for the pass, and accept the count only if a "check
# done." line follows the marker; otherwise let md settle and try again.
# Where the marker does not show up in the log (no writable /dev/kmsg, e.g.
# printk.devkmsg=off, or a write that is dropped), the test is a count: more
# "check done." lines than before the trigger.
rk_scrub() {
	local try tag d0 done_re="md: $MDNAME: (data-)?check done"
	local sa="/sys/block/$MDNAME/md/sync_action"
	for try in 1 2 3 4 5; do
		tag="raidkm-test: scrub mark $$.$RANDOM.$try $MDNAME"
		echo "$tag" | sudo tee /dev/kmsg >/dev/null 2>&1
		d0=
		sudo dmesg 2>/dev/null | grep -qF "$tag" ||
			d0=$(sudo dmesg 2>/dev/null | grep -cE "$done_re")
		if echo check | sudo tee "$sa" >/dev/null 2>&1; then
			rk_wait_pass
			# Marker logged: a "check done" line after it; any one when
			# a check that logged a flood has pushed it out of the ring
			# buffer (it was there, so every line left is newer).  The
			# marker resets what was seen before it.
			if [ -z "$d0" ] && sudo dmesg 2>/dev/null |
			   awk -v t="$tag" -v re="$done_re" '
				index($0, t) { hit = 0; next }
				$0 ~ re      { hit = 1 }
				END          { exit !hit }' ||
			   { [ -n "$d0" ] &&
			     [ "$(sudo dmesg 2>/dev/null | grep -cE "$done_re")" -gt "$d0" ]; }; then
				cat "/sys/block/$MDNAME/md/mismatch_cnt"
				return 0
			fi
		fi
		rk_wait_pass		# a sync we collided with, or the reap
		sleep 2
	done
	echo "check-never-completed"
}

rk_fail_disks() { local d; for d in "$@"; do sudo "$MDADM" --fail "$MD" "$d" >/dev/null 2>&1; done; sleep 1; }
# Manage-mode helpers for disk replacement.
rk_remove_disks() { local d; for d in "$@"; do sudo "$MDADM" --remove "$MD" "$d" >/dev/null 2>&1; done; }
rk_add_disks()    { local d; for d in "$@"; do sudo "$MDADM" --add    "$MD" "$d" >/dev/null 2>&1; done; }
# rk_replace_disk <victim> [<spare>] : hot-replace a still-live member (md keeps
# the original in service until the copy onto the replacement finishes).
rk_replace_disk() { sudo "$MDADM" "$MD" --replace "$1" ${2:+--with "$2"} >/dev/null 2>&1; }

# Throttle/unthrottle resync/recovery so a stress action can land mid-rebuild.
rk_throttle()   { echo "${1:-1500}" | sudo tee "/sys/block/$MDNAME/md/sync_speed_max" >/dev/null 2>&1; }
rk_unthrottle() { echo 2000000 | sudo tee "/sys/block/$MDNAME/md/sync_speed_max" >/dev/null 2>&1; }
# Wait (up to ~10s) until a recovery is actually in flight (mdstat shows it AND a
# slot is still degraded), so the caller acts WHILE the rebuild runs.
rk_wait_recovery_active() {
	local i
	for i in $(seq 1 40); do
		grep -qi recovery /proc/mdstat &&
		  [ "$(cat "/sys/block/$MDNAME/md/degraded" 2>/dev/null)" != "0" ] && return 0
		sleep 0.25
	done
	return 1
}
rk_grow_data()   { sudo "$MDADM" --grow "$MD" --add-data   "$@" >/dev/null 2>&1 || return 1; rk_wait_idle; }
# rotating add-parity stages data out-of-place through a backup file; PARITY_N
# ignores --backup-file, so passing it unconditionally is safe.
RK_BACKUP="${RK_BACKUP:-/var/tmp/raidkm-test-backup}"
rk_grow_parity() { sudo "$MDADM" --grow "$MD" --add-parity --backup-file="$RK_BACKUP" "$@" >/dev/null 2>&1 || return 1; rk_wait_idle; }

# Current [active/total] geometry from /proc/mdstat, for reporting.
rk_geom() { grep -A1 "$MDNAME" /proc/mdstat | tail -1 | grep -o '\[[0-9]*/[0-9]*\]'; }

# Kernel reports that are known platform artifacts, not md defects.  Each is a
# whole WARN block ("cut here" .. "end trace") recognised by its WARNING line:
#   add_dma_entry  dma-debug "cacheline tracking EEXIST, overlapping mappings
#                  aren't supported" (CONFIG_DMA_API_DEBUG).  A false positive
#                  on cache-coherent architectures such as x86_64: stock raid6
#                  under the same fault-injection load reproduces it, and
#                  upstream suppresses it there; RHEL 10.2 kernels predate that.
RK_DMESG_KNOWN='at kernel/dma/debug[.]c:[0-9]+ add_dma_entry'
# Known only when no reliable raidkm frame is in the block's call trace:
#   _badblocks_check  block/badblocks.c WARN_ON(sectors < len) (7e76336e14de,
#                  6.15; RHEL 10's 6.12): the lockless lookup walks a bad-block
#                  list a writer is changing and WARNs before its seqlock retry
#                  (the answer after the retry is right).  Stock md's lookups
#                  (the raid6 control arrays some suites run) are exposed;
#                  raidkm's take the list's lock (rk_has_badblock), so the same
#                  WARN with a reliable [raidkm] frame (not a "? " one) means
#                  a lookup that bypassed it and still fails.  RHEL 10.2
#                  prints "at <file>:<line> <func>", Ubuntu 26.04
#                  "<file>:<line> at <func>".
RK_DMESG_KNOWN_STOCK='block/badblocks[.]c:[0-9]+.*_badblocks_check'

# Kernel reports that fail a suite (raidkm-test-ci.sh scans each suite's log
# with this; suites that judge their own dmesg windows use rk_dmesg_splats).
RK_SPLAT='BUG: KASAN|KASAN:|possible circular locking|inconsistent lock state|WARNING: possible|BUG: sleeping function|ODEBUG:|suspicious RCU usage|BUG: spinlock|bad unlock balance|held lock freed|WARNING: CPU|BUG: unable|Oops|kernel BUG|task .* blocked for more than'

# Filter a kernel log on stdin: drop every WARN block matching RK_DMESG_KNOWN,
# and every one matching RK_DMESG_KNOWN_STOCK with no [raidkm] frame.  The
# number of blocks dropped goes to the file named by $1, if given.
rk_dmesg_filter_known() {
	awk -v known="$RK_DMESG_KNOWN" -v stock="$RK_DMESG_KNOWN_STOCK" \
	    -v countfile="${1:-}" '
		function known_blk() { return hit || (shit && !ours) }
		function flush(keep) { if (keep) printf "%s", blk; blk = ""; inblk = 0; hit = shit = ours = 0 }
		/-+\[ cut here \]-+/ { if (inblk) flush(1); inblk = 1; blk = $0 "\n"; next }
		inblk {
			blk = blk $0 "\n"
			if ($0 ~ known) hit = 1
			if (stock != "" && $0 ~ stock) shit = 1
			# a reliable raidkm frame: not a "? " one, which the
			# unwinder only found as a stale address on the stack
			if ($0 ~ /\[raidkm\]/ && $0 !~ /(^|\]) +\? /) ours = 1
			if ($0 ~ /---\[ end trace/) { k = known_blk(); if (k) n++; flush(!k) }
			next
		}
		{ print }
		END { if (inblk) { k = known_blk(); if (k) n++; flush(!k) } if (countfile != "") print n + 0 > countfile }'
}

# Count the RK_SPLAT lines of a kernel log file, known artifacts excluded; the
# number of known reports dropped goes to the file named by $2, if given.
rk_dmesg_splats() {	# rk_dmesg_splats <dmesg-file> [known-count-file]
	rk_dmesg_filter_known "${2:-}" < "$1" | grep -c -E "$RK_SPLAT"
}

# No-WARN/BUG check on the kernel ring buffer since the last rk_dmesg_clear
# (known artifacts, above, excluded).
rk_dmesg_clear() { sudo dmesg -C >/dev/null 2>&1 || true; }
rk_dmesg_clean() {
	local hits
	hits=$(sudo dmesg 2>/dev/null | rk_dmesg_filter_known |
		grep -iE 'WARN|BUG|map not correct|call trace|gf_invert' |
		grep -civ 'appears to be on the same physical disk')
	[ "${hits:-0}" -eq 0 ]
}

# ---- declustered (Phase 3/3b) shared helpers ---------------------------------
# One home for the primitives every declustered gate used to carry privately
# (pop_show, chunk-I/O oracles, the --examine offset scrape, the accumulated
# dmesg verdict, the udev teardown discipline) — a format or message change
# now lands in exactly one place.

# Population sysfs state (multi-line since 3b: one line per assignment).
rk_pop_show() { cat "/sys/block/$MDNAME/md/rk_dcl_populate" 2>/dev/null; }
rk_pop_mark() { rk_pop_show | sed -n 's/.*mark \([0-9]*\)\/.*/\1/p'; }

# Exactly-chunk-sized 8-byte-tag pattern file at $RK_TMP/<tag><lc>.
rk_mkpat() {	# rk_mkpat <tag3> <lc>
	yes "$1$(printf '%04d' "$2")" | head -c $((CHUNK_KB * 1024)) | \
		sudo tee "$RK_TMP/$1$2" > /dev/null
}
rk_wrchunk() {	# rk_wrchunk <file> <lc>
	sudo dd if="$1" of="$MD" bs="${CHUNK_KB}k" seek="$2" count=1 \
		oflag=direct conv=notrunc,fsync status=none
}
rk_rdchunk() {	# rk_rdchunk <lc> <file>
	sudo dd if="$MD" of="$2" bs="${CHUNK_KB}k" skip="$1" count=1 \
		iflag=direct status=none
}

# Member SB geometry scrapes (mdadm --examine output — the ONE place that
# knows the format).  "Avail Dev Size" == data_size; "Used Dev Size" is
# omitted when equal, so Avail is the one to use for tail-region offsets.
rk_data_offset() {	# rk_data_offset <dev> -> sectors (empty on failure)
	sudo "$MDADM" --examine "$1" 2>/dev/null | \
		sed -n 's/.*Data Offset : \([0-9]*\) sectors.*/\1/p'
}
rk_avail_size() {	# rk_avail_size <dev> -> sectors (empty on failure)
	sudo "$MDADM" --examine "$1" 2>/dev/null | \
		sed -n 's/.*Avail Dev Size : \([0-9]*\) sectors.*/\1/p'
}
# rkdcl metadata block version of a member (block at data_offset + data_size).
rk_rkdcl_version() {	# rk_rkdcl_version <dev> -> version (or -1)
	local do_s av_s
	do_s=$(rk_data_offset "$1"); av_s=$(rk_avail_size "$1")
	[ -n "$do_s" ] && [ -n "$av_s" ] || { echo -1; return; }
	sudo dd if="$1" bs=1 skip=$(( (do_s + av_s) * 512 + 8 )) count=4 \
		status=none 2>/dev/null | od -An -tu4 | tr -d ' '
}

# Accumulated no-WARN/BUG verdict across gates that clear dmesg mid-run:
# call rk_dmesg_window_close before each rk_dmesg_clear, then check
# RK_DMESG_BAD at the end.
RK_DMESG_BAD=0
rk_dmesg_window_close() { rk_dmesg_clean || RK_DMESG_BAD=1; }

# udev teardown discipline for array stop/re-assemble seams: teardown or
# thaw events can trigger udev INCREMENTAL assembly of members into an
# md127 that steals them from the next create/assemble (observed twice:
# a population "resumed fine — on md127", and a 7-member inactive md127
# wedging the next iteration's create).  Settle so udev's assembly (if
# any) completes, tear every scanned array down, settle again so the
# teardown events drain.
rk_udev_quiesce() {
	sudo udevadm settle 2>/dev/null
	sudo "$MDADM" --stop --scan > /dev/null 2>&1
	sudo udevadm settle 2>/dev/null
}
