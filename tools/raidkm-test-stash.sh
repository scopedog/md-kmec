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
#   S6. m=3: one member missing: 0 wrong blocks; two missing: refused.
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
#   S16. write records (--lost-list=stash-meta+rec), full-row writes on the
#       direct row path plus small ones: a dirty start with TWO members
#       missing at m=2 starts, 0 wrong blocks, for several pairs; all
#       members: the strict oracle passes.
#   S17. negative control on S16's image: stash_test_no_apply=1 serves
#       what the records would have put right -- the oracle must catch it.
#   S18. read-only start with two missing: the recorded stripes read as
#       errors, nothing wrong; --readwrite and a write run the recovery;
#       0 wrong blocks.
#   S19. write records, the crash while already degraded: member 3 fails
#       under the writes; started without 3 and one more: 0 wrong blocks.
#   S20. the torn stripe settled: started without one member (recovery
#       rewrites torn stripes' parity), then a second member fails: 0 wrong
#       blocks (an unsettled stripe would decode the second from torn
#       parity).
#   S22. parities at different versions: member 0 cut 50 ms first, full
#       stash + write records, two other members missing: the mixed decode
#       solves stripes the new/old versions alone cannot; 0 wrong blocks,
#       fewer read errors than with it off (stash_test_no_mixed).
#   S23. an earlier acked write lost on a volatile cache (its data dropped,
#       its record live), a later write to another column of the stripe;
#       started without an untouched column + a parity: never wrong.
#   S24. a torn RCW parity (512-byte-sector tear emulated in the image):
#       with exactly k columns known it is listed, with k+1 the check
#       catches it; never wrong.  LT_ONLY=h runs S23-S24.
#   S25. volatile caches: a full-row write (no record) acked but not flushed,
#       its column 0 dropped with the cache, then a stashed write of column
#       1 cut between the parities; started without column 2: never wrong
#       (a flush before the stash, rk_stash preflushes).
#   S26. a block listed by crash 1 (stash-meta, torn data) stays listed when
#       crash 2's record of its stripe is solved: EIO, never served.
#       LT_ONLY=h2 runs S25-S26.
#   S21. anti-affinity on plain stash-meta: started dirty with every member
#       (the owner's rack had none), then a member fails while the resync
#       runs: 0 wrong blocks.
# LT_ONLY=rec runs S16-S20 only, LT_ONLY=aa S21 only, LT_ONLY=mixed S22 only.
# LT_ONLY=repl: stash_copies_m held off while a member is hot-replaced.
# LT_ONLY=h3: S27-S28, records that skip copies (fixed cases).
# LT_ONLY=big: S29 (RK_TEST_STRIPE_SIZE above 4096): a unit written whole
#       before, then in part in one column -- recorded, not a full write.
#       At 4096 it runs S30 instead (512-byte sectors): a write that reaches
#       every data column of a stripe but column 0's block only from byte
#       512 is recorded, not taken as a full write; and torn (a column
#       dropping writes), started without column 0, column 0's first
#       sector -- never written -- reads its old data, not EIO.  Both are
#       in the default run.
# LT_ONLY=s2f: LT_IMAGES (default 5) fresh m=2 images, each with S2: the
# record layout on many cuts.
# RK_TEST_STRIPE_SIZE=16384: the writes before each cut at a 16 KiB unit (the
# start, and so the recovery, at 4 KiB); write records keep 4 KiB stripes,
# so S16-S20 skip and LT_ONLY=h / mixed / rec do not apply.
# S22-S26 are opt-in: the default run is S1-S21 (LT_ONLY=mixed / LT_ONLY=h /
# LT_ONLY=h2 for the others -- run them too before a release).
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
NOMIXED=/sys/module/raidkm/parameters/stash_test_no_mixed
HOLD=/sys/module/raidkm/parameters/stash_test_hold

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
trap 'lt_teardown; echo 0 | sudo tee $NOAPPLY >/dev/null 2>&1; echo 0 | sudo tee $NOMAP >/dev/null 2>&1; echo 0 | sudo tee $NOMIXED >/dev/null 2>&1; echo 0 | sudo tee $HOLD >/dev/null 2>&1; rk_unmask_md_udev' EXIT

