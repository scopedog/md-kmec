#!/bin/bash
# raidkm: native snapshots on an array with a lost list (--lost-list,
# =stash, =stash-meta, with --snapshots).
#
# Per mode, 4+2, the origin written whole, snapshot s1, random writes (each
# first one to a row a copy-on-write), a power cut (every member suspended
# together, copied), some parity blocks made stale on top so that blocks are
# listed whatever was in flight:
#   L1. mdadm takes the pair, and the array comes back with both.
#   L2. started without a member: s1 has no wrong block.
#   L3. a new snapshot s2 reads as the origin does, read errors included.
#   L4. random writes (512 B to a row) copy rows with listed blocks: the
#       origin then has exactly what was written, an unreadable block stays
#       one until it is written whole, no other block becomes one; s2 does
#       not change.
#   L5. the same after a stop and assemble (the copies' entries are on disk).
#   L6. the same after the member is rebuilt and another one fails; a check
#       finds no mismatch.
#   L7. destroying s2 takes the entries of its rows off the list.
# Then, on the plain lost list:
#   L10. the member that dropped out comes back (re-add): the snapshot's blocks
#       are restored from it, the copies' entries stay errors, nothing is wrong.
#   L11. a snapshot is destroyed, its rows are written again at once and the
#       power is cut; then that member comes back: nothing old returns.
#   L12. a move only one member has the record of (a cut while it was written)
#       is replayed, the row is written again, the power is cut and that member
#       is lost: the write is there.  Also without a lost list (a forced
#       start: md_mod.start_dirty_degraded).
#   L13. assembled read-only after a cut: no member is written.
#   L15. cuts with nothing damaged on top: every write acknowledged before one
#       is there, with every member and without one.
#   L14. without a lost list: a snapshot is destroyed, its rows are used again,
#       the power is cut and a disk is replaced: the new one gets those rows
#       (the replay had them as unwritten, which a rebuild skips).
#   L8. a write put aside for a row check while a snapshot is made: the
#       snapshot has the old block; negative control (snap_test_no_unmap).
# And with stash-meta:
#   L9. a copy of a row the metadata-row map marks is marked too, one of an
#       unmarked row is not; rk_stash_seed marks a moved row where it is.
# Needs ~1.2 GB in LS_DIR.  LS_MODES="list stash stash-meta" picks modes,
# LS_ONLY=l14 one single case.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

LS_DIR="${LS_DIR:-/var/tmp/raidkm-lost-snap}"
LS_MODES="${LS_MODES:-list stash stash-meta}"
LS_SEED="${LS_SEED:-$(date +%s)}"
LS_CUT="${LS_CUT:-3}"
MD=/dev/md172
SYS=/sys/block/md172/md
P=/sys/module/raidkm/parameters
SDD=/sys/module/md_mod/parameters/start_dirty_degraded
N=6 CH=64 ROWB=64		# members, chunk KiB, 4 KiB blocks per row
WROWS=300			# rows the writes go to (the reserve holds them)

ls_teardown() {
	local i
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo udevadm settle 2>/dev/null
	for i in $(seq 0 $((N - 1))); do
		sudo dmsetup remove --retry rkls$i >/dev/null 2>&1
	done
	for i in $(sudo losetup -a | grep "$LS_DIR/" | cut -d: -f1); do
		sudo losetup -d "$i"
	done
}
trap 'ls_teardown; sudo rm -rf "$LS_DIR"; rk_unmask_md_udev' EXIT

# 512-byte sectors on any disk: newer kernels give a direct-io loop file its
# disk's, and L4 writes 512 bytes
ls_attach() {	# <dir>
	local i l
	for i in $(seq 0 $((N - 1))); do
		l=$(sudo losetup --direct-io=on -b 512 -f --show "$1/m$i") || return 1
		echo "0 $(sudo blockdev --getsz "$l") linear $l 0" |
			sudo dmsetup create rkls$i || return 1
	done
}
ls_devs() { local i; for i in $(seq 0 $((N - 1))); do [ "$i" = "${1:-}" ] || echo -n "/dev/mapper/rkls$i "; done; }
snapv() { sudo awk -v k="$1" '$1 == k {print $2}' $SYS/rk_snap; }
lostv() { sudo awk -v k="$1" '$1 == k {print $2}' $SYS/rk_lost; }
dev_of() { sudo awk -v n="name=$1" '$1 == "snap" && $2 == n {sub("dev=", "", $5); print $5}' $SYS/rk_snap; }
snapcmd() { echo "$*" | sudo tee $SYS/rk_snap >/dev/null; }

sudo rm -rf "$LS_DIR"
sudo mkdir -p "$LS_DIR" && sudo chmod 1777 "$LS_DIR"
cat > "$LS_DIR/io.py" <<'EOP'
import hashlib, mmap, os, random, sys, threading
B = 4096
H = lambda d: hashlib.blake2b(d, digest_size=8).digest()
E = b"UNREADBL"
cmd, dev = sys.argv[1], sys.argv[2]

