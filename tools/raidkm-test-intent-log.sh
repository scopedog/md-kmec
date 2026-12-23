#!/bin/bash
#
# raidkm-test-intent-log.sh — the intent log (mdadm --intent-log): a dirty
# start with m members missing, from the stripes the log lists.
#
# 8+2 rotating raidkm, --lost-list=stash-meta, three log devices (dm-linear
# on one loop file).  A crash image is taken under random 4K/64K writes and
# 1 MiB trims: every member and log device suspended (noflush) at once and
# the files copied.  The truth is the image read with every member present
# (read-only).  Then:
#   I1. create: the kernel runs the log on 3 of 3 devices, --examine shows
#       it; --intent-log without --lost-list is refused.
#   I2. the image without members 3 and 7 and without --intent-log: the
#       start is refused (no log, a dirty start with m missing).
#   I3. the same image as at boot (mdadm -I per member, then -IRs; the log
#       device only on the mdadm.conf ARRAY line, one of the three): it
#       starts, the kernel trusts the log (I2 recorded nothing), and every
#       4 KiB block reads as the truth or as an error -- never wrong.
#   I3b. the first writes to that read-auto start (four at once) keep the
#       log's ranges and settle the logged stripes, once.
#   I4. --update=intent-log adds the log to an array created without it.
#   I5. a device that is not this array's log device is left out; the array
#       starts on the others.
#   I8. m=3, crashed the same way: two members missing without the log is
#       refused, with it two and three missing start, 0 wrong blocks.
#   I13. the kernel's table of log devices (32 arrays) full: a new array takes
#       the entry of one that started before, a refused one's last, one still
#       to start never; a running array does not need its own.
#   I9. every member and log device fails under writes (a host that lost every
#       path): the writes fail and the array stops, nothing waits.
#   I12. --lost-list=stash (every partial write recorded) with the log, a
#       crash image of 4K writes of known old/new contents, started
#       read-write with two and one members missing: the stash puts its
#       stripes right (at either version) and the log's settle runs, and
#       every block reads as its old or new value or as an error.
#   I11. both missing members come back, in either order and together: every
#       listed block is restored; another member failing in between.
#   I10. the same, but the devices come back (md still holds them failed)
#       before the waiting row writes go on: none reaches a member.
#   I7. 17 log devices (m = 16 at most, plus one) with a list longer than
#       200 characters: all run the log, an assembly given only the last one
#       runs on it, and an 18th is refused.
#   I6. --update=intent-log over this array's own log is refused without
#       --force (it would discard the log's record), accepted with it.
#
# Usage: sudo bash tools/raidkm-test-intent-log.sh

set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

IT_DIR="${IT_DIR:-/var/tmp/raidkm-intent}"
IT_SZ="${IT_SZ:-128M}"
IT_CUT="${IT_CUT:-4}"
MD=/dev/md172  # numeric: /dev/md/<name> needs udev's naming rule
P=/sys/module/raidkm/parameters
LOGS=/dev/mapper/rkil0,/dev/mapper/rkil1,/dev/mapper/rkil2
MEMS=

it_teardown() {
	local m i
	for m in $(awk '/^md/{print $1}' /proc/mdstat); do
		[ -e /sys/block/$m/md/rk_lost ] && sudo "$MDADM" --stop /dev/$m >/dev/null 2>&1
	done
	sudo udevadm settle 2>/dev/null
	for i in $(seq 0 9); do sudo dmsetup remove --retry rkim$i >/dev/null 2>&1; done
	for i in 0 1 2; do sudo dmsetup remove --retry rkil$i >/dev/null 2>&1; done
	for i in $(seq 0 17); do sudo dmsetup remove --retry rkil-many-devices-$i >/dev/null 2>&1; done
	for i in $(sudo losetup -a | grep "$IT_DIR" | cut -d: -f1); do sudo losetup -d "$i"; done
}
trap 'it_teardown; rk_unmask_md_udev; sudo rm -rf "$IT_DIR"' EXIT

it_attach() {	# it_attach <dir>
	local i l
	for i in $(seq 0 9); do
		l=$(sudo losetup --direct-io=on -f --show "$1/m$i.img") || return 1
		echo "0 $(sudo blockdev --getsz $l) linear $l 0" | sudo dmsetup create rkim$i || return 1
	done
	l=$(sudo losetup --direct-io=on -f --show "$1/log.img") || return 1
	for i in 0 1 2; do
		echo "0 65536 linear $l $((i * 65536))" | sudo dmsetup create rkil$i || return 1
	done
	MEMS=$(for i in $(seq 0 9); do echo -n "/dev/mapper/rkim$i "; done)
}

it_files() {	# it_files <dir>
	local i
	sudo mkdir -p "$1"
	for i in $(seq 0 9); do sudo truncate -s $IT_SZ "$1/m$i.img"; done
	sudo truncate -s 96M "$1/log.img"
}