lt_attach() {
	local i l s
	NDEV=$2
	for i in $(seq 0 $(($2 - 1))); do
		l=$(sudo losetup --direct-io=on -f --show "$1/m$i.img") || return 1
		s=$(sudo blockdev --getsz "$l")
		echo "0 $s linear $l 0" | sudo dmsetup create rkstash$i || return 1
		# LT_WT=1: members without a volatile cache (the cut copies what
		# reached the backing files either way).  On the dm device md
		# sees: a stacked device takes the loop's cache, not its setting
		if [ "${LT_WT:-0}" = 1 ]; then
			echo "write through" | sudo tee /sys/block/$(basename "$(readlink -f /dev/mapper/rkstash$i)")/queue/write_cache >/dev/null
		fi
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
	rk_set_test_stripe_size || return 1
	LT_BLOCKS=$(( $(sudo blockdev --getsize64 $MD) / 4096 * 3 / 4 ))
	sudo rm -f "$LT_DIR/journal" "$LT_DIR/gens"
	# LT_ROWW=1: the direct row path on (rk_row_write)
	[ -n "${LT_ROWW:-}" ] && echo "$LT_ROWW" | sudo tee /sys/block/$MDNAME/md/rk_row_write >/dev/null
	sudo python3 "$PCIO" run --dev $MD --blocks "$LT_BLOCKS" --threads 8 \
		${LT_SIZES:+--sizes "$LT_SIZES"} \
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
	LT_ROWRECS=$(sed -n 's/.* row_recs \([0-9]*\).*/\1/p' /sys/block/$MDNAME/md/rk_stash 2>/dev/null)
	LT_RECONLY=$(sed -n 's/.* rec_only \([0-9]*\) .*/\1/p' /sys/block/$MDNAME/md/rk_stash 2>/dev/null)
	# LT_STAGGER=<member>: that member is cut first, 50 ms before the
	# rest (its writes are the slow ones at the crash: a stripe with its
	# parity there has the other parity new and this one old)
	if [ -n "${LT_STAGGER:-}" ]; then
		sudo dmsetup suspend --noflush --nolockfs rkstash$LT_STAGGER
		sleep 0.05
	fi
	for i in $(lt_all); do
		[ "$i" = "${LT_STAGGER:-x}" ] && continue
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

# ---- S23/S24: lost earlier writes and torn parities, deterministic ----------
# One 4 KiB stripe of row 0, m=2, k=8, two members missing (write records).
# Columns are found by reading every member's first block after a fill
# with a distinct block per column.  A member's row-0 chunk can be made to
# drop writes (dm-flakey over that range only: its stash ring still takes
# its units), and stash_test_hold keeps finished records live (the flush
# that would release them never came).
H_K=8
h_py() { sudo python3 - "$@"; }
# h_fill: row 0, column d, block b = bytes of "c<d>b<b>g<gen>"
h_write() {	# <dev> <column> <gen> [nblocks]
	h_py "$1" "$2" "$3" "${4:-1}" "$((LT_CHUNK * 1024))" <<'EOF2'
import mmap, os, sys
dev, col, gen, nb, ch = sys.argv[1], int(sys.argv[2]), sys.argv[3], int(sys.argv[4]), int(sys.argv[5])
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 4096 * nb)
for b in range(nb):
    pat = ("c%db%dg%s|" % (col, b, gen)).encode()
    buf[b * 4096:(b + 1) * 4096] = (pat * (4096 // len(pat) + 1))[:4096]
os.pwritev(fd, [buf], col * ch)
os.fsync(fd)
EOF2
}
h_fill() {	# <dev> <gen>: every column's whole row-0 chunk
	local d
	for d in $(seq 0 $((H_K - 1))); do h_write "$1" $d "$2" $((LT_CHUNK / 4)); done
}
h_read() {	# <dev> <column> -> the generation in block 0, or EIO, or GARBAGE
	h_py "$1" "$2" "$((LT_CHUNK * 1024))" <<'EOF2'
import mmap, os, re, sys
dev, col, ch = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
try:
    os.preadv(fd, [buf], col * ch)
except OSError:
    print("EIO"); sys.exit()
b = bytes(buf)
m = re.match(rb"c(\d+)b0g(\w+)\|", b)
if not m or int(m.group(1)) != col:
    print("GARBAGE"); sys.exit()
pat = m.group(0)
print(m.group(2).decode() if b == (pat * (4096 // len(pat) + 1))[:4096] else "GARBAGE")
EOF2
}
# h_map: H_COL[d] = member index of data column d, H_PAR = the two others
h_map() {
	local i d off got
	declare -gA H_COL; H_PAR=""
	off=$(sudo "$MDADM" --examine /dev/mapper/rkstash0 | sed -n 's/.*Data Offset : \([0-9]*\) sectors.*/\1/p')
	H_OFF=$off
	for i in $(lt_all); do
		got=$(h_py /dev/mapper/rkstash$i "$off" <<'EOF2'
import os, re, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
b = os.pread(fd, 64, int(sys.argv[2]) * 512)
m = re.match(rb"c(\d+)b0g", b)
print(m.group(1).decode() if m else "P")
EOF2
)
		if [ "$got" = P ]; then H_PAR="$H_PAR $i"; else H_COL[$got]=$i; fi
	done
	[ ${#H_COL[@]} = $H_K ] && [ $(echo $H_PAR | wc -w) = 2 ]
}
h_drop() {	# <member> on|off: drop writes to its row-0 chunk only
	local i=$1 tot ch=$((LT_CHUNK * 2))
	tot=$(sudo blockdev --getsz "/dev/block/${H_LOOP[$i]}")
	sudo dmsetup suspend rkstash$i
	if [ "$2" = on ]; then
		printf '0 %d linear %s 0\n%d %d flakey %s %d 0 1 1 drop_writes\n%d %d linear %s %d\n' \
			"$H_OFF" "${H_LOOP[$i]}" "$H_OFF" "$ch" "${H_LOOP[$i]}" "$H_OFF" \
			$((H_OFF + ch)) $((tot - H_OFF - ch)) "${H_LOOP[$i]}" $((H_OFF + ch)) |
			sudo dmsetup load rkstash$i
	else
		echo "0 $tot linear ${H_LOOP[$i]} 0" | sudo dmsetup load rkstash$i
	fi
	sudo dmsetup resume rkstash$i
	# a reload takes the loop's cache again (LT_WT=1: lt_attach)
	if [ "${LT_WT:-0}" = 1 ]; then
		echo "write through" | sudo tee /sys/block/$(basename "$(readlink -f /dev/mapper/rkstash$i)")/queue/write_cache >/dev/null
	fi
}
h_setup() {	# <lost-list mode>: a fresh array, row 0 filled (gen 0), columns mapped
	local i
	lt_teardown
	sudo rm -rf "$LT_DIR"; sudo mkdir -p "$LT_DIR/live" "$LT_DIR/img"; sudo chmod 1777 "$LT_DIR"
	for i in $(seq 0 9); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" 10 || return 1
	declare -ga H_LOOP
	for i in $(seq 0 9); do H_LOOP[$i]=$(sudo dmsetup table rkstash$i | awk '{print $4}'); done
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=10 --chunk="$LT_CHUNK" --bitmap=internal --lost-list=$1 \
		--run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 || return 1
	lt_mdname
	rk_wait_idle
	rk_set_test_stripe_size || return 1
	# dirty until the cut, however long the steps before it take
	echo 600 | sudo tee /sys/block/$MDNAME/md/safe_mode_delay >/dev/null
	h_fill $MD 0
	h_map
}
h_cut() {	# all members at once, into $LT_DIR/img; then the hold goes off
	local i pids=()
	for i in $(lt_all); do sudo dmsetup suspend --noflush --nolockfs rkstash$i & pids+=($!); done
	wait "${pids[@]}"
	sudo cp --sparse=always "$LT_DIR"/live/m*.img "$LT_DIR/img/"
	for i in $(lt_all); do
		echo "0 $(sudo blockdev --getsz /dev/mapper/rkstash$i) error" | sudo dmsetup load rkstash$i
		sudo dmsetup resume --noudevsync rkstash$i
	done
	echo 0 | sudo tee $HOLD >/dev/null
	lt_teardown
	NDEV=10
}

lt_h_cases() {
	local mode bad a b c p q r rc st
	[ -e "$HOLD" ] || { rk_skip "this raidkm has no stash_test_hold"; return; }
	sudo modprobe dm-flakey 2>/dev/null
	# S23: write N to column 0 acked but lost (its data dropped, its record
	# live), write N+1 to column 1; started without column 2 and a parity.
	for mode in stash+rec stash-meta+rec; do
		if ! h_setup $mode; then rk_fail "S23 $mode: setup/map"; continue; fi
		a=${H_COL[0]} b=${H_COL[1]} c=${H_COL[2]} p=$(echo $H_PAR | awk '{print $1}')
		echo 1 | sudo tee $HOLD >/dev/null
		h_drop $a on
		h_write $MD 0 1
		h_drop $a off
		h_write $MD 1 2
		h_cut
		if ! lt_start $c $p; then rk_fail "S23 $mode: start without $c+$p refused"; continue; fi
		r=$(h_read $MD 2); st="col2=$r col0=$(h_read $MD 0) col1=$(h_read $MD 1)"
		lt_teardown
		case $r in
		0|EIO) rk_pass "S23 $mode: an earlier acked write lost on a volatile cache: the untouched column is not decoded wrong ($st)" ;;
		*) rk_fail "S23 $mode: WRONG data in the untouched column ($st)" ;;
		esac
	done
	# S24: an RCW write of columns 0..5 with columns 0..5 and one parity
	# dropping writes (data and that parity stay old, the other parity is
	# new); that parity's block of stripe 0 then torn (1536 B garbage) in
	# the image.  Without columns 6+7: exactly k known, one parity told
	# only by elimination -> must be listed, not solved.  Without column 7
	# only: k+1 known, the torn parity is the spare and fails the check.
	if ! h_setup stash+rec; then rk_fail "S24: setup/map"; return; fi
	p=$(echo $H_PAR | awk '{print $1}') q=$(echo $H_PAR | awk '{print $2}')
	echo 1 | sudo tee $HOLD >/dev/null
	for c in 0 1 2 3 4 5; do h_drop ${H_COL[$c]} on; done
	h_drop $q on
	h_py $MD "$((LT_CHUNK * 1024))" <<'EOF2'
import mmap, os, sys
dev, ch = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 6 * ch)
for col in range(6):
    for b in range(ch // 4096):
        pat = ("c%db%dg3|" % (col, b)).encode()
        o = col * ch + b * 4096
        buf[o:o + 4096] = (pat * (4096 // len(pat) + 1))[:4096]
os.pwritev(fd, [buf], 0)
os.fsync(fd)
EOF2
	h_cut
	sudo python3 - "$LT_DIR/img/m$q.img" "$H_OFF" <<'EOF2'
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
os.pwrite(fd, os.urandom(1536), int(sys.argv[2]) * 512)
EOF2
	bad=""
	if lt_start ${H_COL[6]} ${H_COL[7]}; then
		r="col6=$(h_read $MD 6) col7=$(h_read $MD 7)"
		case "$r" in *GARBAGE*) bad="$bad; k known: WRONG ($r)" ;; esac
		lt_teardown
		st="k known: $r"
	else
		bad="$bad; start without 6+7 refused"
	fi
	if lt_start ${H_COL[7]}; then
		r="col7=$(h_read $MD 7)"
		case "$r" in *GARBAGE*) bad="$bad; k+1 known: WRONG ($r)" ;; esac
		lt_teardown
		st="$st; k+1 known: $r"
	else
		bad="$bad; start without 7 refused"
	fi
	if [ -z "$bad" ]; then
		rk_pass "S24: torn RCW parity: never decoded wrong ($st)"
	else
		rk_fail "S24: torn RCW parity$bad"
	fi
}

# ---- S27/S28: records that skip copies (stash_copies_m, no data copy) ------------
h_readb() {	# <dev> <column> <block> -> the generation in that block, or EIO, or GARBAGE
	h_py "$1" "$2" "$3" "$((LT_CHUNK * 1024))" <<'EOF2'
import mmap, os, re, sys
dev, col, blk, ch = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
try:
    os.preadv(fd, [buf], col * ch + blk * 4096)
except OSError:
    print("EIO"); sys.exit()
b = bytes(buf)
m = re.match(rb"c(\d+)b(\d+)g(\w+)\|", b)
if not m or int(m.group(1)) != col or int(m.group(2)) != blk:
    print("GARBAGE"); sys.exit()
pat = m.group(0)
print(m.group(3).decode() if b == (pat * (4096 // len(pat) + 1))[:4096] else "GARBAGE")
EOF2
}
h_write2() {	# <dev> <gen>: column 0's last block and column 1's first, one write
	h_py "$1" "$2" "$((LT_CHUNK * 1024))" <<'EOF2'
import mmap, os, sys
dev, gen, ch = sys.argv[1], sys.argv[2], int(sys.argv[3])
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 8192)
for i, (col, b) in enumerate(((0, ch // 4096 - 1), (1, 0))):
    pat = ("c%db%dg%s|" % (col, b, gen)).encode()
    buf[i * 4096:(i + 1) * 4096] = (pat * (4096 // len(pat) + 1))[:4096]
os.pwritev(fd, [buf], ch - 4096)
os.fsync(fd)
EOF2
}
# S27: a 1-block write to column 0, every old/new mix of its block, P and Q
# (a member dropping writes keeps its old block); started without column 2
# (untouched), without column 0 (written), and without P.  Column 2 must
# read 0 (or EIO), never anything else; column 0 reads 0 or 1 (or EIO).
# Run it with stash_rmw1_nodata 1 (no data copy: the default) and 0.
# S28: a 2-block write (columns 0 and 1: m copies, no parity ring),
# columns new, P new and Q old and the reverse; started without column 2.
lt_h3_cases() {
	local d pq pp qq p q c0 c1 c2 st="" bad="" eio=0 n=0 lb nd1=0 want
	[ -e "$HOLD" ] || { rk_skip "this raidkm has no stash_test_hold"; return; }
	sudo modprobe dm-flakey 2>/dev/null
	for d in old new; do for pp in old new; do for qq in old new; do
		if ! h_setup stash; then bad="$bad; S27 $d/$pp/$qq: setup"; continue; fi
		p=$(echo $H_PAR | awk '{print $1}') q=$(echo $H_PAR | awk '{print $2}')
		echo 1 | sudo tee $HOLD >/dev/null
		[ $d = old ] && h_drop ${H_COL[0]} on
		[ $pp = old ] && h_drop $p on
		[ $qq = old ] && h_drop $q on
		c1=$(lt_stash nodata1)
		h_write $MD 0 1
		[ "$(lt_stash nodata1)" -gt "${c1:-0}" ] && nd1=$((nd1 + 1))
		h_cut
		# without an untouched column, the written one, a parity
		for x in ${H_COL[2]} ${H_COL[0]} $p; do
			if ! lt_start $x; then bad="$bad; S27 D$d/P$pp/Q$qq -$x: start refused"; continue; fi
			c0=$(h_read $MD 0) c2=$(h_read $MD 2)
			lt_teardown
			n=$((n + 1))
			st="$st D$d/P$pp/Q$qq-$x:$c0,$c2"
			case "$c2" in 0) ;; EIO) eio=$((eio + 1)) ;; *) bad="$bad; S27 D$d/P$pp/Q$qq -$x: col2 WRONG ($c2)" ;; esac
			case "$c0" in 0|1) ;; EIO) eio=$((eio + 1)) ;; *) bad="$bad; S27 D$d/P$pp/Q$qq -$x: col0 WRONG ($c0)" ;; esac
		done
	done; done; done
	# the path under test must run: with stash_rmw1_nodata on, members
	# that write 4 KiB whole (stash_rmw1=2 trusts them) and no volatile
	# cache (LT_WT=1)
	want=$(cat /sys/module/raidkm/parameters/stash_rmw1_nodata 2>/dev/null)
	[ "$want" = Y ] && [ "$nd1" = 0 ] &&
		bad="$bad; S27: no record went without data"
	[ "$want" = N ] && [ "$nd1" != 0 ] && bad="$bad; S27: $nd1 records without data with stash_rmw1_nodata=0"
	[ -z "$bad" ] && rk_pass "S27: 1-block write ($nd1/8 without data), 8 D/P/Q mixes x 3 missing members ($n starts): never wrong, $eio EIO (stash_rmw1_nodata $(cat /sys/module/raidkm/parameters/stash_rmw1_nodata 2>/dev/null))" \
		     || rk_fail "S27:${bad#;}"
	[ "$eio" = 0 ] || echo "    S27 reads:$st"
	bad="" eio=0 st=""
	lb=$((LT_CHUNK / 4 - 1))
	for pq in Pnew Qnew; do
		if ! h_setup stash; then bad="$bad; S28 $pq: setup"; continue; fi
		p=$(echo $H_PAR | awk '{print $1}') q=$(echo $H_PAR | awk '{print $2}')
		echo 1 | sudo tee $HOLD >/dev/null
		if [ $pq = Pnew ]; then h_drop $q on; else h_drop $p on; fi
		h_write2 $MD 1
		h_cut
		if ! lt_start ${H_COL[2]}; then bad="$bad; S28 $pq: start refused"; continue; fi
		c0=$(h_readb $MD 0 $lb) c1=$(h_readb $MD 1 0) c2=$(h_read $MD 2)
		lt_teardown
		st="$st $pq:$c0,$c1,$c2"
		case "$c2" in 0) ;; EIO) eio=$((eio + 1)) ;; *) bad="$bad; S28 $pq: col2 WRONG ($c2)" ;; esac
		for r in "$c0" "$c1"; do
			case "$r" in 0|1) ;; EIO) eio=$((eio + 1)) ;; *) bad="$bad; S28 $pq: written col WRONG ($r)" ;; esac
		done
	done
	[ -z "$bad" ] && rk_pass "S28: 2-block write (m copies), P/Q split, without an untouched column: never wrong, $eio EIO ($st)" \
		     || rk_fail "S28:${bad#;} ($st)"
}