def scan(dev):
    fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
    n = os.lseek(fd, 0, os.SEEK_END) // B
    out = [None] * n
    def part(t, T):
        big, one = mmap.mmap(-1, 64 * B), mmap.mmap(-1, B)
        for r in range(t, (n + 63) // 64, T):
            a, z = r * 64, min(n, r * 64 + 64)
            try:
                if os.preadv(fd, [memoryview(big)[:(z - a) * B]], a * B) != (z - a) * B:
                    raise OSError
                for i in range(a, z):
                    out[i] = H(big[(i - a) * B:(i - a + 1) * B])
            except OSError:
                for i in range(a, z):
                    try:
                        os.preadv(fd, [one], i * B)
                        out[i] = H(one[:])
                    except OSError:
                        out[i] = E
    ts = [threading.Thread(target=part, args=(t, 8)) for t in range(8)]
    [t.start() for t in ts]; [t.join() for t in ts]
    os.close(fd)
    return out
save = lambda p, l: open(p, "wb").write(b"".join(l))
def load(p):
    d = open(p, "rb").read()
    return [d[i:i + 8] for i in range(0, len(d), 8)]

if cmd == "scan":		# dev out
    l = scan(dev); save(sys.argv[3], l); print("eio %d" % l.count(E))
elif cmd == "cmp":		# dev expected: wrong / error where there was none / readable again
    l, x = scan(dev), load(sys.argv[3])
    w = [i for i in range(len(x)) if l[i] != x[i] and E not in (l[i], x[i])]
    e = sum(l[i] == E and x[i] != E for i in range(len(x)))
    g = sum(l[i] != E and x[i] == E for i in range(len(x)))
    print("wrong %d new-errors %d readable-again %d errors %d%s" %
          (len(w), e, g, l.count(E), " first %d" % w[0] if w else ""))
elif cmd == "round":		# dev rows rk_snap in out: twice a snapshot, every row whole, destroyed
    rows, l = int(sys.argv[3]), load(sys.argv[5]); RB = 64 * B
    fd = os.open(dev, os.O_WRONLY | os.O_DIRECT)
    for x in ("s3", "s4"):
        with open(sys.argv[4], "w") as f: f.write("create %s" % x)
        def part(t):
            m = mmap.mmap(-1, RB)
            for r in range(t, rows, 8):
                m[:] = os.urandom(RB); os.pwritev(fd, [m], r * RB)
                for i in range(64): l[r * 64 + i] = H(m[i * B:(i + 1) * B])
        ts = [threading.Thread(target=part, args=(t,)) for t in range(8)]
        [t.start() for t in ts]; [t.join() for t in ts]
        with open(sys.argv[4], "w") as f: f.write("destroy %s" % x)
    save(sys.argv[6], l)
elif cmd == "onlyon":		# dir members keep seq: that journal page on one member only
    n, keep, seq = map(int, sys.argv[3:6]); d = open("%s/m%d" % (dev, keep), "rb").read()
    k = seq.to_bytes(8, "little")
    at = [o for o in range(0, len(d), B) if d[o:o + 8] == k and d[o + B - 12:o + B - 4] == k]
    w = 0
    for i in range(n):
        if i != keep and len(at) == 1:
            with open("%s/m%d" % (dev, i), "r+b") as f: f.seek(at[0]); f.write(bytes(B)); w += 1
    print("wiped %d" % w if len(at) == 1 else "the record is there %d times" % len(at))
elif cmd == "back":		# dev o t torn: what was readable (o) is as it was, the rest as t
    l, o, t = scan(dev), load(sys.argv[3]), load(sys.argv[4])
    fl = set()		# in flight at the cut: the old and the new are both right
    for x in open(sys.argv[5]).read().splitlines():
        if x: b, n = map(int, x.split()[:2]); fl |= set(range(b, b + n))
    print("wrong %d errors %d restored %d other-than-t %d not-in-flight %d" % (
        sum(l[i] != (o[i] if o[i] != E else t[i]) for i in range(len(o))), l.count(E), o.count(E),
        sum(o[i] not in (E, t[i]) for i in range(len(o))),
        sum(o[i] not in (E, t[i]) and i not in fl for i in range(len(o)))))
elif cmd == "fill":
    fd = os.open(dev, os.O_WRONLY | os.O_DIRECT)
    n = os.lseek(fd, 0, os.SEEK_END); m = mmap.mmap(-1, 1 << 20)
    for o in range(0, n, 1 << 20):
        m[:] = os.urandom(1 << 20)
        os.pwritev(fd, [memoryview(m)[:min(1 << 20, n - o)]], o)
    os.fsync(fd)
elif cmd == "acked":		# torn scan: every write acknowledged before the cut is there
    x, l = load(dev + ".acked"), load(sys.argv[3]); fl, late = set(), set()
    for y in open(dev).read().splitlines():
        if y:
            b, n = map(int, y.split()[:2]); (late if "late" in y else fl).update(range(b, b + n))
    d = [i for i in range(len(x)) if l[i] not in (E, x[i])]
    w = [i for i in d if i not in fl and i not in late]
    print("wrong %d errors %d (in flight at the cut: %d of %d other, done after it began: %d of %d)%s" % (
        len(w), l.count(E), sum(i in fl for i in d), len(fl), sum(i in late for i in d), len(late),
        " first %d" % w[0] if w else ""))
elif cmd in ("storm", "churn"):	# storm dev rows seed torn in | churn dev rows seed in out nops
    rows, seed = int(sys.argv[3]), int(sys.argv[4]); T = 8; RB = 64
    fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
    model = load(sys.argv[5]) if cmd == "churn" else None
    nops = int(sys.argv[7]) // T if cmd == "churn" else 1 << 40
    bad, torn = [], []
    acked = load(sys.argv[6]) if cmd == "storm" else None
    def run(t):
        rnd = random.Random(seed * 100 + t); lo, hi = rows * t // T, rows * (t + 1) // T
        m = mmap.mmap(-1, RB * B); one = mmap.mmap(-1, B)
        for op in range(nops):
            r = rnd.randrange(lo, hi); k = rnd.random()
            if model is not None and op < len(hot[t]):	# every row with an error first
                r, k = hot[t][op], rnd.choice((.1, .5, .5, .9))
            if k < .2 and model is not None:	# 512 B
                b = r * RB + rnd.randrange(RB); s = rnd.randrange(8) * 512
                try:
                    os.preadv(fd, [one], b * B); old = True
                except OSError:
                    old = False
                m[:512] = os.urandom(512)
                try:
                    os.pwritev(fd, [memoryview(m)[:512]], b * B + s)
                    if old:
                        one[s:s + 512] = m[:512]; model[b] = H(one[:])
                except OSError as e:
                    if old: bad.append((b, "512", e.errno))
                continue
            n = 1 if k < .8 else 16 if k < .95 else RB
            b = r * RB + (rnd.randrange(RB - n + 1) if n < RB else 0)
            m[:n * B] = os.urandom(n * B)
            try:
                os.pwritev(fd, [memoryview(m)[:n * B]], b * B)
                # done, but once the cut has begun maybe without a member
                if model is None:
                    if os.path.exists(sys.argv[5] + ".cut"):
                        torn.append("%d %d late" % (b, n))
                    else:
                        for i in range(n): acked[b + i] = H(m[i * B:(i + 1) * B])
            except OSError as e:
                if model is None:	# the cut: this one was in flight
                    torn.append("%d %d" % (b, n)); return
                bad.append((b, n, e.errno)); continue
            if model is not None:
                for i in range(n): model[b + i] = H(m[i * B:(i + 1) * B])
    if model is not None:
        hot = [sorted({i // RB for i in range(rows * RB) if model[i] == E and
                       rows * t // T <= i // RB < rows * (t + 1) // T}) for t in range(T)]
    ts = [threading.Thread(target=run, args=(t,)) for t in range(T)]
    [t.start() for t in ts]; [t.join() for t in ts]
    if model is None:
        open(sys.argv[5], "w").write("\n".join(torn) + "\n"); save(sys.argv[5] + ".acked", acked)
    if model is not None:
        os.fsync(fd); save(sys.argv[6], model)
        print("failed-writes %d%s" % (len(bad), " " + str(bad[:3]) if bad else ""))
EOP
io() { sudo python3 "$LS_DIR/io.py" "$@"; }

# stale parity: the P block (rotating: member n-1 - row % n) at one stripe of
# every 7th written row, in the images of <dir> -- those, and the rows of the
# reserve the origin's copies are in
ls_stale() {	# <dir> <data offset, sectors> <origin rows>
	local r
	for r in $(seq 2 7 $WROWS) $(seq $(($3 + 2)) 7 $(($3 + WROWS / 2))); do
		sudo dd if=/dev/urandom of="$1/m$((N - 1 - r % N))" bs=4096 count=1 \
			seek=$(($2 / 8 + r * CH / 4 + r % 16)) conv=notrunc status=none
	done
}

ls_create() {	# <mode>
	local i opt=--lost-list sz=72M
	case "$1" in
	list) ;;
	none) opt= ;;
	*) opt=--lost-list=$1; sz=${LS_STASH_SZ:-160M} ;;
	esac
	ls_teardown
	sudo rm -rf "$LS_DIR/live" "$LS_DIR/img" "$LS_DIR/deg"
	mkdir -p "$LS_DIR/live" "$LS_DIR/img"
	for i in $(seq 0 $((N - 1))); do truncate -s $sz "$LS_DIR/live/m$i"; done
	ls_attach "$LS_DIR/live" || return 1
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating \
		--raid-devices=$N --chunk=$CH --bitmap=internal $opt --snapshots=${LS_PCT:-45} \
		--run $(ls_devs) >"$LS_DIR/create.log" 2>&1 || { tail -2 "$LS_DIR/create.log"; return 1; }
	MDNAME=md172
	rk_wait_idle
	rk_set_test_stripe_size || return 1
	echo 600 | sudo tee $SYS/safe_mode_delay >/dev/null
	io fill $MD
}

ls_cut() {	# [dir the members are in] -> $LS_DIR/img; the array is gone after it
	local i pids=()
	: > "$LS_DIR/torn.cut"
	for i in $(seq 0 $((N - 1))); do
		sudo dmsetup suspend --noflush --nolockfs rkls$i & pids+=($!)
	done
	wait "${pids[@]}"
	sudo cp --sparse=always "$LS_DIR/${1:-live}"/m* "$LS_DIR/img/"
	for i in $(seq 0 $((N - 1))); do
		echo "0 $(sudo blockdev --getsz /dev/mapper/rkls$i) error" | sudo dmsetup load rkls$i
	done
	for i in $(seq 0 $((N - 1))); do sudo dmsetup resume --noudevsync rkls$i; done
	sudo udevadm settle 2>/dev/null
}

ls_start() {	# [missing] [forced]: a copy of the image, assembled without it
	ls_teardown
	sudo rm -rf "$LS_DIR/deg"; mkdir -p "$LS_DIR/deg"
	sudo cp --sparse=always "$LS_DIR"/img/m* "$LS_DIR/deg/"
	ls_attach "$LS_DIR/deg" || return 1
	[ -n "${2:-}" ] && echo 1 | sudo tee $SDD >/dev/null
	sudo "$MDADM" --assemble --run $MD $(ls_devs "${1:-}") >/dev/null 2>&1
	echo 0 | sudo tee $SDD >/dev/null
	grep -q "^md172 : active" /proc/mdstat
}

ls_idle() { local i; for i in $(seq 1 600); do [ "$(cat $SYS/sync_action)" = idle ] && return; sleep .1; done; }

ls_mode() {	# <mode>
	local t="[$1]" off o miss=2 v w c c2 wl exact="wrong 0 new-errors 0 readable-again 0"
	if ! ls_create "$1"; then rk_fail "L1 $t: create: $(tail -1 "$LS_DIR/create.log")"; return; fi
	snapcmd create s1; sudo udevadm settle
	io scan "$(dev_of s1)" "$LS_DIR/s1" >/dev/null
	rm -f "$LS_DIR/torn.cut"
	io storm $MD $WROWS "$LS_SEED" "$LS_DIR/torn" "$LS_DIR/s1" & wl=$!
	sleep "$LS_CUT"
	c=$(snapv cow_partial) o=$(snapv origin_rows)
	ls_cut
	wait $wl
	off=$(sudo "$MDADM" --stop $MD >/dev/null 2>&1; sudo losetup -r -f --show "$LS_DIR/img/m0")
	v=$(sudo "$MDADM" --examine "$off"); sudo losetup -d "$off"
	echo "$v" | grep -q "State : active" || { rk_fail "L1 $t: the image is clean"; return; }
	off=$(echo "$v" | awk '/Data Offset/{print $4}')
	ls_stale "$LS_DIR/img" "$off" "$o"

	if ls_start $miss && [ "$(snapv snapshots)" = 1 ] && [ -n "$(lostv count)" ]; then
		rk_pass "L1 $t: created and started with both (${c:-0} partial copies before the cut)"
	else
		rk_fail "L1 $t: without member $miss it did not start with both"; return
	fi
	v=$(io cmp "$(dev_of s1)" "$LS_DIR/s1")
	case "$v" in
	"wrong 0 "*) rk_pass "L2 $t: s1 has no wrong block after the cut ($v)" ;;
	*) rk_fail "L2 $t: s1 after the cut: $v" ;;
	esac
	io scan $MD "$LS_DIR/o" >/dev/null
	v=$(io acked "$LS_DIR/torn" "$LS_DIR/o")
	[[ "$v" == "wrong 0 "* ]] && rk_pass "L2 $t: the origin has every acknowledged write ($v)" ||
		rk_fail "L2 $t: the origin after the cut: $v"
	c=$(lostv count)
	[ "${c:-0}" -gt 0 ] || rk_fail "L2 $t: nothing is listed: the cases below test nothing"
	snapcmd destroy s1
	snapcmd create s2; sudo udevadm settle
	v=$(io cmp "$(dev_of s2)" "$LS_DIR/o")
	case "$v" in
	"$exact errors 0"*) rk_fail "L3 $t: no read error to copy ($v)" ;;
	"$exact"*) rk_pass "L3 $t: s2 reads as the origin ($v)" ;;
	*) rk_fail "L3 $t: s2 is not the origin: $v" ;;
	esac
	w=$(io churn $MD $WROWS "$LS_SEED" "$LS_DIR/o" "$LS_DIR/o2" 600)
	v=$(io cmp $MD "$LS_DIR/o2")
	c=$(snapv cow_lost)
	# few enough writes that some copied errors are not written over
	if [[ "$v" == "$exact errors "[1-9]* && "$w" == "failed-writes 0" && ${c:-0} -gt 0 ]]; then
		rk_pass "L4 $t: the origin has what was written ($v; $c unreadable blocks copied as such)"
	else
		rk_fail "L4 $t: the origin after the writes: $v; $w; cow_lost ${c:-none}"
	fi
	v=$(io cmp "$(dev_of s2)" "$LS_DIR/o")
	[[ "$v" == "$exact"* ]] && rk_pass "L4 $t: s2 did not change ($v)" || rk_fail "L4 $t: s2: $v"

	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo "$MDADM" --assemble --run $MD $(ls_devs $miss) >/dev/null 2>&1; sudo udevadm settle
	v=$(io cmp $MD "$LS_DIR/o2"); w=$(io cmp "$(dev_of s2)" "$LS_DIR/o")
	[[ "$v" == "$exact"* && "$w" == "$exact"* ]] &&
		rk_pass "L5 $t: the same after a restart (origin $v; s2 $w)" ||
		rk_fail "L5 $t: after a restart: origin $v; s2 $w"

	sudo "$MDADM" --zero-superblock /dev/mapper/rkls$miss >/dev/null 2>&1
	sudo "$MDADM" $MD --add /dev/mapper/rkls$miss >/dev/null 2>&1
	sleep 1; ls_idle
	c=$(cat $SYS/degraded)
	echo check | sudo tee $SYS/sync_action >/dev/null; sleep .3; ls_idle
	c2=$(cat $SYS/mismatch_cnt)
	sudo "$MDADM" $MD --fail /dev/mapper/rkls4 >/dev/null 2>&1
	v=$(io cmp $MD "$LS_DIR/o2"); w=$(io cmp "$(dev_of s2)" "$LS_DIR/o")
	[[ "$c" = 0 && "$c2" = 0 && "$v" == "$exact"* && "$w" == "$exact"* ]] &&
		rk_pass "L6 $t: the same after a rebuild, then another member failed; mismatch_cnt 0" ||
		rk_fail "L6 $t: rebuilt (degraded $c, mismatch_cnt $c2), then member 4 failed: origin $v; s2 $w"

	c=$(lostv count)
	snapcmd destroy s2
	c2=$(lostv count)
	v=$(io cmp $MD "$LS_DIR/o2")
	[[ ${c2:-0} -lt ${c:-0} && "$v" == "$exact errors $c2" ]] &&
		rk_pass "L7 $t: s2 destroyed: $c listed, now $c2, as many as the origin's errors" ||
		rk_fail "L7 $t: s2 destroyed: $c listed, now $c2; origin $v"
}

