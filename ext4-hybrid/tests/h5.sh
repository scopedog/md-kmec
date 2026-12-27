#!/bin/bash
# h5.sh: small writes whose new blocks lie on both sides of the end of a block group.  Each group has its own bitmap: an extent over the end would mark
# one bit past the bitmap (another page's memory when a group has 32768 blocks) and leave block 0 of the next group free.  4 KiB writes in between put the
# 64 KiB ones (2 stripes) out of step with the rows, so that group ends are met.  GS = blocks per group; KO = module (control: the one without the fix, GS=8192 only).
. $(dirname $(readlink -f $0))/env.sh; S=/dev/shm/h5; MD=/dev/md184; MNT=/mnt/h5; P=/sys/module/ext4/parameters;
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { umount $MNT 2>/dev/null; $MDADM --stop $MD >/dev/null 2>&1; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT; grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }
rmmod ext4 2>/dev/null; insmod $KO || exit 1; dmesg -C; echo "module $(modinfo -F srcversion $KO)"
L=(); for i in $(seq 0 9); do truncate -s 260M $S/d$i; L+=($(losetup -f --show $S/d$i)); done
$MDADM --create $MD --run --force --level=raidkm --parity-count=2 --raid-devices=10 --chunk=128 --layout=rotating --bitmap=internal --lost-list=stash --assume-clean "${L[@]}" >$S/c.log 2>&1 || { cat $S/c.log; exit 1; }
s() { awk -v k=$1 '$1==k{print $2}' $P/hyb_stat; }
for c in ${CASES:-8192:100000 32768:100000 8192:100}; do IFS=: read GS pct <<< "$c"; echo "== $GS blocks a group, padding limit $pct% $(date -u +%T)"
  mkfs.ext4 -q -F -b 4096 -g $GS -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0 -J size=32 $MD; mount $MD $MNT || { ok 1 mount; break; }
  F="--name=f --filename=$MNT/f --size=600M --direct=1 --randrepeat=0 --verify=crc32c --verify_fatal=1"; echo 0 > $P/hyb_on; fio $F --rw=write --bs=1M --do_verify=0 >/dev/null; sync; fr=$(stat -fc %f $MNT); u0=$(stat -c %b $MNT/f)
  echo $pct > $P/hyb_pad_pct; echo 100000 > $P/hyb_pad_pct; echo 0 > $P/hyb_stat; echo 1 > $P/hyb_on; dd if=$MNT/f of=$MNT/f bs=4k count=1 iflag=direct oflag=direct conv=notrunc status=none; echo $pct > $P/hyb_pad_pct
  for r in 1 2 3 4 5 6 7 8; do fio $F --rw=randwrite --bssplit=64k/85:4k/15 --verify_interval=4k >$S/fio.log 2>&1 || break; g=$(s group_ends); [ $r -ge 2 ] && [ "${g:-1}" -gt 0 ] && break	# few group ends when they are far apart: until one was met
    echo 100000 > $P/hyb_pad_pct; dd if=$MNT/f of=$MNT/f bs=4k count=1 iflag=direct oflag=direct conv=notrunc status=none; echo $pct > $P/hyb_pad_pct; done
  ! grep -m2 -iE 'verify:|error=' $S/fio.log; ok $? "random 64 and 4 KiB overwrites read back, $r rounds"
  g=$(s group_ends); [ "${g:-0}" -gt 0 ]; ok $? "group ends met: ${g:-not counted}, cow $(s cow)"; sync; sleep 1.2; sync; sleep .3
  [ $((fr - $(stat -fc %f $MNT))) = $(( ($(stat -c %b $MNT/f) - u0) / 8 )) ]; ok $? "free blocks as many as before, but for the extent tree"
  umount $MNT; e2fsck -fn $MD >$S/fsck 2>&1; ok $? "e2fsck: $(grep -m1 'Block bitmap diff' $S/fsck | cut -c1-90) $(tail -1 $S/fsck)"; done
x=$(dmesg | grep -iE 'ext4-fs (error|warn)|BUG|WARNING|Call Trace|restarted'); [ -z "$x" ]; ok $? "nothing in the kernel log $(echo "$x" | head -3)"; echo "==== h5: $pass passed, $fail failed ===="