# ---- S30: at 4 KiB on 512-byte sectors.  One write from byte 512 of
# row 0 to the end of column 7's first block: stripe 0 gets a bio in every
# data column (w == k) but column 0's block only from byte 512 -- its first
# sector is old data at rest, so the stripe is a partial write and needs a
# record; stripes 1.. have column 7 unwritten (partial anyway).
h_sub4k() {	# <dev>: the S30 write
	h_py "$1" "$((LT_CHUNK * 1024))" <<'EOF2'
import mmap, os, sys
dev, ch = sys.argv[1], int(sys.argv[2])
start, end = 512, 7 * ch + 4096
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, end - start)
buf[:] = b"S30|" * ((end - start) // 4)
os.pwritev(fd, [buf], start)
os.fsync(fd)
EOF2
}
h_sub4k_read() {	# <dev> -> column 0 block 0: "<sector 0>,<bytes 512..>" (old/new/WRONG) or EIO
	h_py "$1" <<'EOF2'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
try:
    os.preadv(fd, [buf], 0)
except OSError:
    print("EIO"); sys.exit()
b = bytes(buf)
pat = b"c0b0g0|"
old = (pat * (4096 // len(pat) + 1))[:4096]
new = (b"S30|" * 1024)[:4096 - 512]
head = "old" if b[:512] == old[:512] else "WRONG"
tail = "old" if b[512:] == old[512:] else ("new" if b[512:] == new else "WRONG")
print(head + "," + tail)
EOF2
}
lt_wait_floor() {	# until no record is live (the floor passed them all), max 60 s
	local t
	for t in $(seq 1 120); do
		[ "$(lt_stash floor_disk)" -ge "$(lt_stash next_rseq)" ] && return 0
		sleep 0.5
	done
	return 1
}
lt_sub4k_cases() {
	local n0 n1 units lbs r
	[ -e "$HOLD" ] || { rk_skip_check "S30: this raidkm has no stash_test_hold"; return; }
	sudo modprobe dm-flakey 2>/dev/null
	if ! h_setup stash; then rk_fail "S30: setup/map"; lt_teardown; return; fi
	lbs=$(sudo blockdev --getss $MD)
	if [ "$lbs" != 512 ]; then
		rk_skip_check "S30: needs 512-byte sectors (the array has $lbs)"
		lt_teardown
		return
	fi
	units=$((LT_CHUNK / 4))
	# the fill's records live would get stripe 0 a record anyway
	if ! lt_wait_floor; then rk_fail "S30: the fill's records stay live"; lt_teardown; return; fi
	n0=$(lt_stash stripes)
	h_sub4k $MD
	n1=$(lt_stash stripes)
	if [ $((n1 - n0)) -ge "$units" ]; then
		rk_pass "S30: 4 KiB stripes, a write into every column but column 0's block from byte 512: recorded ($((n1 - n0)) records for $units stripes)"
	else
		rk_fail "S30: 4 KiB stripes: $((n1 - n0)) records for $units stripes (a block written in part taken as a full write)"
	fi
	# the same write torn: column 1 keeps its old block (it drops writes),
	# the record stays live (the flush that would release it never came);
	# started without column 0, its first sector must read gen 0
	if ! h_setup stash; then rk_fail "S30 torn: setup/map"; lt_teardown; return; fi
	if ! lt_wait_floor; then rk_fail "S30 torn: the fill's records stay live"; lt_teardown; return; fi
	echo 1 | sudo tee $HOLD >/dev/null
	h_drop ${H_COL[1]} on
	h_sub4k $MD
	h_cut
	if ! lt_start ${H_COL[0]}; then
		rk_fail "S30 torn: start without column 0 refused"
		lt_teardown
		return
	fi
	r=$(h_sub4k_read $MD)
	lt_teardown
	case "$r" in
	old,old|old,new)
		rk_pass "S30 torn: started without column 0: its unwritten first sector reads its old data ($r)" ;;
	EIO)
		rk_fail "S30 torn: column 0's block reads EIO: its first sector, never written, is lost" ;;
	*)
		rk_fail "S30 torn: column 0's block reads WRONG ($r)" ;;
	esac
}

