#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# raidkm-test-csum-unit.sh: native checksums (--checksum) at a stripe unit
# above 4 KiB.  The region keeps one CRC per 4 KiB block whatever the unit,
# so a unit of 16 KiB stores and verifies four CRCs per member block.  The
# unit written is kept across assembly (U2 writes 4096 first).
#
# 6 members, m=2, chunk 64 KiB, --checksum, md/stripe_size $CU_SS (16384):
#   U1  writes in a shuffled order and mixed sizes (4K, 12K, 16K, 64K, 1M:
#       sub-unit, whole units, rows) read back right at the unit, no CRC
#       mismatch
#   U2  4096 written, restart (4 KiB): every block reads back right through the verified
#       bypass, a check (every stripe, every member block verified) finds no
#       mismatch and no CRC mismatch -- the CRCs stored at the unit are the
#       4 KiB ones
#   U3  rot each 4 KiB piece of a unit (0..3) on a data member: the read
#       comes back right, the mismatch is logged for that sector, the block
#       is rewritten on the member
#   U4  the same for a unit whose CRCs straddle two region pages (blocks
#       1020..1023 of a member; a page holds 1022)
#   U5  a sub-unit write (4 KiB) into a unit whose OTHER piece is rotted on
#       the same member: the write lands, a later read of the unit heals the
#       rotted piece, everything reads back right
#   U6  written at 4 KiB, then the unit set again: a check at the unit finds
#       no mismatch and no CRC mismatch
#   U7  a final restart: back at the unit kept ($CU_SS), reads back right,
#       a check is clean
#
#   sudo RAIDKM_KO=.../raidkm.ko ISAL_KO=.../isal_lib.ko MDADM=.../mdadm \
#        bash tools/raidkm-test-csum-unit.sh
if command -v gnudd >/dev/null 2>&1; then dd() { gnudd "$@"; }; fi
set -u
[ "$(id -u)" = 0 ] || exec sudo -E bash "$0" "$@"
TREE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
KO=${RAIDKM_KO:-$TREE/km/raidkm.ko}
ISAL=${ISAL_KO:-$TREE/isa-l/isal_lib.ko}
MDADM=${MDADM:-$(command -v mdadm)}
RK_DIR=${RK_TMP:-/tmp/raidkm-test}/csum-unit; mkdir -p "$RK_DIR" || exit 1
MEM=$RK_DIR/mem
MD=/dev/md74; MDN=md74; SYS=/sys/block/$MDN/md
NMEM=6; NDATA=4; MEMSZ=96; CHUNK=64; GENMB=32
CU_SS=${CU_SS:-${RK_TEST_STRIPE_SIZE:-16384}}
PASS=0; FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $*"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $*"; }
idle() { local t=0; while ! grep -q idle $SYS/sync_action 2>/dev/null; do
	[ $t -ge 1200 ] && break; sleep 0.5; t=$((t + 1)); done; }