ls_l10() {	# on the image of ls_mode list
	local i v w
	# what every block holds, read with every member there
	ls_start || { rk_fail "L10: did not start"; return; }
	io scan $MD "$LS_DIR/t" >/dev/null
	ls_start 2 || { rk_fail "L10: did not start without member 2"; return; }
	io scan $MD "$LS_DIR/o" >/dev/null
	snapcmd destroy s1; snapcmd create s2; sudo udevadm settle
	io churn $MD $WROWS "$LS_SEED" "$LS_DIR/o" "$LS_DIR/o2" 600 >/dev/null
	v=$(io cmp "$(dev_of s2)" "$LS_DIR/o")
	sudo "$MDADM" $MD --re-add /dev/mapper/rkls2 >/dev/null 2>&1
	for i in $(seq 1 300); do [ "$(cat $SYS/degraded)" = 0 ] && break; sleep .2; done
	ls_idle
	w=$(io back "$(dev_of s2)" "$LS_DIR/o" "$LS_DIR/t" "$LS_DIR/torn"); i=$(io cmp $MD "$LS_DIR/o2")
	[[ "$(cat $SYS/degraded)" = 0 && "$v" != *"errors 0" && "$(lostv restored)" -gt 0 &&
	   "$w" == "wrong 0 errors 0 "*" not-in-flight 0" &&
	   "$i" == "wrong 0 new-errors 0 readable-again 0 errors "[1-9]* ]] &&
		rk_pass "L10: the member is back: s2 whole again ($w; before: $v), the copies' errors stay ($i)" ||
		rk_fail "L10: the member is back (degraded $(cat $SYS/degraded)): s2 $w (before: $v; restored $(lostv restored)), origin $i"
}

