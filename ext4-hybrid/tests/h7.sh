#!/bin/bash
# h7.sh: small overwrites while the filesystem grows online in many steps, the padding limit changes all the time (a write must never be left waiting), and swapon looks at a file
# that has just been written.  No hang, no crash, data right, filesystem clean.
. $(dirname $(readlink -f $0))/env.sh; S=/dev/shm/h7; MD=/dev/md186; MNT=/mnt/h7; P=/sys/module/ext4/parameters;
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { swapoff $MNT/swap 2>/dev/null; umount $MNT 2>/dev/null; $MDADM --stop $MD >/dev/null 2>&1; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT; grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }
rmmod ext4 2>/dev/null; insmod $KO || exit 1; dmesg -C; echo "module $(modinfo -F srcversion $KO)"
L=(); for i in $(seq 0 9); do truncate -s 260M $S/d$i; L+=($(losetup -f --show $S/d$i)); done
$MDADM --create $MD --run --force --level=raidkm --parity-count=2 --raid-devices=10 --chunk=128 --layout=rotating --bitmap=internal --lost-list=stash --assume-clean "${L[@]}" >$S/c.log 2>&1 || { cat $S/c.log; exit 1; }
echo "== $(date -u +%T)"; mkfs.ext4 -q -F -b 4096 -g 8192 -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0,resize=2000000 -J size=16 $MD 98304; mount $MD $MNT || exit 1
F="--name=f --directory=$MNT --size=25M --numjobs=8 --direct=1 --randrepeat=0 --verify=crc32c --verify_fatal=1 --group_reporting"; echo 0 > $P/hyb_on; fio $F --rw=write --bs=1M --do_verify=0 >/dev/null; sync; echo 0 > $P/hyb_stat; echo 1 > $P/hyb_on; g0=$(stat -fc %b $MNT)
(while :; do echo 100000 > $P/hyb_pad_pct; echo 100 > $P/hyb_pad_pct; echo 0 > $P/hyb_pad_pct; done) & K=$!
(for n in $(seq 106496 8192 458752); do resize2fs $MD $n >>$S/rs.log 2>&1 || echo "resize to $n failed" >>$S/rs.err; sleep .25; done) & R=$!
e=0; while kill -0 $R 2>/dev/null; do timeout 40 fio $F --rw=randwrite --bssplit=4k/60:12k/20:32k/20 --verify_interval=4k --ioengine=psync >$S/fio.log 2>&1 || { e=1; break; }; done; wait $R; kill $K; wait $K 2>/dev/null
ok $e "overwrites read back, none left waiting"; grep -m2 -iE 'verify:|error=' $S/fio.log; g1=$(stat -fc %b $MNT); [ ! -e $S/rs.err ] && [ $g1 -gt $((g0 * 3)) ]; ok $? "grown online from $g0 to $g1 blocks in $(grep -c 'is now' $S/rs.log) steps $(head -1 $S/rs.err 2>/dev/null)"
echo 100000 > $P/hyb_pad_pct; e=0; for r in $(seq 12); do rm -f $MNT/swap; dd if=/dev/zero of=$MNT/swap bs=1M count=24 oflag=direct status=none; chmod 600 $MNT/swap; mkswap $MNT/swap >/dev/null; sync
  fio --name=s --filename=$MNT/swap --size=20M --offset=1M --io_size=8M --direct=1 --ioengine=libaio --iodepth=32 --rw=randwrite --bs=4k --randrepeat=0 >/dev/null 2>&1; swapon $MNT/swap || { e=1; break; }; swapoff $MNT/swap; done; ok $e "swapon right after async overwrites, 12 times"; rm -f $MNT/swap
echo "     $(tr '\n' ' ' < $P/hyb_stat)"; md5sum $MNT/f.* > $S/a; umount $MNT; e2fsck -fn $MD >$S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; mount $MD $MNT; md5sum -c --quiet $S/a; ok $? "same data after a new mount"; umount $MNT
x=$(dmesg | grep -iE 'ext4-fs (error|warn)|BUG|WARNING|Call Trace|restarted|hung'); [ -z "$x" ]; ok $? "nothing in the kernel log $(echo "$x" | head -3)"; echo "==== h7: $pass passed, $fail failed ===="
