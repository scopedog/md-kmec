#!/bin/bash
# h1.sh: hybrid small writes, correct?  8+2 raidkm --lost-list=stash on loop devices in RAM.  For each case (padding limit : block size : engine):
# random overwrites with verify (meanwhile the caches are dropped again and again, and another ext4 with the same stripe width is written), free block count, the allocator's own count (padding given back), e2fsck, everything again after a new mount.
. $(dirname $(readlink -f $0))/env.sh; S=${S:-/dev/shm/h1}; MD=/dev/md180; MNT=/mnt/h1; P=/sys/module/ext4/parameters; SZ=${SZ:-100M}
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { umount $MNT $MNT.b 2>/dev/null; $MDADM --stop $MD >/dev/null 2>&1; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT $MNT.b;
grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }
rmmod ext4 2>/dev/null; modprobe -a jbd2 mbcache; insmod $KO || exit 1; dmesg -C; echo "module $(modinfo -F srcversion $KO)"
truncate -s 200M $S/b; LB=$(losetup -f --show $S/b); mkfs.ext4 -q -F -b 4096 -E stride=32,stripe_width=256 $LB
L=(); for i in $(seq 0 9); do truncate -s 260M $S/d$i; L+=($(losetup -f --show $S/d$i)); done
$MDADM --create $MD --run --force --level=raidkm --parity-count=2 --raid-devices=10 --chunk=128 --layout=rotating --bitmap=internal --lost-list=stash --assume-clean "${L[@]}" >$S/c.log 2>&1 || { cat $S/c.log; echo "no array"; exit 1; }
st() { awk -v k=$1 '$1==k{print $2}' $P/hyb_stat; }
incore() { awk '/^#[0-9]/{sub(/^#[0-9]+ *:/, ""); s+=$1}END{print s}' /proc/fs/ext4/md180/mb_groups; }
[ -n "$CASES" ] || CASES="100:4k:psync 100:4k:libaio 100:16k:libaio 100000:4k:psync 100000:20k:libaio 100:64k:libaio 0:12k:libaio 100:mix:libaio 100000:mix:psync"
for c in $CASES; do IFS=: read pct bs eng <<< "$c"; echo "== padding limit $pct%, $bs, $eng $(date -u +%T)"
  mkfs.ext4 -q -F -b 4096 -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0 -J size=32 $MD && mount $MD $MNT || { ok 1 mount; break; }
  F="--directory=$MNT --size=$SZ --direct=1 --ioengine=$eng --numjobs=8 --group_reporting --verify=crc32c --verify_fatal=1 --name=f --randrepeat=0"; [ $eng != psync ] && F="$F --iodepth=8"
  B="--bs=$bs"; [ $bs = mix ] && B="--bssplit=4k/40:16k/20:64k/20:1M/20 --verify_interval=4k"; [ $bs = 12k ] && F="${F/$SZ/96M}"
  echo 0 > $P/hyb_on; fio $F --rw=write --bs=1M --do_verify=0 >/dev/null || ok 1 fill; sync; fr=$(stat -fc %f $MNT); u0=$(stat -c %b $MNT/f.* | awk "{s+=\$1}END{print s/8}")
  echo $pct > $P/hyb_pad_pct; echo 0 > $P/hyb_stat; echo 1 > $P/hyb_on; r0=$(grep -oE 'records? [0-9]+' /sys/block/md180/md/rk_stash | head -1)
  f=$(ls $MNT/f.* | head -1); dd if=$f of=$f bs=4k count=1 iflag=direct oflag=direct conv=notrunc status=none	# the first filesystem with a hybrid write is the one
  mount $LB $MNT.b; G="--name=b --directory=$MNT.b --size=60M --direct=1 --ioengine=libaio --iodepth=4 --verify=crc32c --verify_fatal=1"; fio $G --rw=write --bs=1M --do_verify=0 >/dev/null 2>&1
  (while :; do echo 3 > /proc/sys/vm/drop_caches; sleep .1; done) & DP=$!; fio $G --rw=randwrite --bs=4k --loops=2 >$S/fiob.log 2>&1 & BP=$!
  fio $F --rw=randwrite $B >$S/fio.log 2>&1; ok $? "random overwrites read back, caches dropped meanwhile"; grep -m2 -iE 'verify|error' $S/fio.log
  wait $BP; ok $? "the other filesystem's overwrites read back"; grep -m2 -iE 'verify|error' $S/fiob.log; kill $DP; wait $DP 2>/dev/null; umount $MNT.b; e2fsck -fn $LB >/dev/null 2>&1; ok $? "the other filesystem is clean"
  echo "     $(tr '\n' ' ' < $P/hyb_stat)"; tr '\n' ' ' < /sys/block/md180/md/rk_stash | cut -c1-400; echo
  sync; sleep 1.2; sync; sleep .3; u1=$(stat -c %b $MNT/f.* | awk "{s+=\$1}END{print s/8}"); f1=$(stat -fc %f $MNT)
  [ $((fr - f1)) = $((u1 - u0)) ]; ok $? "free blocks: $((fr - f1)) fewer, the files' extent trees $((u1 - u0)) more"
  d=$(( $(stat -fc %f $MNT) - $(incore) )); [ $d -ge 0 ] && [ $d -le 512 ]; ok $? "allocator: $d blocks free on disk but not to be had (an open row at most)"
  [ $(st errors) = 0 ] && [ $(st restarts) = 0 ] && [ $(( $(st cow) )) -gt 100 ]; ok $? "copy-on-write used, no error, no split transaction"
  md5sum $MNT/f.* > $S/a; umount $MNT; e2fsck -fn $MD > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"
  mount $MD $MNT; md5sum -c --quiet $S/a; ok $? "same data after a new mount"; umount $MNT; done
echo check > /sys/block/md180/md/sync_action; while [ "$(cat /sys/block/md180/md/sync_action)" != idle ]; do sleep .2; done; [ "$(cat /sys/block/md180/md/mismatch_cnt)" = 0 ]; ok $? "parity check: mismatch $(cat /sys/block/md180/md/mismatch_cnt)"
x=$(dmesg | grep -iE 'ext4-fs (error|warn)|BUG|WARNING|Call Trace|restarted'); [ -z "$x" ]; ok $? "nothing in the kernel log $(echo "$x" | head -3)"
echo "==== h1: $pass passed, $fail failed ===="