it_drop_cfg() {	# forget every array's log devices in the kernel
	local u
	[ -e $P/intent_log ] || return 0
	for u in $(grep -o '^[0-9a-f]*' $P/intent_log); do
		echo "$u=" | sudo tee $P/intent_log >/dev/null
	done
}

it_create() {	# it_create [mdadm args...]
	sudo "$MDADM" --create $MD --level=raidkm --parity-count=${IT_M:-2} --layout=rotating \
		--raid-devices=10 --chunk=64 --bitmap=internal --metadata=1.2 \
		--assume-clean --run --force "$@" $MEMS >/dev/null 2>&1 &&
		rk_set_test_stripe_size
}

it_verify() {	# it_verify <md> <truth> -> "ok N eio N wrong N"
	sudo python3 - "$1" "$2" <<'PY'
import os, sys, mmap
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
t = open(sys.argv[2], 'rb'); buf = mmap.mmap(-1, 1 << 20)
eio = wrong = ok = 0; off = 0; size = os.fstat(t.fileno()).st_size
while off < size:
    n = min(1 << 20, size - off); t.seek(off); tv = t.read(n)
    try:
        os.preadv(fd, [memoryview(buf)[:n]], off)
        for b in range(0, n, 4096):
            if buf[b:b + 4096] == tv[b:b + 4096]: ok += 1
            else: wrong += 1
    except OSError:
        for b in range(0, n, 4096):
            try:
                os.preadv(fd, [memoryview(buf)[b:b + 4096]], off + b)
                if buf[b:b + 4096] == tv[b:b + 4096]: ok += 1
                else: wrong += 1
            except OSError:
                eio += 1
    off += n
print(f"ok {ok} eio {eio} wrong {wrong}")
PY
}

# an IT_PAT=1 image: every block must read as its old (A) or new (B) value
# -- a stash puts a stripe right at either version, so the read-only truth
# (what is on the members) is no oracle there -> "new N old N eio N wrong N"
it_verify_ab() {	# it_verify_ab <md>
	sudo python3 - "$1" <<'PY'
import os, sys, mmap
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
size = os.lseek(fd, 0, os.SEEK_END); buf = mmap.mmap(-1, 1 << 20)
def pat(p, o): return ((bytes([p]) + o.to_bytes(8, 'little')) * 456)[:4096]
c = dict(new=0, old=0, eio=0, wrong=0); off = 0
def one(b, o):
    c['new' if b == pat(0x22, o) else 'old' if b == pat(0x11, o) else 'wrong'] += 1
while off < size:
    n = min(1 << 20, size - off)
    try:
        os.preadv(fd, [memoryview(buf)[:n]], off)
        for b in range(0, n, 4096): one(buf[b:b + 4096], off + b)
    except OSError:
        for b in range(0, n, 4096):
            try:
                os.preadv(fd, [memoryview(buf)[b:b + 4096]], off + b)
                one(buf[b:b + 4096], off + b)
            except OSError:
                c['eio'] += 1
    off += n
print(' '.join(f'{k} {v}' for k, v in c.items()))
PY
}

# a kernel WARN/BUG since the last dmesg -C: the log kept beside $IT_DIR
it_dmesg_keep() {	# it_dmesg_keep <tag>
	rk_dmesg_clean && return 0
	RK_DMESG_BAD=1
	sudo dmesg > "$IT_DIR.dmesg-$1.txt"
	echo "  kernel WARN/BUG ($1): $IT_DIR.dmesg-$1.txt"
}