ls_l11() {	# on the image of ls_mode list
	local i v w t0 t1
	ls_start 2 || { rk_fail "L11: did not start without member 2"; return; }
	io scan $MD "$LS_DIR/o" >/dev/null
	snapcmd destroy s1; snapcmd create s2
	io churn $MD $WROWS "$LS_SEED" "$LS_DIR/o" "$LS_DIR/o2" 600 >/dev/null
	sleep 6		# what that listed and took off is on disk
	# s2's rows go free and are used again: the copies go all round the
	# reserve.  All of it, and the cut, before a lazy save (5 s)
	w=$(lostv count)
	read -r t0 _ < /proc/uptime
	snapcmd destroy s2
	io round $MD $WROWS $SYS/rk_snap "$LS_DIR/o2" "$LS_DIR/o2" >/dev/null
	v=$(lostv count)
	read -r t1 _ < /proc/uptime
	ls_cut deg
	ls_start 2 || { rk_fail "L11: did not start after the second cut"; return; }
	i=$(io cmp $MD "$LS_DIR/o2")
	sudo "$MDADM" $MD --re-add /dev/mapper/rkls2 >/dev/null 2>&1
	for _ in $(seq 1 300); do [ "$(cat $SYS/degraded)" = 0 ] && break; sleep .2; done
	ls_idle
	w="$w listed, $v after the destroys; cut after $(((${t1/./} - ${t0/./}) * 10)) ms"
	v=$(io cmp $MD "$LS_DIR/o2")
	[[ "$(cat $SYS/degraded)" = 0 && "$i" == "wrong 0 "* && "$v" == "wrong 0 new-errors 0 "* ]] &&
		rk_pass "L11: freed rows written again, a cut, the member is back: nothing old ($v; $w)" ||
		rk_fail "L11: freed rows written again, a cut: $i; the member back (degraded $(cat $SYS/degraded)): $v ($w)"
}

