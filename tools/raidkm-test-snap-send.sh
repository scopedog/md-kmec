#!/bin/bash
# raidkm-snap-send.py: a snapshot copied to another array, whole and as changes.
#
# Two arrays with --snapshots of different shape (4+2 with 64 KiB chunks, 3+2
# with 32 KiB).  After every receive the snapshot there is compared with the
# one it is a copy of, every row written before it was made.
#   N1. a whole snapshot, with its attributes
#   N2. the changes to the next one: exactly the rows written are sent
#   N3. a stream cut short, and one with a byte changed: refused, no snapshot,
#       the older one as it was; the same set sent again goes in
#   N4. the changes over a snapshot in between, also once that is destroyed
#   N5. refused: no copy of the older snapshot there; written meanwhile; in
#       use; the name is taken; a whole one over snapshots without --force
#   N6. sent while the array is written, and after a restart without a member
# Needs ~900 MB in NS_DIR.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
NS_DIR="${NS_DIR:-/var/tmp/raidkm-snap-send}"
NS_SEED="${NS_SEED:-$RANDOM}"
SRC=/dev/md174 DST=/dev/md175 ROW=262144
S=() D=()

ns_teardown() {
	local l
	sudo "$MDADM" --stop $SRC >/dev/null 2>&1; sudo "$MDADM" --stop $DST >/dev/null 2>&1
	sudo udevadm settle 2>/dev/null
	for l in $(sudo losetup -a | grep "$NS_DIR/" | cut -d: -f1); do sudo losetup -d "$l"; done
}
trap 'ns_teardown; sudo rm -rf "$NS_DIR"; rk_unmask_md_udev' EXIT

rk_load_modules || exit 1
rk_mask_md_udev
command -v python3 >/dev/null 2>&1 || rk_skip "python3 not installed"
rk_dmesg_clear
ns_teardown
sudo rm -rf "$NS_DIR"; sudo mkdir -p "$NS_DIR"; sudo chmod 1777 "$NS_DIR"
rk_log "seed $NS_SEED"