# the live array -> $IT_DIR/img (crash image) and $IT_DIR/truth, torn down and
# the image attached
it_crash() {
	echo "== crash image under random writes and trims (${IT_CUT}s)"
	if [ "${IT_PAT:-0}" = 1 ]; then
		# every 4 KiB block old = A(offset), new = B(offset): it_verify_ab
		sudo fio --name=fill --filename=$MD --direct=1 --ioengine=libaio --rw=write \
			--bs=4k --iodepth=32 --numjobs=4 --size=25% --offset_increment=25% \
			--verify=pattern --verify_pattern=0x11%o --do_verify=0 >/dev/null 2>&1
		sudo fio --name=w --filename=$MD --direct=1 --ioengine=libaio --rw=randwrite \
			--bs=4k --iodepth=32 --numjobs=4 --runtime=$((IT_CUT + 4)) \
			--verify=pattern --verify_pattern=0x22%o --do_verify=0 \
			--time_based --group_reporting >/dev/null 2>&1 &
	else
		sudo fio --name=fill --filename=$MD --direct=1 --ioengine=libaio --rw=write --bs=1M \
			--iodepth=8 >/dev/null 2>&1
		sudo fio --name=w --filename=$MD --direct=1 --ioengine=libaio --rw=randwrite \
			--bssplit=4k/70:64k/30 --iodepth=32 --numjobs=4 --runtime=$((IT_CUT + 4)) \
			--time_based --group_reporting >/dev/null 2>&1 &
	fi
	[ "${IT_TRIM:-1}" = 1 ] &&
	sudo fio --name=t --filename=$MD --direct=1 --ioengine=libaio --rw=randtrim --bs=1M \
		--iodepth=2 --runtime=$((IT_CUT + 4)) --time_based >/dev/null 2>&1 &
	sleep $IT_CUT
	local pids=()
	for i in $(seq 0 9); do sudo dmsetup suspend --noflush rkim$i & pids+=($!); done
	wait "${pids[@]}"	# not the fio jobs: they wait for the members
	for i in 0 1 2; do sudo dmsetup suspend --noflush rkil$i; done
	sudo mkdir -p "$IT_DIR/img"
	for f in $(seq 0 9); do sudo cp --sparse=always "$IT_DIR/live/m$f.img" "$IT_DIR/img/"; done
	sudo cp "$IT_DIR/live/log.img" "$IT_DIR/img/"
	for i in 0 1 2; do sudo dmsetup resume rkil$i; done
	for i in $(seq 0 9); do sudo dmsetup resume rkim$i; done
	wait
	it_dmesg_keep crash
	it_teardown
	sudo rm -rf "$IT_DIR/live"
	it_attach "$IT_DIR/img" || { rk_fail "image attach"; rk_summary; exit 1; }
	it_drop_cfg
	sudo "$MDADM" --assemble $MD --readonly --run $MEMS >/dev/null 2>&1
	if [ -b $MD ] && sudo dd if=$MD of="$IT_DIR/truth" bs=1M iflag=direct status=none; then
		:
	else
		rk_fail "truth: the image does not assemble with every member"; rk_summary; exit 1
	fi
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
}

rk_resolve_mdadm
rk_load_modules || exit 1
rk_mask_md_udev
it_teardown
it_drop_cfg
sudo rm -rf "$IT_DIR"
[ -e $P/intent_log ] || { rk_fail "the raidkm module has no intent_log parameter"; rk_summary; exit 1; }

echo "== I1: create with --intent-log"
it_files "$IT_DIR/live"
it_attach "$IT_DIR/live" || { rk_fail "I1: setup"; rk_summary; exit 1; }
if sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --raid-devices=10 \
	--metadata=1.2 --intent-log=$LOGS --run --force $MEMS >/dev/null 2>&1; then
	rk_fail "I1: --intent-log without --lost-list was accepted"
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
else
	rk_pass "I1: --intent-log without --lost-list refused"
fi
rk_dmesg_clear
if it_create --lost-list=stash-meta --intent-log=$LOGS &&
   sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 3 of 3 devices' &&
   sudo "$MDADM" --examine /dev/mapper/rkim0 | grep -q 'Intent Log : on'; then
	rk_pass "I1: the log runs on 3 of 3 devices, --examine shows it"
else
	rk_fail "I1: create: $(sudo dmesg | grep -o 'intent log.*' | tail -1)"
fi
UUID=$(grep -o '^[0-9a-f]*' $P/intent_log | head -1)

it_crash
DEG=$(for i in 0 1 2 4 5 6 8 9; do echo -n "/dev/mapper/rkim$i "; done)

echo "== I2: members 3 and 7 missing, no --intent-log"
rk_dmesg_clear
if sudo "$MDADM" --assemble $MD --run $DEG >/dev/null 2>&1; then
	rk_fail "I2: started without the log devices"
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
elif sudo dmesg | grep -q 'cannot start dirty degraded array'; then
	rk_pass "I2: refused (dirty, 2 members missing, no log)"
else
	rk_fail "I2: refused, but not as a dirty degraded start: $(sudo dmesg | grep md/raid | tail -1)"
fi