ls_l15() {	# <cuts>: with every member, and without one
	local i v w n=0 bad=
	for i in $(seq 1 "$1"); do
		ls_create list || { rk_fail "L15: create"; return; }
		snapcmd create s1; sudo udevadm settle
		io scan $MD "$LS_DIR/s1" >/dev/null
		rm -f "$LS_DIR/torn.cut"
		io storm $MD $WROWS $((LS_SEED + i)) "$LS_DIR/torn" "$LS_DIR/s1" & w=$!
		sleep 1
		ls_cut
		wait $w
		ls_start || { rk_fail "L15: did not start"; return; }
		io scan $MD "$LS_DIR/t" >/dev/null; v=$(io acked "$LS_DIR/torn" "$LS_DIR/t")
		ls_start $((i % N)) || { rk_fail "L15: did not start without member $((i % N))"; return; }
		io scan $MD "$LS_DIR/o" >/dev/null; w=$(io acked "$LS_DIR/torn" "$LS_DIR/o")
		[ -n "${LS_VERBOSE:-}" ] && rk_log "cut $i: all: $v; without $((i % N)): $w; they differ in $(cmp -l "$LS_DIR/t" "$LS_DIR/o" | awk '{b[int(($1 - 1) / 8)]} END {print length(b)}')"
		[[ "$v" == "wrong 0 errors 0 "* && "$w" == "wrong 0 "* ]] && n=$((n + 1)) || bad="$bad cut $i: all: $v; without $((i % N)): $w;"
	done
	[ $n = "$1" ] && rk_pass "L15: $n cuts: every acknowledged write is there, with every member and without one" ||
		rk_fail "L15: $n of $1 cuts:$bad"
}