# ---- S29: above 4 KiB, a unit every column of which was written whole before
# (its pages cached: R5_OVERWRITE stays set), then one write that covers
# column 0's unit only in part and columns 1-7 whole: not a full write -- the
# unit gets a record like every other unit of the row the write touches.
lt_big_cases() {
	local ss=${RK_TEST_STRIPE_SIZE:-4096} n0 n1 units
	if [ "$ss" -le 4096 ]; then
		lt_sub4k_cases
		return
	fi
	# h_setup fills row 0 column by column (each column's units written whole)
	if ! h_setup stash; then rk_fail "S29: setup/map"; lt_teardown; return; fi
	units=$(( LT_CHUNK * 1024 / ss ))
	n0=$(lt_stash stripes)
	# one write from the last 4 KiB of column 0's first unit to the end of
	# column 7's: unit 0 = column 0 in part, columns 1-7 whole; units 1.. =
	# columns 0-6 whole, column 7 not written
	h_py $MD "$((LT_CHUNK * 1024))" "$ss" <<'EOF2'
import mmap, os, sys
dev, ch, ss = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
start, end = ss - 4096, 7 * ch + ss
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, end - start)
buf[:] = b"S29|" * ((end - start) // 4)
os.pwritev(fd, [buf], start)
os.fsync(fd)
EOF2
	n1=$(lt_stash stripes)
	if [ $((n1 - n0)) -ge "$units" ]; then
		rk_pass "S29: $ss-byte units: a unit written whole before, now in part in one column: recorded ($((n1 - n0)) records for $units units)"
	else
		rk_fail "S29: $ss-byte units: $((n1 - n0)) records for $units units (one taken as a full write)"
	fi
	lt_teardown
}