M=()
detach() { local l; for l in "$@"; do [ -n "$l" ] && losetup -d "$l" 2>/dev/null; done; }
memfree() {
	local t
	for t in $(seq 50); do mountpoint -q $MEM || return 0; umount $MEM 2>/dev/null; sleep 0.2; done
	umount -l $MEM
}
teardown() { $MDADM --stop $MD >/dev/null 2>&1; detach "${M[@]:-}"; M=(); memfree; }
trap teardown EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
load() {
	modprobe -a md_mod raid6_pq async_tx async_xor async_memcpy async_pq async_raid6_recov 2>/dev/null
	lsmod | grep -q '^raidkm' && { rmmod raidkm || exit 1; }
	lsmod | grep -q '^isal_lib' || { [ -f "$ISAL" ] && insmod "$ISAL" || modprobe isal_lib; }
	if [ -f "$KO" ]; then insmod "$KO" || exit 1; else modprobe raidkm || exit 1; fi
}
mark() { MK="csum-unit $$.$(date +%s%N)"; echo "$MK" > /dev/kmsg; }
mm() { dmesg | sed -n "/$MK/,\$p" | grep -c "native csum mismatch"; }
# unit <bytes>: set the stripe unit, after any resync.  A driver up to
# 2026-12-23 refuses the write (EBUSY) while md looks for sync work, for some
# ms after the last one, with sync_action idle: try again for 2-3 s (a newer
# one waits up to 1 s in each write)
unit() {
	local end
	idle
	end=$((SECONDS + 3))
	while :; do
		echo "$1" > $SYS/stripe_size 2>/dev/null
		[ "$(cat $SYS/stripe_size)" = "$1" ] && return 0
		[ $SECONDS -ge $end ] && return 1
		sleep 0.05
	done
}
asm() {
	$MDADM --stop $MD >/dev/null 2>&1
	$MDADM --assemble $MD "${M[@]}" >$RK_DIR/asm.out 2>&1 ||
		{ fail "$CASE assemble: $(tail -1 $RK_DIR/asm.out)"; return 1; }
	idle
}
py() { python3 - "$@"; }
# readback <file> <what>: the array's first GENMB MiB equal the file
readback() {
	if ! dd if=$MD of=$RK_DIR/rb bs=1M count=$GENMB iflag=direct status=none 2>$RK_DIR/rd.err; then
		fail "$CASE $2: read: $(head -1 $RK_DIR/rd.err)"; return 1
	fi
	cmp -s $RK_DIR/rb "$1" || { fail "$CASE $2: bytes differ"; return 1; }
}
check() {	# check <what>: a check finds no mismatch and no CRC mismatch
	local n
	echo check > $SYS/sync_action; sleep 0.5; idle
	n=$(mm)
	[ "$(cat $SYS/mismatch_cnt)" = 0 ] && [ "$n" = 0 ] &&
		pass "$CASE $1: check clean" ||
		fail "$CASE $1: check: mismatch_cnt $(cat $SYS/mismatch_cnt), $n CRC mismatch(es)"
}
# owner <array byte offset>: the member holding those 4 KiB (data area)
owner() {
	local i y
	y=$(( ($1 / (NDATA * CHUNK * 1024)) * CHUNK * 1024 + $1 % (CHUNK * 1024) ))
	for i in $(seq 0 $((NMEM - 1))); do
		cmp -s <(dd if=${M[$i]} bs=4096 skip=$(( (DOFF * 512 + y) / 4096 )) count=1 status=none) \
			<(dd if=$RK_DIR/g bs=4096 skip=$(($1 / 4096)) count=1 status=none) &&
			{ echo "$i $y"; return; }
	done
}
# evict: a stripe_size change frees every cached stripe, so the next read of
# a rotted block faults it from the member (a stripe cached clean by an
# earlier case would serve the old bytes and never see the rot)
evict() { unit 4096 && unit $CU_SS; }
rot() {	# rot <member> <member data byte offset>: 4 KiB of garbage there
	head -c 4096 /dev/urandom | dd of=${M[$1]} bs=4096 seek=$(( (DOFF * 512 + $2) / 4096 )) \
		oflag=direct conv=notrunc status=none
}
healed() {	# healed <member> <offset> <array byte offset>: the member holds g's bytes again
	cmp -s <(dd if=${M[$1]} bs=4096 skip=$(( (DOFF * 512 + $2) / 4096 )) count=1 iflag=direct status=none) \
		<(dd if=$RK_DIR/g bs=4096 skip=$(($3 / 4096)) count=1 status=none)
}
# heal_case <case> <array byte offset>: rot it, read the unit back, see it healed
heal_case() {
	local x=$2 o mem y n
	CASE=$1
	o=$(owner $x); mem=${o% *}; y=${o#* }
	[ -n "$o" ] || { fail "$CASE no member holds array offset $x"; return; }
	rot $mem $y
	evict || { fail "$CASE stripe_size toggle refused"; return; }
	mark
	# an unaligned read of the unit: through the stripe cache
	dd if=$MD of=$RK_DIR/u bs=512 skip=$(( (x / 16384) * 32 + 1 )) count=31 iflag=direct status=none 2>/dev/null
	readback $RK_DIR/g "after the rot" || return
	n=$(mm)
	if [ "$n" -ge 1 ] && dmesg | sed -n "/$MK/,\$p" | grep "native csum mismatch disk" | grep -q "sector $(( (DOFF * 512 + y) / 512 - DOFF ))"; then
		pass "$CASE the mismatch is logged for that sector ($n)"
	else
		fail "$CASE mismatch log: $n line(s): $(dmesg | sed -n "/$MK/,\$p" | grep 'native csum mismatch' | head -2 | tr '\n' '|')"
	fi
	healed $mem $y $x && pass "$CASE the rotted block is rewritten on member $mem" ||
		fail "$CASE member $mem still holds the rotted block"
}

load
dmesg -C
mkdir -p $MEM
mount -t tmpfs -o size=$(( NMEM * MEMSZ + 64 ))m tmpfs $MEM || exit 1
for i in $(seq 0 $((NMEM - 1))); do truncate -s ${MEMSZ}M $MEM/m$i; M+=("$(losetup -f --show $MEM/m$i)"); done
$MDADM --create $MD --level=raidkm --parity-count=2 --layout=rotating \
	--raid-devices=$NMEM --chunk=$CHUNK --checksum --bitmap=internal --run --force \
	"${M[@]}" >$RK_DIR/create.out 2>&1 || { echo "create: $(tail -1 $RK_DIR/create.out)"; exit 1; }
idle
DOFF=$($MDADM --examine ${M[0]} | awk '/Data Offset/ {print $4}')
[ -n "$DOFF" ] || { echo "no Data Offset in --examine"; exit 1; }

# ---- U1: shuffled mixed writes at the unit
CASE=U1
if ! unit $CU_SS; then
	fail "U1: stripe_size $CU_SS refused with --checksum: $(dmesg | grep stripe_size | tail -1)"
	echo "==== raidkm-test-csum-unit.sh: $PASS passed, $FAIL failed ===="; exit 1
fi
head -c ${GENMB}M /dev/urandom > $RK_DIR/g
mark
py $MD $RK_DIR/g <<'EOF'
import mmap, os, random, sys
dev, src = sys.argv[1], sys.argv[2]
g = open(src, 'rb').read()
size = len(g); random.seed(18)
# cover every byte: rows of 1 MiB first in part, then pieces of mixed sizes
spans = []
off = 0
sizes = [4096, 12288, 16384, 65536, 1 << 20]
while off < size:
    n = min(random.choice(sizes), size - off)
    spans.append((off, n)); off += n
random.shuffle(spans)
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 1 << 20)
for o, n in spans:
    buf[:n] = g[o:o + n]
    os.pwritev(fd, [memoryview(buf)[:n]], o)