ls_l14() {	# snapshots alone: no lost list, no forced start
	local v w c WROWS=150	# more than half of the reserve, few records
	LS_PCT=20 ls_create none || { rk_fail "L14: create"; return; }
	io scan $MD "$LS_DIR/o" >/dev/null
	c=$(snapv checkpoint)
	io round $MD $WROWS $SYS/rk_snap "$LS_DIR/o" "$LS_DIR/o2" >/dev/null
	[ "$(snapv checkpoint)" = "$c" ] || { rk_fail "L14: a checkpoint came between: nothing to replay"; return; }
	ls_cut
	ls_start || { rk_fail "L14: did not start"; return; }
	c=$(snapv replayed); ls_idle
	v=$(io cmp $MD "$LS_DIR/o2")
	sudo "$MDADM" $MD --fail /dev/mapper/rkls2 --remove /dev/mapper/rkls2 >/dev/null 2>&1
	sudo dd if=/dev/zero of=/dev/mapper/rkls2 bs=1M oflag=direct status=none 2>/dev/null
	sudo "$MDADM" $MD --add /dev/mapper/rkls2 >/dev/null 2>&1
	for _ in $(seq 1 300); do [ "$(cat $SYS/degraded)" = 0 ] && break; sleep .2; done
	ls_idle
	w=$(io cmp $MD "$LS_DIR/o2")
	[[ "$(cat $SYS/degraded)" = 0 && ${c:-0} -gt $WROWS && "$v" == "wrong 0 new-errors 0 "* && "$w" == "wrong 0 new-errors 0 "* ]] &&
		rk_pass "L14: freed rows used again, a cut ($c records replayed), a new disk: all there" ||
		rk_fail "L14: freed rows used again, a cut (${c:-no} records replayed): $v; rebuilt on a new disk (degraded $(cat $SYS/degraded)): $w"
}