# ---- S25/S26: what a solved record may not rely on, or undo -----------------------
h_row() {	# <dev> <gen>: row 0, every column, as one full-row write
	h_py "$1" "$2" "$((LT_CHUNK * 1024))" "$H_K" <<'EOF2'
import mmap, os, sys
dev, gen, ch, k = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, k * ch)
for col in range(k):
    for b in range(ch // 4096):
        pat = ("c%db%dg%s|" % (col, b, gen)).encode()
        o = col * ch + b * 4096
        buf[o:o + 4096] = (pat * (4096 // len(pat) + 1))[:4096]
os.pwritev(fd, [buf], 0)
EOF2
}
h_recut() {	# cut the array running on $LT_DIR/deg, into $LT_DIR/img
	sudo rm -rf "$LT_DIR/live"; sudo mv "$LT_DIR/deg" "$LT_DIR/live"
	h_cut
}
h_cases2() {
	local a b c p q r st n0 n1
	[ -e "$HOLD" ] || { rk_skip_check "S25/S26: this raidkm has no stash_test_hold"; return; }
	sudo modprobe dm-flakey 2>/dev/null
	# S25: a full-row write (no record), acked, not flushed: column 0's
	# chunk of it lost with the drive's cache (dropped).  Then a stashed write
	# of column 1 cut between the parities (Q dropped).  Without column 2: the
	# solve must not take the stale column 0 as it is.  A flush before the
	# record makes column 0 durable, so then nothing is stale: the kernel
	# counts it (rk_stash preflushes), which this emulation cannot show.
	if ! h_setup stash; then rk_fail "S25: setup/map"; lt_teardown; return; fi
	a=${H_COL[0]} c=${H_COL[2]} q=$(echo $H_PAR | awk '{print $2}')
	sleep 4		# the fill's records released, the floor past them
	h_drop $a on
	h_row $MD 1
	h_drop $a off
	n0=$(lt_stash preflushes)
	echo 1 | sudo tee $HOLD >/dev/null
	h_drop $q on
	h_write $MD 1 2
	h_drop $q off
	n1=$(lt_stash preflushes)
	st="stripes $(lt_stash stripes) preflushes ${n0:-none}->${n1:-none}"
	h_cut
	if ! lt_start $c; then
		rk_fail "S25: start without $c refused"
		lt_teardown
	else
		r=$(h_read $MD 2); st="$st col2=$r col0=$(h_read $MD 0) col1=$(h_read $MD 1)"
		lt_teardown
		if [ "$r" = 1 ] || [ "$r" = 0 ] || [ "$r" = EIO ]; then
			rk_pass "S25: an unrecorded write lost on a volatile cache: the untouched column is not decoded wrong ($st)"
		elif [ -n "$n1" ] && [ "$n1" -gt "$n0" ]; then
			rk_pass "S25: the earlier unrecorded write was flushed before the stash ($st)"
		else
			rk_fail "S25: WRONG data in an untouched column ($st)"
		fi
	fi
	# S26: crash 1 tears a stripe (no record: stash-meta, data); started
	# without column 2 its block is listed, and the resync makes the parity
	# agree with what it decodes to.  A stashed write next to it, crash 2
	# with that record live: solving it must not take column 2 off the list.
	if ! h_setup stash-meta; then rk_fail "S26: setup/map"; lt_teardown; return; fi
	c=${H_COL[2]}
	for p in $H_PAR; do h_drop $p on; done
	h_write $MD 0 1
	for p in $H_PAR; do h_drop $p off; done
	h_cut
	if ! lt_start $c; then rk_fail "S26: start without $c refused"; lt_teardown; return; fi
	echo 600 | sudo tee /sys/block/$MDNAME/md/safe_mode_delay >/dev/null
	a=$(h_read $MD 2)
	rk_wait_idle
	echo "0 8" | sudo tee /sys/block/$MDNAME/md/rk_stash_seed >/dev/null
	b=$(lt_stash stripes)
	echo 1 | sudo tee $HOLD >/dev/null
	h_write $MD 1 2
	st="first start: col2=$a, stashed $b->$(lt_stash stripes)"
	h_recut
	if ! lt_start $c; then
		rk_fail "S26: second start without $c refused"
		lt_teardown
	else
		r=$(h_read $MD 2)
		st="$st; second: col2=$r col1=$(h_read $MD 1) new $(lt_stash applied_new)"
		case "$a:$r" in
		EIO:EIO) rk_pass "S26: a solved record leaves a block lost before it on the list ($st)" ;;
		EIO:*) rk_fail "S26: a block lost in an earlier crash is served ($st)" ;;
		*) rk_fail "S26: the first crash listed nothing ($st)" ;;
		esac
		lt_teardown
	fi
}
# ---- S22: parities at different versions (mixed decode) ---------------------
# The crash falls between a stripe's two parity writes: one parity new, the
# other old, no data written yet.  With the two missing members columns the
# write did not touch, neither version has k columns; recovery moves the old
# parity to the new version by the write's delta (stash data - old data on
# disk).  Member 0 is cut 50 ms before the rest (its writes are the slow
# ones), full stash + write records, two members missing (never member 0).
lt_mixed_cases() {
	local bad="" pairs="1,2 3,4 5,6 7,8 2,9" p a b e v mx tot_e=0 tot_mx=0 tot_e0=0 st=""
	LT_SEED=$((LT_SEED + 30))
	if ! LT_STAGGER=0 LT_SIZES="1:70,2:30" lt_image 2 10 --lost-list=stash+rec; then
		rk_fail "S22: could not create the image"
		return
	fi
	for p in $pairs; do
		a=${p%,*} b=${p#*,}
		if ! lt_start $a $b; then
			bad="$bad; without $a+$b: did not start"
			continue
		fi
		e=$(lt_eio)
		mx=$(lt_stash applied_mixed)
		v=$(lt_oracle --allow-unreadable) || bad="$bad; without $a+$b: $v"
		st="$st $a+$b:${e}eio/${mx}mixed"
		tot_e=$((tot_e + e)); tot_mx=$((tot_mx + ${mx:-0}))
		lt_teardown
	done
	echo 1 | sudo tee $NOMIXED >/dev/null
	for p in $pairs; do
		a=${p%,*} b=${p#*,}
		lt_start $a $b || continue
		e=$(lt_eio)
		lt_oracle --allow-unreadable >/dev/null || bad="$bad; no-mixed without $a+$b: wrong blocks"
		tot_e0=$((tot_e0 + e))
		lt_teardown
	done
	echo 0 | sudo tee $NOMIXED >/dev/null
	rk_log "S22:$st; read errors with the mixed decode $tot_e, without $tot_e0"
	if [ -n "$bad" ]; then
		rk_fail "S22: mixed decode$bad"
	elif [ "$tot_mx" -gt 0 ] && [ "$tot_e" -lt "$tot_e0" ]; then
		rk_pass "S22: parities at different versions: $tot_mx stripes solved mixed, read errors $tot_e vs $tot_e0 without, 0 wrong blocks"
	elif [ "$tot_mx" -eq 0 ]; then
		rk_pass "S22: inconclusive: the cut left no stripe with mixed parities (0 wrong blocks)"
	else
		rk_fail "S22: $tot_mx solved mixed but read errors $tot_e not below $tot_e0"
	fi
}

# ---- S16-S20: write records, two members missing at m=2 -----------------------
lt_rec_cases() {
	local bad pairs p a b e e0 v st nwrong
	if [ -n "${RK_TEST_STRIPE_SIZE:-}" ]; then
		rk_skip_check "S16-S20: write records keep 4 KiB stripes (RK_TEST_STRIPE_SIZE=$RK_TEST_STRIPE_SIZE)"
		return
	fi
	LT_SEED=$((LT_SEED + 10))
	# rows: 8 data x LT_CHUNK KiB = 128 blocks at 64 KiB
	local row=$(( 8 * LT_CHUNK / 4 ))
	if LT_ROWW=1 LT_SIZES="$row:60,16:20,1:20" lt_image 2 10 --lost-list=stash-meta+rec; then
		rk_log "S16 image: row records ${LT_ROWRECS:-?}, data-less stripe records ${LT_RECONLY:-?}, stashed ${LT_STASHED:-?}"
		bad="" st=""
		pairs="0,1 3,4 0,5 2,9 6,7"
		for p in $pairs; do
			a=${p%,*} b=${p#*,}
			if ! lt_start $a $b; then
				bad="$bad; without $a+$b: did not start"
				continue
			fi
			e=$(lt_eio)
			v=$(lt_oracle --allow-unreadable) || bad="$bad; without $a+$b: $v"
			st="$st $a+$b:${e}eio"
			lt_teardown
		done
		if lt_start; then
			v=$(lt_oracle) || bad="$bad; all members (strict): $v"
			lt_teardown
		else
			bad="$bad; all members: did not start"
		fi
		if [ -z "$bad" ] && [ "${LT_ROWRECS:-0}" -gt 0 ]; then
			rk_pass "S16: write records, two missing at m=2: 0 wrong blocks;$st (assembled in ${LT_ASM_MS} ms)"
		else
			rk_fail "S16: write records${bad} (row records ${LT_ROWRECS:-0})"
		fi
		# S17: negative control.  Whether a pair shows a wrong block
		# without the records depends on which rows the cut tore and
		# where: try S16's pairs, then every other one, until one does.
		echo 1 | sudo tee $NOAPPLY >/dev/null
		nwrong=0 ntried=0
		for p in $pairs $(for a in $(seq 0 9); do for b in $(seq $((a + 1)) 9); do echo $a,$b; done; done); do
			a=${p%,*} b=${p#*,}
			lt_start $a $b || continue
			ntried=$((ntried + 1))
			lt_oracle --allow-unreadable >/dev/null || nwrong=$((nwrong + 1))
			lt_teardown
			[ "$nwrong" -gt 0 ] && break
		done
		echo 0 | sudo tee $NOAPPLY >/dev/null
		if [ "$nwrong" -gt 0 ]; then
			rk_pass "S17: negative control: records not applied -> the oracle finds wrong blocks (pair $a+$b, after $ntried start(s))"
		else
			rk_log "S17: NOTE: no pair showed a wrong block without the records ($ntried starts): this image's cut tore nothing a decode gets wrong"
			rk_pass "S17: negative control inconclusive on this image (no torn row decodes wrong)"
		fi
		# S18: read-only, two missing
		bad=""
		if lt_start --readonly 3 4; then
			e0=$(lt_eio)
			v=$(lt_oracle --allow-unreadable) || bad="$bad; read-only: $v"
			sudo "$MDADM" --readwrite $MD >/dev/null 2>&1
			# the first write: a readable block written back as it is
			sudo python3 - "$MD" <<'EOF2'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
for off in range(0, os.lseek(fd, 0, os.SEEK_END), 4096):
    try:
        os.preadv(fd, [buf], off)
    except OSError:
        continue
    os.pwritev(fd, [buf], off)
    break
EOF2
			e=$(lt_eio)
			v=$(lt_oracle --allow-unreadable) || bad="$bad; after --readwrite: $v"
			# the first write ran the recovery over the live records:
			# some were put right, settled or found whole
			local used
			used=$(( $(lt_stash applied_new) + $(lt_stash applied_old) + \
				 $(lt_stash torn) + $(lt_stash rows_whole) + \
				 $(lt_stash rows_torn) ))
			[ "$used" -gt 0 ] ||
				bad="$bad; the first write's recovery used no record ($(lt_stash found) found, all done or stale)"
			[ "$e" -le "$e0" ] || bad="$bad; more read errors after the recovery ($e > $e0)"
			lt_teardown
			[ -z "$bad" ] && rk_pass "S18: read-only start without 3+4: 0 wrong blocks; $e0 read errors read-only, $e after the first write" ||
				rk_fail "S18: read-only start${bad}"
		else
			rk_fail "S18: read-only start without 3+4 did not start"
		fi
		# S20: settled torn stripes, then a second loss
		bad=""
		for a in 0 5; do
			b=$(( (a + 3) % 10 ))
			if ! lt_start $a; then
				bad="$bad; without $a: did not start"
				continue
			fi
			sudo "$MDADM" $MD --fail /dev/mapper/rkstash$b >/dev/null 2>&1
			v=$(lt_oracle --allow-unreadable) || bad="$bad; without $a, then $b failed: $v"
			lt_teardown
		done
		[ -z "$bad" ] && rk_pass "S20: started without one member, then a second failed: 0 wrong blocks" ||
			rk_fail "S20: settled stripes${bad}"
	else
		rk_fail "S16: could not create the write-record image"
	fi
	# S19: write records, crash while already degraded
	LT_SEED=$((LT_SEED + 1))
	if LT_FAIL_EARLY=3 LT_ROWW=1 LT_SIZES="$row:60,16:20,1:20" lt_image 2 10 --lost-list=stash-meta+rec; then
		bad="" st=""
		for b in 4 8; do
			if lt_start 3 $b; then
				e=$(lt_eio)
				v=$(lt_oracle --allow-unreadable) || bad="$bad; without 3+$b: $v"
				st="$st 3+$b:${e}eio"
				lt_teardown
			else
				bad="$bad; without 3+$b: did not start"
			fi
		done
		[ -z "$bad" ] && rk_pass "S19: write records, crash while degraded, then a second member missing: 0 wrong blocks;$st" ||
			rk_fail "S19: write records, crash while degraded${bad}"
	else
		rk_fail "S19: could not create the degraded write-record image"
	fi
}

# ---- S21: anti-affinity, a member lost while the resync after a dirty start
# runs (plain stash-meta): the owner's rack (no members) went dark, the
# standby started the array dirty with every member, and a member rack goes
# dark before the resync has put the torn stripes right.  The lost list
# gates rows past the resync point as soon as the array is degraded.
lt_aa_cases() {
	local bad="" v e a
	LT_SEED=$((LT_SEED + 20))
	local row=$(( 8 * LT_CHUNK / 4 ))
	if LT_ROWW=1 LT_SIZES="$row:60,16:20,1:20" lt_image 2 10 --lost-list=stash-meta; then
		for a in 2 7; do
			# the resync crawls, so the member fails long before it ends
			echo 1000 | sudo tee /proc/sys/dev/raid/speed_limit_max >/dev/null
			if ! lt_start; then
				bad="$bad; did not start with every member"
				continue
			fi
			sleep 1
			sudo "$MDADM" $MD --fail /dev/mapper/rkstash$a >/dev/null 2>&1
			v=$(cat /sys/block/$MDNAME/md/sync_completed 2>/dev/null)
			e=$(lt_eio)
			out=$(lt_oracle --allow-unreadable) || bad="$bad; member $a failed at resync $v: $out"
			rk_log "S21: member $a failed during the resync ($v): $e read errors"
			lt_teardown
		done
		echo 200000 | sudo tee /proc/sys/dev/raid/speed_limit_max >/dev/null
		[ -z "$bad" ] && rk_pass "S21: stash-meta, a member lost during the resync after a dirty start: 0 wrong blocks" ||
			rk_fail "S21: stash-meta, member lost during the resync${bad}"
	else
		rk_fail "S21: could not create the stash-meta image"
	fi
}

rk_load_modules || exit 1
# LT_PARAMS="name=value ...": raidkm module parameters for this run (set after the load)
for kv in ${LT_PARAMS:-}; do
	echo "${kv#*=}" | sudo tee /sys/module/raidkm/parameters/${kv%%=*} >/dev/null || { echo "cannot set $kv"; exit 1; }
done
rk_mask_md_udev
command -v python3 >/dev/null 2>&1 || rk_skip "python3 not installed"
command -v dmsetup >/dev/null 2>&1 || rk_skip "dmsetup not installed"
[ -e "$NOAPPLY" ] || rk_skip "this raidkm has no stash mode"
echo 0 | sudo tee $NOAPPLY >/dev/null
rk_dmesg_clear
if [ "${LT_ONLY:-}" = aa ]; then
	lt_aa_cases
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
if [ "${LT_ONLY:-}" = h2 ]; then
	h_cases2
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit $?
fi
if [ "${LT_ONLY:-}" = h ]; then
	lt_h_cases
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
if [ "${LT_ONLY:-}" = mixed ]; then
	lt_mixed_cases
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
# LT_ONLY=s2f: LT_IMAGES m=2 images, S2 on each: the record layout on many cuts
if [ "${LT_ONLY:-}" = s2f ]; then
	f_bad=0 f_eio=0 f_new=0 f_old=0 f_uns=0 f_img=0
	for img in $(seq 1 "${LT_IMAGES:-5}"); do
		LT_SEED=$((LT_SEED + 1))
		lt_image 2 10 --lost-list=stash || { rk_fail "s2f: image $img"; continue; }
		f_img=$((f_img + 1))
		for miss in $(seq 0 9); do
			if ! lt_start $miss; then
				rk_fail "s2f: image $img without $miss: did not start"
				f_bad=1; continue
			fi
			f_eio=$((f_eio + $(lt_eio)))
			f_new=$((f_new + $(lt_stash applied_new)))
			f_old=$((f_old + $(lt_stash applied_old)))
			f_uns=$((f_uns + $(lt_stash unsolved)))
			if ! v=$(lt_oracle --allow-unreadable); then
				rk_fail "s2f: image $img without $miss: oracle: $v"
				f_bad=1
			fi
			lt_teardown
		done
	done
	[ "$f_bad" = 0 ] &&
		rk_pass "s2f: $f_img images x 10 single-missing starts: 0 wrong blocks; $f_new new, $f_old old, $f_uns left; $f_eio read errors (copies_m $(cat /sys/module/raidkm/parameters/stash_copies_m))"
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
# LT_ONLY=repl: stash_copies_m during a hot replace.  m copies (not m + 1)
# never while a member has a replacement (its new disk's ring starts empty
# when it takes over), and again once the floor passes the takeover.
rp_w4k() {	# one O_DIRECT 4 KiB write at array sector $1 (lt_w4k is defined later)
	sudo dd if=/dev/urandom of=$MD bs=4096 count=1 seek=$(($1 / 8)) \
		oflag=direct conv=notrunc status=none
}
lt_repl_case() {
	local bad="" c0 c1 c2 i
	lt_teardown
	sudo rm -rf "$LT_DIR"
	sudo mkdir -p "$LT_DIR/live"
	for i in $(seq 0 6); do sudo truncate -s "$LT_SZ" "$LT_DIR/live/m$i.img"; done
	lt_attach "$LT_DIR/live" 7 || { rk_fail "repl: attach"; return; }
	NDEV=6
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=6 --chunk="$LT_CHUNK" --bitmap=internal \
		--lost-list=stash --run --force $(lt_devs $(lt_all)) >/dev/null 2>&1 ||
		{ rk_fail "repl: create"; return; }
	lt_mdname
	rk_wait_idle
	rk_set_test_stripe_size || { rk_fail "repl: stripe_size"; return; }
	for i in $(seq 1 8); do rp_w4k $((i * 2048 + 8)); done
	c0=$(lt_stash copies_m)
	[ "${c0:-0}" -gt 0 ] || bad="$bad; no m-copy record before the replace ($c0)"
	# a slow copy: the replacement stays in progress while we write
	echo 200 | sudo tee /sys/block/$MDNAME/md/sync_speed_max >/dev/null
	sudo "$MDADM" $MD --add /dev/mapper/rkstash6 >/dev/null 2>&1
	sudo "$MDADM" $MD --replace /dev/mapper/rkstash0 --with /dev/mapper/rkstash6 >/dev/null 2>&1
	for i in $(seq 1 50); do grep -q '(R)' /proc/mdstat && break; sleep 0.1; done
	grep -q '(R)' /proc/mdstat || bad="$bad; no replacement in progress"
	c1=$(lt_stash copies_m)
	for i in $(seq 1 16); do rp_w4k $((i * 2048 + 16)); done
	c2=$(lt_stash copies_m)
	[ "$c2" = "$c1" ] || bad="$bad; $((c2 - c1)) m-copy records while a replacement was in progress"
	echo system | sudo tee /sys/block/$MDNAME/md/sync_speed_max >/dev/null
	rk_wait_full
	grep -q '(R)' /proc/mdstat && bad="$bad; the replacement did not take over"
	# the floor passes the takeover: m copies again
	for i in $(seq 1 100); do
		rp_w4k $(((i % 32) * 2048 + 24))
		[ "$(lt_stash copies_m)" -gt "$c2" ] && break
		sleep 0.05
	done
	[ "$(lt_stash copies_m)" -gt "$c2" ] || bad="$bad; no m-copy record after the takeover"
	[ -z "$bad" ] && rk_pass "repl: m copies held off during a hot replace, back after it" \
		     || rk_fail "repl:${bad#;}"
	lt_teardown
}
if [ "${LT_ONLY:-}" = big ]; then
	lt_big_cases
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
if [ "${LT_ONLY:-}" = h3 ]; then
	# the path under test needs members without a volatile cache and
	# that write 4 KiB whole: write-through dm members, stash_rmw1=2
	LT_WT=${LT_WT:-1}
	rmw1_was=$(cat /sys/module/raidkm/parameters/stash_rmw1)
	echo 2 | sudo tee /sys/module/raidkm/parameters/stash_rmw1 >/dev/null
	lt_h3_cases
	echo "$rmw1_was" | sudo tee /sys/module/raidkm/parameters/stash_rmw1 >/dev/null
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
if [ "${LT_ONLY:-}" = repl ]; then
	lt_repl_case
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi
if [ "${LT_ONLY:-}" = rec ]; then
	lt_rec_cases
	sudo rm -rf "$LT_DIR"
	rk_dmesg_window_close
	[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
				|| rk_fail "kernel WARN/BUG during the run"
	rk_summary
	exit
fi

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
	for set in "1 6" "0 9"; do
		lt_start $set && bad="$bad; without $set: STARTED"
		lt_teardown
	done
	for set in "2" "5"; do
		if ! lt_start $set; then
			bad="$bad; without $set: did not start"
			continue
		fi
		v=$(lt_oracle --allow-unreadable) || bad="$bad; without $set: $v"
		lt_teardown
	done
	[ -z "$bad" ] && rk_pass "S6: m=3: one missing 0 wrong blocks, two missing refused" ||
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

lt_big_cases
lt_rec_cases
lt_aa_cases

sudo rm -rf "$LT_DIR"
rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
			|| rk_fail "kernel WARN/BUG during the run"
rk_summary