os.fsync(fd)
EOF
readback $RK_DIR/g "shuffled writes" && pass "U1: shuffled 4K/12K/16K/64K/1M writes at $CU_SS read back right"
[ "$(mm)" = 0 ] && pass "U1: no CRC mismatch" || fail "U1: $(mm) CRC mismatch(es)"
check "at $CU_SS"

# ---- U2: restart at 4 KiB: the CRCs are the 4 KiB ones (the unit written is
# kept across assembly: 4096 first, so the restart reads at 4 KiB what the
# writes at $CU_SS left)
CASE=U2
unit 4096 || fail "U2: 4096 refused"
if asm; then
	[ "$(cat $SYS/stripe_size)" = 4096 ] || fail "U2: assembled at $(cat $SYS/stripe_size)"
	mark
	readback $RK_DIR/g "at 4 KiB" && [ "$(mm)" = 0 ] &&
		pass "U2: restarted at 4 KiB: every block reads back, no CRC mismatch" ||
		fail "U2: at 4 KiB: $(mm) CRC mismatch(es)"
	check "at 4 KiB"
fi

# ---- U3/U4: heal each piece of a unit, and a unit straddling two region pages
unit $CU_SS || fail "U3: stripe_size $CU_SS refused after the restart"
# row 5, data column 1: pieces 0..3 of its first unit
base=$(( 5 * NDATA * CHUNK * 1024 + CHUNK * 1024 ))
for p in 0 1 2 3; do heal_case "U3.$p" $(( base + p * 4096 )); done
# member blocks 1020..1023 = member byte 4080 KiB = row 63, 48 KiB into the chunk
base=$(( 63 * NDATA * CHUNK * 1024 + 2 * CHUNK * 1024 + 48 * 1024 ))
heal_case "U4.2" $(( base + 2 * 4096 ))
heal_case "U4.0" $base