ls_l12() {	# <list|none>: none = without a lost list, and a forced start
	local b=$((10 * ROWB + 7)) seq v f=
	[ "$1" = none ] && f=forced
	ls_create "$1" || { rk_fail "L12 [$1]: create"; return; }
	snapcmd create s1
	echo 1 | sudo tee $P/snap_test_no_stop_ckpt >/dev/null
	snapcmd checkpoint
	sudo dd if=/dev/urandom of=$MD bs=4k seek=$((b + 9)) count=1 oflag=direct conv=notrunc status=none
	seq=$(($(snapv journal_head) - 1))
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	# the record on member 4 only
	v=$(sudo python3 "$LS_DIR/io.py" onlyon "$LS_DIR/live" $N 4 "$seq")
	sudo "$MDADM" --assemble --run $MD $(ls_devs) >/dev/null 2>&1; sudo udevadm settle
	seq=$(snapv replayed)
	dd if=/dev/urandom of="$LS_DIR/new" bs=4k count=1 status=none
	sudo dd if="$LS_DIR/new" of=$MD bs=4k seek=$b count=1 oflag=direct conv=notrunc,fsync status=none
	ls_cut
	echo 0 | sudo tee $P/snap_test_no_stop_ckpt >/dev/null
	ls_start 4 $f || { rk_fail "L12 [$1]: did not start without member 4"; return; }
	sudo dd if=$MD of="$LS_DIR/s" bs=4k skip=$b count=1 iflag=direct status=none
	if [ "${seq:-0}" -gt 0 ] && [ "$v" = "wiped 5" ] && sudo cmp -s "$LS_DIR/s" "$LS_DIR/new"; then
		rk_pass "L12 [$1]: a move replayed from one member, a write after it, that member lost: the write is there"
	else
		rk_fail "L12 [$1]: a move replayed from one member ($v, replayed ${seq:-none}), a write after it, that member lost: the write is gone"
	fi
}

ls_l13() {	# on the image of ls_l11: rows a snapshot gave back just before the cut
	local a b v
	ls_teardown
	sudo rm -rf "$LS_DIR/deg"; mkdir -p "$LS_DIR/deg"
	sudo cp --sparse=always "$LS_DIR"/img/m* "$LS_DIR/deg/"
	a=$(cat "$LS_DIR"/deg/m* | md5sum)
	ls_attach "$LS_DIR/deg" || return
	sudo "$MDADM" --assemble --readonly --run $MD $(ls_devs 2) >/dev/null 2>&1
	v=$(cat $SYS/array_state)
	sleep 7		# the lazy writes come after 5 s
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sync; b=$(cat "$LS_DIR"/deg/m* | md5sum)
	[[ "$v" = readonly && "$a" = "$b" ]] && rk_pass "L13: assembled read-only: no member was written" ||
		rk_fail "L13: assembled read-only (state $v): the members changed"
}

# a write put aside for its row check, a snapshot made meanwhile -> "old|new
# origin new|other created-in <ms>"
ls_race() {	# <row> <snapshot>
	local b=$(($1 * ROWB + 5)) pid t0 t1 s o=other
	dd if=/dev/urandom of="$LS_DIR/new" bs=4k count=1 status=none
	# what it holds, from before the cut: a read now would check the stripe
	sudo dd if="$LS_DIR/deg0/ref" of="$LS_DIR/old" bs=4k skip=$b count=1 status=none
	echo 3000 | sudo tee $P/lost_test_defer_ms >/dev/null
	sudo dd if="$LS_DIR/new" of=$MD bs=4k seek=$b count=1 oflag=direct conv=notrunc status=none & pid=$!
	sleep .8
	# not the wall clock: it may be stepped meanwhile
	read -r t0 _ < /proc/uptime; snapcmd create "$2"; read -r t1 _ < /proc/uptime
	t0=${t0/./} t1=${t1/./}
	wait $pid
	echo 0 | sudo tee $P/lost_test_defer_ms >/dev/null
	sudo udevadm settle
	sudo dd if="$(dev_of "$2")" of="$LS_DIR/s" bs=4k skip=$b count=1 iflag=direct status=none
	if sudo cmp -s "$LS_DIR/s" "$LS_DIR/old"; then s=old
	elif sudo cmp -s "$LS_DIR/s" "$LS_DIR/new"; then s=new; else s=neither; fi
	sudo dd if=$MD of="$LS_DIR/s" bs=4k skip=$b count=1 iflag=direct status=none
	sudo cmp -s "$LS_DIR/s" "$LS_DIR/new" && o=new
	echo "$s origin $o created-in $(((t1 - t0) * 10))"
}