echo "== I11: both missing members come back"
# (before I3, which writes to the image)  every block listed at the start is
# restored, whatever the order; and with
# member 3 back and 7 still away, another member failing is rebuilt right
# (the parities the restore wrote)
it_again() {	# a fresh copy of the image, started without 3 and 7, resynced
	it_teardown
	it_drop_cfg
	sudo rm -rf "$IT_DIR/w"
	sudo mkdir -p "$IT_DIR/w"
	sudo cp --sparse=always "$IT_DIR"/img/* "$IT_DIR/w/"
	it_attach "$IT_DIR/w" &&
		sudo "$MDADM" --assemble $MD --run --intent-log=$LOGS $DEG >/dev/null 2>&1 &&
		sudo "$MDADM" --readwrite $MD >/dev/null 2>&1
	rk_wait_idle
}
it_back() {	# re-add members, wait for their recovery
	local x
	for x in "$@"; do sudo "$MDADM" $MD --re-add /dev/mapper/rkim$x >/dev/null 2>&1; done
	sleep 2
	rk_wait_idle
}
it_lost() { sed -n 's/^count //p' /sys/block/$(basename $MD)/md/rk_lost; }
it_again
l0=$(it_lost)
it_back 3
l1=$(it_lost)
sudo "$MDADM" $MD --fail /dev/mapper/rkim0 >/dev/null 2>&1
v=$(it_verify $MD "$IT_DIR/truth")
case "$v" in
*" wrong 0")
	if [ "${l0:-0}" -gt 0 ] && [ "${l1:-0}" -lt "${l0:-0}" ]; then
		rk_pass "I11: 3 back ($l0 -> $l1 listed), then member 0 failed: $v"
	else
		rk_fail "I11: 3 back: nothing restored ($l0 -> $l1 listed)"
	fi ;;
*) rk_fail "I11: 3 back, then member 0 failed: WRONG data: $v" ;;
esac
for o in "3 7" "7 3" "3+7"; do
	it_again
	l0=$(it_lost)
	case "$o" in
	3+7)	echo frozen | sudo tee /sys/block/$(basename $MD)/md/sync_action >/dev/null
		sudo "$MDADM" $MD --re-add /dev/mapper/rkim3 >/dev/null 2>&1
		sudo "$MDADM" $MD --re-add /dev/mapper/rkim7 >/dev/null 2>&1
		echo idle | sudo tee /sys/block/$(basename $MD)/md/sync_action >/dev/null
		sleep 3
		rk_wait_idle ;;
	*)	it_back ${o% *}; it_back ${o#* } ;;
	esac
	v=$(it_verify $MD "$IT_DIR/truth")
	case "$v:$(it_lost)" in
	*" eio 0 wrong 0:0")
		if [ "${l0:-0}" -gt 0 ]; then
			rk_pass "I11: back in order $o: $l0 listed, all restored ($v)"
		else
			rk_fail "I11: back in order $o: nothing was listed"
		fi ;;
	*) rk_fail "I11: back in order $o: $l0 listed, $(it_lost) left, $v" ;;
	esac
done
sudo rm -rf "$IT_DIR/w"
it_teardown
it_drop_cfg
it_attach "$IT_DIR/img" || { rk_fail "I3: setup"; rk_summary; exit 1; }

echo "== I3: members 3 and 7 missing, one log device of three"
rk_dmesg_window_close
rk_dmesg_clear
# the boot path: udev's incremental assembly of each member, then -IRs,
# with the log device on the mdadm.conf ARRAY line (enough() must count
# the log for -IRs to start it with m missing)
AU=$(sudo "$MDADM" --examine /dev/mapper/rkim0 | awk '/Array UUID/{print $4}')
printf 'DEVICE /dev/mapper/rkim*\nARRAY %s UUID=%s intent-log=/dev/mapper/rkil1\n' $MD $AU > "$IT_DIR/mdadm.conf"
for d in $DEG; do sudo "$MDADM" -I --config="$IT_DIR/mdadm.conf" $d >/dev/null 2>&1; done
sudo "$MDADM" -IRs --config="$IT_DIR/mdadm.conf" >/dev/null 2>&1
if [ -b $MD ] && grep -q "^$(basename $MD) : active" /proc/mdstat; then
	v=$(it_verify $MD "$IT_DIR/truth")
	l=$(sudo dmesg | grep -o 'intent log: [0-9]* live entries.*settle errors' | tail -1)
	case "$v" in
	*" wrong 0") rk_pass "I3: started on 1 of 3 log devices, $v ($l)" ;;
	*) rk_fail "I3: WRONG data: $v ($l)" ;;
	esac
	# I3b: started read-auto (-IRs): the first writes switch it to
	# read-write, and the log's ranges are kept and settled then (once,
	# however many writers race to be first)
	rk_dmesg_clear
	for o in 0 1 2 3; do
		sudo dd if=/dev/urandom of=$MD bs=4k count=1 seek=$((o * 4096)) \
			oflag=direct status=none &
	done
	wait
	s2=$(sudo dmesg | grep -o 'intent log: [0-9]* live entries, [0-9]* stripes, .*settle errors' | tail -1)
	n=$(sudo dmesg | grep -c 'intent log: [0-9]* live entries')
	case "$s2" in
	*" 0 stripes settled"*|"") rk_fail "I3b: read-write switch: no settle ($s2)" ;;
	*) [ "$n" = 1 ] && rk_pass "I3b: the first writes settle the logged stripes once ($s2)" \
			|| rk_fail "I3b: the listing ran $n times" ;;
	esac
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
else
	rk_fail "I3: refused with a log device given: $(sudo dmesg | grep -E 'intent|md/raid' | tail -2 | tr '\n' ' ')"
fi
rk_dmesg_window_close
it_teardown
sudo rm -rf "$IT_DIR/img" "$IT_DIR/truth"

echo "== I8: m=3"
IT_M=3
it_files "$IT_DIR/live"
it_attach "$IT_DIR/live" || { rk_fail "I8: setup"; rk_summary; exit 1; }
it_drop_cfg
if it_create --lost-list=stash-meta --intent-log=$LOGS; then
	it_crash
	sudo mkdir -p "$IT_DIR/img0" && sudo cp --sparse=always "$IT_DIR"/img/* "$IT_DIR/img0/"
	for deg in "0 1 2 4 5 6 8 9" "0 1 2 4 5 6 9"; do
		nm=$((10 - $(echo $deg | wc -w)))
		it_teardown
		sudo cp --sparse=always "$IT_DIR"/img0/* "$IT_DIR/img/"
		it_attach "$IT_DIR/img" || { rk_fail "I8: setup"; rk_summary; exit 1; }
		it_drop_cfg
		DEG=$(for i in $deg; do echo -n "/dev/mapper/rkim$i "; done)
		if sudo "$MDADM" --assemble $MD --run $DEG >/dev/null 2>&1; then
			rk_fail "I8: $nm missing without the log STARTED"
			sudo "$MDADM" --stop $MD >/dev/null 2>&1
		else
			rk_pass "I8: $nm missing without the log refused"
		fi
		rk_dmesg_clear
		if sudo "$MDADM" --assemble $MD --run --intent-log=/dev/mapper/rkil2 $DEG >/dev/null 2>&1; then
			v=$(it_verify $MD "$IT_DIR/truth")
			l=$(sudo dmesg | grep -o 'intent log: [0-9]* live entries.*settle errors' | tail -1)
			case "$v" in
			*" wrong 0") rk_pass "I8: $nm missing on 1 of 3 log devices, $v ($l)" ;;
			*) rk_fail "I8: $nm missing: WRONG data: $v ($l)" ;;
			esac
			sudo "$MDADM" --stop $MD >/dev/null 2>&1
		else
			rk_fail "I8: $nm missing refused with a current log device: $(sudo dmesg | grep -E 'intent|md/raid' | tail -2 | tr '\n' ' ')"
		fi
	done
else
	rk_fail "I8: create"
fi
it_teardown
sudo rm -rf "$IT_DIR/img" "$IT_DIR/img0" "$IT_DIR/truth"
IT_M=2

echo "== I12: full stash with the log, a read-write start"
# the stash and the log's settle at one start, on the same stripes: every
# block reads as its old or new value or as an error.  (The read-only
# truth is no oracle here: a stash puts a stripe right at its old version
# too.  The log lists stripes whose writes had ended, so errors remain:
# notes/md-kmec/i12-2026-12-03.)
it_files "$IT_DIR/live"
it_attach "$IT_DIR/live" || { rk_fail "I12: setup"; rk_summary; exit 1; }
it_drop_cfg
sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
if it_create --lost-list=stash --intent-log=$LOGS; then
	IT_TRIM=0 IT_PAT=1 it_crash
	sudo mkdir -p "$IT_DIR/img0" && sudo cp --sparse=always "$IT_DIR"/img/* "$IT_DIR/img0/"
	for deg in "0 1 2 4 5 6 8 9" "0 1 2 3 4 5 6 8 9" "0 1 2 3 4 5 6 7 8"; do
		nm=$((10 - $(echo $deg | wc -w)))
		it_teardown
		sudo cp --sparse=always "$IT_DIR"/img0/* "$IT_DIR/img/"
		it_attach "$IT_DIR/img" || { rk_fail "I12: setup"; rk_summary; exit 1; }
		it_drop_cfg
		DEG=$(for i in $deg; do echo -n "/dev/mapper/rkim$i "; done)
		rk_dmesg_clear
		if sudo "$MDADM" --assemble $MD --run --intent-log=$LOGS $DEG >/dev/null 2>&1; then
			# (an error when it started read-write already)
			sudo "$MDADM" --readwrite $MD >/dev/null 2>&1
			rk_wait_idle
			v=$(it_verify_ab $MD)
			l=$(sudo dmesg | grep -o 'intent log: [0-9]* live entries, [0-9]* stripes, [0-9]* blocks' | tail -1)
			b=$(echo "$l" | sed -n 's/.* \([0-9]*\) blocks$/\1/p')
			a=$(grep -o 'applied_new [0-9]* applied_old [0-9]*' /sys/block/$(basename $MD)/md/rk_stash)
			case "$v" in
			*" wrong 0")
				if [ "${b:-0}" -gt 0 ] && [ "${a#applied_new }" != "0 applied_old 0" ]; then
					rk_pass "I12: $nm missing: $v ($l; $a)"
				else
					rk_fail "I12: $nm missing: the case did not arise ($l; $a)"
				fi ;;
			*) rk_fail "I12: $nm missing: WRONG data: $v ($l; $a)" ;;
			esac
			it_dmesg_keep "I12-$nm-$(echo $deg | tr -d ' ')"
			sudo "$MDADM" --stop $MD >/dev/null 2>&1
		else
			rk_fail "I12: $nm missing: the start failed: $(sudo dmesg | grep -E 'intent|stash|md/raid' | tail -2 | tr '\n' ' ')"
			sudo "$MDADM" --stop $MD >/dev/null 2>&1
		fi
	done
else
	rk_fail "I12: create"
fi
rk_dmesg_window_close
it_drop_cfg
it_teardown
sudo rm -rf "$IT_DIR/img" "$IT_DIR/img0" "$IT_DIR/truth"

echo "== I4: --update=intent-log on an array created without it"
it_files "$IT_DIR/u"
it_attach "$IT_DIR/u" || { rk_fail "I4: setup"; rk_summary; exit 1; }
it_drop_cfg
if it_create --lost-list=stash-meta; then
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	rk_dmesg_clear
	if sudo "$MDADM" --assemble $MD --run --update=intent-log --intent-log=$LOGS $MEMS >/dev/null 2>&1 &&
	   sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 3 of 3 devices' &&
	   sudo "$MDADM" --examine /dev/mapper/rkim0 | grep -q 'Intent Log : on'; then
		rk_pass "I4: --update=intent-log: the log runs on 3 of 3 devices"
	else
		rk_fail "I4: --update=intent-log: $(sudo dmesg | grep -E 'intent' | tail -1)"
	fi
else
	rk_fail "I4: create without the log"
fi

echo "== I6: a second --update=intent-log needs --force"
sudo "$MDADM" --stop $MD >/dev/null 2>&1
if sudo "$MDADM" --assemble $MD --run --update=intent-log --intent-log=$LOGS $MEMS >/dev/null 2>&1; then
	rk_fail "I6: this array's own log re-initialized without --force"
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
else
	rk_pass "I6: re-initializing this array's own log refused without --force"
fi
sudo "$MDADM" --stop $MD >/dev/null 2>&1
rk_dmesg_clear
if sudo "$MDADM" --assemble $MD --run --force --update=intent-log --intent-log=$LOGS $MEMS >/dev/null 2>&1 &&
   sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 3 of 3 devices'; then
	rk_pass "I6: with --force: a new log on 3 of 3 devices"
else
	rk_fail "I6: --force --update=intent-log: $(sudo dmesg | grep -E 'intent' | tail -1)"
fi

echo "== I5: a device that is not this array's log is left out"
sudo "$MDADM" --stop $MD >/dev/null 2>&1
sudo dd if=/dev/zero of=/dev/mapper/rkil2 bs=4k count=1 oflag=direct status=none
rk_dmesg_clear
if sudo "$MDADM" --assemble $MD --run --intent-log=$LOGS $MEMS >/dev/null 2>&1 &&
   sudo dmesg | grep -q 'rkil2: not a log device of this array' &&
   sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 2 of 3 devices'; then
	rk_pass "I5: the foreign device left out, the log runs on the other 2"
else
	rk_fail "I5: $(sudo dmesg | grep -E 'intent' | tail -2 | tr '\n' ' ')"
fi
sudo "$MDADM" --stop $MD >/dev/null 2>&1

echo "== I13: more arrays than the kernel keeps log devices for (32)"
it_drop_cfg
sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
cfg() { echo "$1" | sudo tee $P/intent_log >/dev/null 2>&1; }
cfg_has() { sudo grep -q "^$1=" $P/intent_log; }
cfg_n() { sudo cat $P/intent_log | wc -l; }
fake() { printf '%032x' "$1"; }
it_new() {	# a new array on the same members; UN = its UUID
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
	rk_dmesg_clear
	it_create --lost-list=stash-meta --intent-log=$LOGS || return 1
	UN=$(sudo "$MDADM" --detail $MD | awk '/UUID/{print $3}' | tr -d :)
	sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 3 of 3 devices'
}
if it_new; then
	# A: started, stopped, then a start that is refused (3 of 10 missing)
	ua=$UN
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo "$MDADM" --assemble $MD --run --force --intent-log=$LOGS $(echo $MEMS | cut -d' ' -f1-7) >/dev/null 2>&1 &&
		rk_fail "I13: setup: started with 3 of 10 members missing at m=2"
	# A2: refused by md itself, after raidkm took it (no bitmap superblock)
	it_new; ua2=$UN
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	bo=$(sudo "$MDADM" --examine ${MEMS%% *} | awk '/Internal Bitmap/{n += $4} /Super Offset/{n += $4} END{print n}')
	for d in $MEMS; do sudo dd if=/dev/zero of=$d bs=512 seek=$bo count=8 oflag=direct status=none; done
	rk_dmesg_clear
	if sudo "$MDADM" --assemble $MD --run --force --intent-log=$LOGS $MEMS >/dev/null 2>&1 ||
	   ! sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 3 of 3 devices'; then
		rk_fail "I13: setup: not refused after the log was up: $(sudo dmesg | tail -1)"
	fi
	# 29 arrays still to start, and B, started: the table is full
	for i in $(seq 29); do cfg "$(fake $i)=/dev/none$i"; done
	it_new; ub=$UN
	if [ "$(cfg_n)" = 32 ] && cfg_has $ua && cfg_has $ub && it_new &&
	   [ "$(cfg_n)" = 32 ] && cfg_has $UN && ! cfg_has $ub && cfg_has $ua && cfg_has $ua2; then
		rk_pass "I13: table full: a new array has its log, in the place of one that started, not of those refused before it"
	else
		rk_fail "I13: table full, $(cfg_n) entries: $(sudo dmesg | grep intent | tail -1)"
	fi
	# the running array's entry goes next, then the refused ones' (with a
	# message), then none: only arrays still to start are left
	if cfg "$(fake 30)=/dev/none30" && ! cfg_has $UN && cfg_has $ua && cfg_has $ua2 &&
	   cfg "$(fake 31)=/dev/none31" && ! cfg_has $ua && cfg_has $ua2 &&
	   cfg "$(fake 32)=/dev/none32" && ! cfg_has $ua2 &&
	   sudo dmesg | grep -q "given for array $ua, whose start failed, are dropped" &&
	   sudo dmesg | grep -q "given for array $ua2, whose start failed, are dropped"; then
		rk_pass "I13: refused arrays' devices (by raidkm, by md) go last, and the kernel log says so"
	else
		rk_fail "I13: refused array: $(sudo cat $P/intent_log | tr '\n' ' ')"
	fi
	if ! cfg "$(fake 33)=/dev/none33" && cfg "$(fake 5)=/dev/other5" &&
	   [ "$(sudo grep -c '=/dev/none' $P/intent_log)" = 31 ] &&
	   sudo grep -q "^$(fake 5)=/dev/other5\$" $P/intent_log; then
		rk_pass "I13: the devices of an array still to start are never dropped for another's"
	else
		rk_fail "I13: entries: $(sudo cat $P/intent_log | tr '\n' ' ')"
	fi
	if sudo dd if=/dev/urandom of=$MD bs=1M count=4 oflag=direct conv=nocreat status=none &&
	   sudo "$MDADM" --stop $MD >/dev/null 2>&1; then
		rk_pass "I13: a running array works on without its entry"
	else
		rk_fail "I13: writes or stop after the entry went"
	fi
else
	rk_fail "I13: create"
fi
sudo "$MDADM" --stop $MD >/dev/null 2>&1
it_drop_cfg
it_teardown

echo "== I9: every device fails"
it_attach "$IT_DIR/u" || { rk_fail "I9: setup"; rk_summary; exit 1; }
sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
if it_create --lost-list=stash-meta --intent-log=$LOGS --force; then
	sudo fio --name=w9 --filename=$MD --direct=1 --ioengine=libaio --rw=randwrite --bs=4k \
		--iodepth=32 --runtime=40 --time_based >/dev/null 2>&1 &
	fp=$!
	sleep 3
	for d in $(seq 0 9 | sed 's/^/rkim/') rkil0 rkil1 rkil2; do
		z=$(sudo blockdev --getsz /dev/mapper/$d)
		echo "0 $z error" | sudo dmsetup load $d
		sudo dmsetup suspend --noflush --nolockfs $d && sudo dmsetup resume --noudevsync $d
	done
	for i in $(seq 1 60); do kill -0 $fp 2>/dev/null || break; sleep 1; done
	if kill -0 $fp 2>/dev/null; then
		rk_fail "I9: the writes still wait 60 s after every device failed"
	else
		rk_pass "I9: the writes failed within ${i} s"
	fi
	if timeout 40 sudo "$MDADM" --stop $MD >/dev/null 2>&1; then
		rk_pass "I9: the array stops"
	else
		rk_fail "I9: the array does not stop"
	fi
	wait $fp 2>/dev/null
else
	rk_fail "I9: create"
fi
rk_dmesg_window_close
it_drop_cfg
it_teardown
sudo rm -rf "$IT_DIR/u"

echo "== I10: every device failed, then back"
it_files "$IT_DIR/u"
it_attach "$IT_DIR/u" || { rk_fail "I10: setup"; rk_summary; exit 1; }
sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
if [ -e $P/il_test_dead_ms ] && it_create --lost-list=stash-meta --intent-log=$LOGS --force; then
	rk_wait_idle
	echo 6000 | sudo tee $P/il_test_dead_ms >/dev/null
	sudo fio --name=w10 --filename=$MD --direct=1 --ioengine=libaio --rw=write --bs=512k \
		--iodepth=8 --runtime=30 --time_based >/dev/null 2>&1 &
	fp=$!
	sleep 3
	rk_dmesg_window_close
	rk_dmesg_clear		# I9 may have logged the same message
	# with a log unit in flight -- the log devices held first, so there is
	# one: they fail first, then the members, as the log tries to record it
	for d in $(seq 0 9 | sed 's/^/rkim/') rkil0 rkil1 rkil2; do
		sudo dmsetup table /dev/mapper/$d > "$IT_DIR/t.$d"
	done
	for g in "rkil0 rkil1 rkil2" "$(seq -s ' ' -f 'rkim%.0f' 0 9)"; do
		pids=()
		for d in $g; do
			sudo dmsetup suspend --noflush --nolockfs $d & pids+=($!)
		done
		wait "${pids[@]}"
		sleep 0.5
	done
	for d in $(seq 0 9 | sed 's/^/rkim/') rkil0 rkil1 rkil2; do
		z=$(sudo blockdev --getsz /dev/mapper/$d)
		echo "0 $z error" | sudo dmsetup load $d
	done
	for d in rkil0 rkil1 rkil2 $(seq 0 9 | sed 's/^/rkim/'); do
		sudo dmsetup resume --noudevsync $d
	done
	for i in $(seq 1 50); do	# md holds every member failed, the writes wait
		sudo dmesg | grep -q 'every member failed, the log is off' && break
		sleep 0.1
	done
	for d in $(seq 0 9 | sed 's/^/rkim/') rkil0 rkil1 rkil2; do
		sudo dmsetup load $d "$IT_DIR/t.$d"
		sudo dmsetup suspend --noflush --nolockfs $d && sudo dmsetup resume --noudevsync $d
	done
	sync
	a=$(for i in $(seq 0 9); do sudo md5sum "$IT_DIR/u/m$i.img"; done | md5sum)
	for i in $(seq 1 60); do kill -0 $fp 2>/dev/null || break; sleep 1; done
	kill -0 $fp 2>/dev/null && rk_fail "I10: the writes still wait"
	b=$(for i in $(seq 0 9); do sudo md5sum "$IT_DIR/u/m$i.img"; done | md5sum)
	if ! sudo dmesg | grep -q 'every member failed, the log is off'; then
		rk_fail "I10: the case did not arise"
	elif [ "$a" = "$b" ]; then
		rk_pass "I10: no write reached a member that came back after the log went off"
	else
		rk_fail "I10: member data CHANGED after the log went off (unlogged writes landed)"
	fi
	echo 0 | sudo tee $P/il_test_dead_ms >/dev/null
	timeout 40 sudo "$MDADM" --stop $MD >/dev/null 2>&1
else
	rk_fail "I10: create"
fi
rk_dmesg_window_close
it_drop_cfg
it_teardown
sudo rm -rf "$IT_DIR/u" "$IT_DIR"/t.*

echo "== I7: 17 log devices"
it_files "$IT_DIR/u"
sudo truncate -s 576M "$IT_DIR/u/many.img"
it_attach "$IT_DIR/u" || { rk_fail "I7: setup"; rk_summary; exit 1; }
l=$(sudo losetup --direct-io=on -f --show "$IT_DIR/u/many.img")
many=
for i in $(seq 0 17); do
	echo "0 65536 linear $l $((i * 65536))" | sudo dmsetup create rkil-many-devices-$i
	many=$many${many:+,}/dev/mapper/rkil-many-devices-$i
done
m17=${many%,*}
sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
if it_create --lost-list=stash-meta --intent-log=$many; then
	rk_fail "I7: 18 log devices accepted"
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
else
	rk_pass "I7: 18 log devices refused"
fi
sudo "$MDADM" --zero-superblock $MEMS >/dev/null 2>&1
rk_dmesg_clear
if it_create --lost-list=stash-meta --intent-log=$m17 &&
   sudo dmesg | grep -q 'intent log 0x[0-9a-f]* on 17 of 17 devices'; then
	rk_pass "I7: the log runs on 17 of 17 devices (a list of ${#m17} characters)"
else
	rk_fail "I7: create with 17: $(sudo dmesg | grep -E 'intent' | tail -1)"
fi
sudo dd if=/dev/urandom of=$MD bs=1M count=8 oflag=direct status=none
sudo "$MDADM" --stop $MD >/dev/null 2>&1
rk_dmesg_clear
if sudo "$MDADM" --assemble $MD --run --intent-log=${m17##*,} $MEMS >/dev/null 2>&1 &&
   sudo dmesg | grep 'intent log 0x[0-9a-f]* on 1 of 17 devices' | grep -qv 'not trusted'; then
	rk_pass "I7: the log is trusted from the 17th device alone"
else
	rk_fail "I7: the 17th alone: $(sudo dmesg | grep -E 'intent' | tail -1)"
fi
sudo "$MDADM" --stop $MD >/dev/null 2>&1
it_drop_cfg
it_teardown

rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel WARN/BUG during the run" \
			|| rk_fail "kernel WARN/BUG during the run"
rk_summary