# ---- U5: a sub-unit write next to a rotted piece of the same member block
CASE=U5
base=$(( 9 * NDATA * CHUNK * 1024 + 3 * CHUNK * 1024 + 16 * 1024 ))
o=$(owner $(( base + 3 * 4096 ))); mem=${o% *}; y=${o#* }
rot $mem $y
evict || fail "U5: stripe_size toggle refused"
mark
head -c 4096 /dev/urandom > $RK_DIR/w4
dd if=$RK_DIR/w4 of=$MD bs=4096 seek=$(( base / 4096 )) oflag=direct conv=notrunc status=none
dd if=$RK_DIR/w4 of=$RK_DIR/g bs=4096 seek=$(( base / 4096 )) conv=notrunc status=none
dd if=$MD of=$RK_DIR/u bs=512 skip=$(( base / 512 + 1 )) count=31 iflag=direct status=none 2>/dev/null
readback $RK_DIR/g "sub-unit write + rotted piece" && pass "U5: a 4 KiB write beside a rotted piece lands; the unit reads back right"
[ "$(mm)" -ge 1 ] && pass "U5: the rotted piece is seen ($(mm))" || fail "U5: the rotted piece was not seen"
healed $mem $y $(( base + 3 * 4096 )) && pass "U5: the rotted piece is rewritten" || fail "U5: the rotted piece stays on member $mem"

# ---- U6: written at 4 KiB, checked at the unit
CASE=U6
unit 4096 || fail "U6: back to 4096 refused"
head -c 8M /dev/urandom > $RK_DIR/h
dd if=$RK_DIR/h of=$MD bs=4096 seek=$(( 2 * 1024 * 1024 / 4096 )) oflag=direct conv=notrunc status=none
dd if=$RK_DIR/h of=$RK_DIR/g bs=4096 seek=$(( 2 * 1024 * 1024 / 4096 )) conv=notrunc status=none
unit $CU_SS || fail "U6: stripe_size $CU_SS refused"
mark
check "written at 4 KiB, checked at $CU_SS"
readback $RK_DIR/g "at $CU_SS" && pass "U6: reads back right at $CU_SS"

# ---- U7: final restart: back at the unit kept
CASE=U7
if asm; then
	[ "$(cat $SYS/stripe_size)" = $CU_SS ] &&
		pass "U7: restarted at the unit kept ($CU_SS)" ||
		fail "U7: restarted at $(cat $SYS/stripe_size)"
	mark
	readback $RK_DIR/g "final, at $CU_SS" && pass "U7: final read at $CU_SS right"
	check "final, at $CU_SS"
fi
w=$(dmesg | grep -cE 'WARNING:|BUG:|Call Trace')
[ "$w" = 0 ] && pass "no kernel WARN/BUG" || fail "kernel WARN/BUG: $w"
echo "==== raidkm-test-csum-unit.sh: $PASS passed, $FAIL failed ===="
[ $FAIL = 0 ]