ls_l8() {
	local v
	ls_create list || { rk_fail "L8: create"; return; }
	sudo mkdir -p "$LS_DIR/deg0"
	sudo dd if=$MD of="$LS_DIR/deg0/ref" bs=1M iflag=direct status=none
	sudo dd if=$MD of=/dev/null bs=4k count=1 iflag=direct status=none
	# dirty: a write under the 600 s safe mode delay
	sudo dd if="$LS_DIR/deg0/ref" of=$MD bs=4k count=1 oflag=direct conv=notrunc status=none
	ls_cut
	echo 1 | sudo tee /sys/module/md_mod/parameters/start_ro >/dev/null
	ls_start 2; v=$?
	echo 0 | sudo tee /sys/module/md_mod/parameters/start_ro >/dev/null
	[ $v = 0 ] || { rk_fail "L8: did not start"; return; }
	echo frozen | sudo tee $SYS/sync_action >/dev/null
	sudo "$MDADM" --readwrite $MD >/dev/null 2>&1
	v=$(ls_race 201 r1)
	case "$v" in
	"old origin new created-in "[0-9]|"old origin new created-in "[0-9][0-9]|"old origin new created-in "[0-9][0-9][0-9])
		rk_pass "L8: a write put aside while a snapshot is made does not change it ($v ms)" ;;
	*) rk_fail "L8: a write put aside while a snapshot is made: snapshot block $v ms" ;;
	esac
	snapcmd destroy r1
	echo 1 | sudo tee $P/snap_test_no_unmap >/dev/null
	v=$(ls_race 202 r2)
	echo 0 | sudo tee $P/snap_test_no_unmap >/dev/null
	case "$v" in
	"new origin new"*) rk_pass "L8: negative control: sent again as it was, it changes the snapshot" ;;
	*) rk_fail "L8: negative control: snapshot block $v ms (the race was not hit)" ;;
	esac
}

ls_l9() {
	local a b c d e
	bits() { sudo sed -nE 's/.*map_bits[ =]*([0-9]+).*/\1/p' $SYS/rk_stash | head -1; }
	wr4k() { sudo dd if=/dev/urandom of=$MD bs=4k seek=$(($1 * ROWB + 3)) count=1 oflag=direct conv=notrunc status=none; }
	ls_create stash-meta || { rk_fail "L9: create"; return; }
	a=$(bits)
	[ -n "$a" ] || { rk_fail "L9: rk_stash shows no map_bits"; return; }
	echo "$((10 * ROWB * 8)) 8" | sudo tee $SYS/rk_stash_seed >/dev/null
	b=$(bits)
	snapcmd create m1
	wr4k 10; c=$(bits)
	wr4k 11; d=$(bits)
	echo "$((11 * ROWB * 8)) 8" | sudo tee $SYS/rk_stash_seed >/dev/null; e=$(bits)
	[ "$b" = $((a + 1)) ] && [ "$c" = $((a + 2)) ] && [ "$d" = "$c" ] && [ "$e" = $((a + 3)) ] &&
		rk_pass "L9: the copy of a marked row is marked, of an unmarked one not ($a $b $c $d $e)" ||
		rk_fail "L9: map_bits $a, row 10 seeded $b, copied $c, row 11 copied $d, seeded $e"
}

rk_load_modules || exit 1
rk_mask_md_udev
command -v python3 >/dev/null 2>&1 || rk_skip "python3 not installed"
[ -n "${LS_ONLY:-}" ] || [ -e $P/snap_test_no_unmap ] || rk_skip "this raidkm takes no snapshots with a lost list"
rk_dmesg_clear
rk_log "seed $LS_SEED"
# LS_ONLY="l12 none": one of them alone (those that make their own array)
[ -n "${LS_ONLY:-}" ] && { ls_$LS_ONLY; LS_MODES=; }
for m in $LS_MODES; do ls_mode "$m"; [ "$m" = list ] && { ls_l10; ls_l11; ls_l13; }; done
[[ " $LS_MODES " == *" list "* ]] && { ls_l8; ls_l12 list; ls_l12 none; ls_l14; ls_l15 2; }
[[ " $LS_MODES " == *" stash-meta "* ]] && ls_l9
ls_teardown
rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel warnings" || rk_fail "$RK_DMESG_BAD kernel warning(s)"
rk_summary