cat > "$NS_DIR/w.py" <<'EOP'
# w.py <dev> <seed> <writes> <row bytes>: 4K..256K writes; prints the rows touched
import mmap, os, random, sys
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_DIRECT); r = random.Random(int(sys.argv[2])); row = int(sys.argv[4])
n = os.lseek(fd, 0, 2) // 4096; m = mmap.mmap(-1, 262144); t = set()
for _ in range(int(sys.argv[3])):
    c = r.choice((1, 1, 2, 16, 64)); b = r.randrange(n - c)
    m[:c * 4096] = os.urandom(c * 4096) if r.random() < .9 else bytes(c * 4096)
    os.pwrite(fd, memoryview(m)[:c * 4096], b * 4096); t |= set(range(b * 4096 // row, ((b + c) * 4096 - 1) // row + 1))
os.fsync(fd); print(len(t))
if len(sys.argv) > 5:
    with open(sys.argv[5], "a") as f: f.write("".join("%d\n" % x for x in t))
EOP
cat > "$NS_DIR/c.py" <<'EOP'
# c.py <a> <b> <row bytes> <file of rows>: every row written by then is the same
import mmap, os, sys
a, b = (os.open(x, os.O_RDONLY | os.O_DIRECT) for x in sys.argv[1:3]); n = int(sys.argv[3]); x, y = mmap.mmap(-1, n), mmap.mmap(-1, n)
for r in sorted({int(l) for l in open(sys.argv[4])}):
    os.preadv(a, [x], r * n); os.preadv(b, [y], r * n)
    if x[:] != y[:]: sys.exit("row %d differs" % r)
EOP
snap() {	# <array> <command>; the rows written before a create: rows.<snapshot>
	[[ "$1 $2" == "$SRC create "* ]] && set -- "$@" "$(echo "$2" | cut -d' ' -f2)" && cp "$NS_DIR/rows" "$NS_DIR/rows.$3"
	echo "$2" | sudo tee /sys/block/${1#/dev/}/md/rk_snap >/dev/null 2>&1
}
dev() { sudo awk -v n="name=$2" '$1 == "snap" && $2 == n {sub("dev=", "", $5); print $5}' /sys/block/${1#/dev/}/md/rk_snap; }
wr() { sudo python3 "$NS_DIR/w.py" "$1" "$2" "$3" $ROW $([ "$1" = $SRC ] && echo "$NS_DIR/rows"); }
t() { sudo python3 "$HERE/raidkm-snap-send.py" "$@"; }
same() {	# <snapshot> [name there]: 0 = the copy is the same
	local a b
	sudo udevadm settle; a=$(dev $SRC "$1"); b=$(dev $DST "${2:-$1}")
	[ -n "$a" ] && [ -n "$b" ] && [ -s "$NS_DIR/rows.$1" ] && sudo python3 "$NS_DIR/c.py" "$a" "$b" $ROW "$NS_DIR/rows.$1"
}
copy() {	# <send args>: | receive
	t send "$@" 2>"$NS_DIR/send.log" | t receive $DST >"$NS_DIR/recv.log" 2>&1
	[ "${PIPESTATUS[*]}" = "0 0" ]
}
said() { tail -n 1 "$NS_DIR/recv.log"; echo -n " / "; tail -n 1 "$NS_DIR/send.log"; }
refused() {	# <case> <what it must say> <receive args>: stdin is the stream
	local c=$1 w=$2; shift 2
	if t receive "$@" $DST >"$NS_DIR/recv.log" 2>&1; then rk_fail "$c: taken"
	elif grep -q -- "$w" "$NS_DIR/recv.log"; then rk_pass "$c: refused: $(tail -n 1 "$NS_DIR/recv.log" | cut -c1-150)"
	else rk_fail "$c: $(tail -n 1 "$NS_DIR/recv.log")"; fi
}

for i in 0 1 2 3 4 5; do truncate -s 48M "$NS_DIR/s$i"; S+=("$(sudo losetup --direct-io=on -f --show "$NS_DIR/s$i")"); done
for i in 0 1 2 3 4; do truncate -s 120M "$NS_DIR/d$i"; D+=("$(sudo losetup --direct-io=on -f --show "$NS_DIR/d$i")"); done
sudo "$MDADM" --create $SRC --level=raidkm --parity-count=2 --layout=rotating --raid-devices=6 --chunk=64 --bitmap=internal --snapshots=45 --run "${S[@]}" >"$NS_DIR/c.log" 2>&1 &&
sudo "$MDADM" --create $DST --level=raidkm --parity-count=2 --layout=rotating --raid-devices=5 --chunk=32 --bitmap=internal --snapshots=65 --run "${D[@]}" >>"$NS_DIR/c.log" 2>&1 ||
	{ rk_fail "create: $(tail -n 1 "$NS_DIR/c.log")"; rk_summary; exit 1; }

wr $SRC "$NS_SEED" 150 >/dev/null
snap $SRC "create one owner=me note=x"
wr $SRC $((NS_SEED + 1)) 5 >/dev/null
if copy $SRC one && same one && sudo cat /sys/block/${DST#/dev/}s1/rk_snap/attrs | grep -q "owner=me note=x recv="; then
	rk_pass "N1: a whole snapshot: $(tail -n 1 "$NS_DIR/recv.log")"
else rk_fail "N1: a whole snapshot: $(said)"; fi

snap $SRC "create base"; copy --from one $SRC base || rk_fail "N2: one -> base: $(said)"
n=$(wr $SRC $((NS_SEED + 2)) 40)
snap $SRC "create two"; wr $SRC $((NS_SEED + 3)) 10 >/dev/null
if copy --from base $SRC two && same two && same base && grep -q ": $n rows" "$NS_DIR/recv.log"; then
	rk_pass "N2: the changes: $n rows written, $(tail -n 1 "$NS_DIR/recv.log")"
else rk_fail "N2: the changes ($n rows written): $(said)"; fi

snap $SRC "create three"
t send --from two $SRC three >"$NS_DIR/st" 2>/dev/null; n=$(stat -c %s "$NS_DIR/st")
refused "N3: cut short" "ends early" < <(head -c $((n * 2 / 3)) "$NS_DIR/st")
cp "$NS_DIR/st" "$NS_DIR/bad"; printf '\x5a\xa5\x5a' | dd of="$NS_DIR/bad" bs=1 seek=$((n / 2)) conv=notrunc status=none
refused "N3: damaged" "damaged" < "$NS_DIR/bad"
[ -z "$(dev $DST three)" ] && same two && rk_pass "N3: no snapshot of them, two is as it was" || rk_fail "N3: after the refused streams"
t receive $DST < "$NS_DIR/st" >"$NS_DIR/recv.log" 2>&1 && same three && rk_pass "N3: sent again whole: $(tail -n 1 "$NS_DIR/recv.log")" || rk_fail "N3: again: $(said)"

wr $SRC $((NS_SEED + 4)) 25 >/dev/null; snap $SRC "create four"
wr $SRC $((NS_SEED + 5)) 25 >/dev/null; snap $SRC "create five"
wr $SRC $((NS_SEED + 6)) 5 >/dev/null
a=$(t send --from three --estimate $SRC five 2>&1)
snap $SRC "destroy four"
b=$(t send --from three --estimate $SRC five 2>&1)
if [ "$a" = "$b" ] && copy --from three $SRC five && same five; then
	rk_pass "N4: over four, which is destroyed: $(tail -n 1 "$NS_DIR/recv.log")"
else rk_fail "N4: over four: $a / $b / $(said)"; fi

snap $SRC "create six"; snap $SRC "create seven"
refused "N5: no copy of six there" "send that one first" < <(t send --from six $SRC seven 2>/dev/null)
refused "N5: a whole one over snapshots" "--force" < <(t send $SRC seven 2>/dev/null)
refused "N5: five is there already" "has a snapshot five" < <(t send --from three $SRC five 2>/dev/null)
sudo mkdir -p "$NS_DIR/mnt"
sudo python3 -c 'import os, sys, time; fd = os.open(sys.argv[1], os.O_RDWR | os.O_EXCL); print("held", flush=True); time.sleep(60)' $DST >"$NS_DIR/held" & h=$!
for i in $(seq 1 50); do grep -q held "$NS_DIR/held" && break; sleep .1; done
refused "N5: in use" "in use" < <(t send --from five $SRC six 2>/dev/null)
sudo pkill -P $h 2>/dev/null; kill $h 2>/dev/null; wait $h 2>/dev/null
wr $DST 1 3 >/dev/null
refused "N5: written meanwhile" "was written after" < <(t send --from five $SRC six 2>/dev/null)

# over what was written there: a whole one
( for i in $(seq 1 6); do wr $SRC $((NS_SEED + 10 + i)) 10 >/dev/null; done ) & w=$!
if t send $SRC seven 2>"$NS_DIR/send.log" | t receive --force --name 7 $DST >"$NS_DIR/recv.log" 2>&1 && wait $w && same seven 7; then
	rk_pass "N6: a whole one with --force and --name, the array written meanwhile: $(tail -n 1 "$NS_DIR/recv.log")"
else rk_fail "N6: --force: $(said)"; fi
wait $w 2>/dev/null
snap $SRC "create eight"
sudo "$MDADM" --stop $SRC >/dev/null 2>&1
sudo "$MDADM" --assemble --run $SRC "${S[@]:1}" >/dev/null 2>&1; sudo udevadm settle
if copy --from seven $SRC eight && same eight; then
	rk_pass "N6: after a restart without a member: $(tail -n 1 "$NS_DIR/recv.log")"
else rk_fail "N6: after a restart without a member: $(said)"; fi
ns_teardown
rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel warnings" || rk_fail "$RK_DMESG_BAD kernel warning(s)"
rk_summary
