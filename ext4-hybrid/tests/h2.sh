#!/bin/bash
# h2.sh: blocks freed and used again while an I/O that found them before is still in flight.  A small, nearly full filesystem, a commit every 0.1 s,
# reads held 250 ms on their way to the array (dm-delay), or in-place writes held 150 ms after their lookup.  Without the grace period it must fail, with it not.
. $(dirname $(readlink -f $0))/env.sh; S=/dev/shm/h2; MD=/dev/md181; MNT=/mnt/h2; P=/sys/module/ext4/parameters; T=${T:-8}
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { umount $MNT 2>/dev/null; dmsetup remove --retry h2d 2>/dev/null; $MDADM --stop $MD >/dev/null 2>&1; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT; gcc -O2 -pthread -w -o $H/racew $H/racew.c || exit 1; modprobe dm-delay || exit 1
grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }; rmmod ext4 2>/dev/null; modprobe -a jbd2 mbcache; insmod $KO || exit 1; dmesg -C
L=(); for i in $(seq 0 9); do truncate -s 100M $S/d$i; L+=($(losetup -f --show $S/d$i)); done
$MDADM --create $MD --run --force --level=raidkm --parity-count=2 --raid-devices=10 --chunk=128 --layout=rotating --bitmap=internal --lost-list=stash --assume-clean "${L[@]}" >$S/c.log 2>&1 || { cat $S/c.log; exit 1; }
sz=$(blockdev --getsz $MD)
for c in ${CASES:-reads:N reads:Y writes:N writes:Y all:Y}; do IFS=: read k srcu <<< "$c"; rd=0 hold=0 nr=48 nw=16 pct=100; unset SHARED; case $k in reads) rd=250;; writes) hold=150 nr=8 nw=32 pct=0; export SHARED=1;; all) rd=60 hold=60 nr=32 nw=32;; esac
  echo "== $k held, grace period $srcu $(date -u +%T)"; dmsetup create h2d --table "0 $sz linear $MD 0"; mkfs.ext4 -q -F -b 4096 -m 0 -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0 -J size=16 -N 100 /dev/mapper/h2d; mount /dev/mapper/h2d $MNT || { ok 1 mount; exit 1; }
  echo $srcu > $P/hyb_srcu_on; echo $pct > $P/hyb_pad_pct; echo 0 > $P/hyb_reserve_pct; echo 0 > $P/hyb_stat; echo 1 > $P/hyb_on; echo 0 > $P/hyb_test_hold_ms
  mb=$(( $(stat -fc %f $MNT) / 256 * ${FULL:-70} / 100 / 4 )); o=$(START="echo $hold > $P/hyb_test_hold_ms; dmsetup suspend --nolockfs h2d && dmsetup load h2d --table '0 $sz delay $MD 0 $rd $MD 0 0' && dmsetup resume h2d" timeout 60 $H/racew $MNT 4 $mb $T $nw $nr "dmsetup suspend --nolockfs h2d && dmsetup load h2d --table '0 $sz linear $MD 0' && dmsetup resume h2d; echo 0 > $P/hyb_test_hold_ms" 2>&1); r=$?; echo "$o" | sed 's/^/    /'; echo "    $(tr '\n' ' ' < $P/hyb_stat)"
  if [ $srcu = N ]; then [ $r = 1 ]; ok $? "without the grace period the race does show"; else [ $r = 0 ]; ok $? "every block right and up to date"; fi
  echo 0 > $P/hyb_test_hold_ms; echo Y > $P/hyb_srcu_on; echo 5 > $P/hyb_reserve_pct; umount $MNT; e2fsck -fn /dev/mapper/h2d > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; dmsetup remove --retry h2d; done
x=$(dmesg | grep -iE 'ext4-fs (error|warn)|BUG|WARNING|Call Trace|restarted'); [ -z "$x" ]; ok $? "nothing in the kernel log $(echo "$x" | head -3)"
echo "==== h2: $pass passed, $fail failed ===="
