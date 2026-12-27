#!/bin/bash
# h10.sh: free blocks that must not be taken as they are.  (1) The block device's cache still holds old, dirty contents of them, as after metadata that was freed while it was written: it must not
# land on our data later.  (2) Their block group is found corrupt: writes go to other groups.  (3) A group is
# refused when the data is already in the new place: the write goes the usual way, no error.  KO = module (control: one without the fix).
. $(dirname $(readlink -f $0))/env.sh; S=/dev/shm/h10; MNT=/mnt/h10; P=/sys/module/ext4/parameters; V=/proc/sys/vm; OLD=$(cat $V/dirty_writeback_centisecs) OLDX=$(cat $V/dirty_expire_centisecs)
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { echo $OLD > $V/dirty_writeback_centisecs; echo $OLDX > $V/dirty_expire_centisecs; umount $MNT 2>/dev/null; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT; grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }
rmmod ext4 2>/dev/null; insmod $KO || exit 1; dmesg -C; echo "module $(modinfo -F srcversion $KO)"; st() { awk -v k=$1 '$1==k{print $2}' $P/hyb_stat; }
truncate -s 1G $S/d; D=$(losetup -f --show $S/d)
fresh() { mkfs.ext4 -q -F -b 4096 -N 2048 -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0 -J size=8 $D && mount $D $MNT || exit 1; echo 1 > $P/hyb_on; echo ${1:-5} > $P/hyb_reserve_pct; echo 0 > $P/hyb_stat; }
where() { filefrag -v -b4096 $1 | sed -nE 's/^ *[0-9]+: +[0-9]+\.\. *[0-9]+: +([0-9]+)\.\. *([0-9]+):.*/\1 \2/p'; }	# first and last block of each piece on the device
for name in "free stripes" "other free blocks"; do echo "== old contents in the cache, new data in $name $(date -u +%T)"; fresh
  # no free stripe, but a lot of free blocks: everything in use, then 7 of 8 chunks of each MiB given back
  [ "$name" = "free stripes" ] || { echo 0 > $P/hyb_on; fallocate -l $((($(stat -fc %f $MNT) - 16384) * 4096)) $MNT/full; dd if=/dev/zero of=$MNT/rest bs=64k oflag=direct status=none 2>/dev/null
    for i in $(seq 0 199); do fallocate -p -o $((i * 1048576 + 131072)) -l 917504 $MNT/full; done; echo 1 > $P/hyb_on; echo 1 > $P/hyb_reserve_pct; }; sync; sleep .5; sync
  echo 0 > $V/dirty_writeback_centisecs; echo 360000 > $V/dirty_expire_centisecs	# nobody writes them back before we say so
  dumpe2fs $D 2>/dev/null | sed -nE 's/^  Free blocks: (.+)/\1/p' | tr -d ' ' | tr ',' '\n' | awk -F- 'NF{e = $2 ? $2 : $1; print $1, e - $1 + 1}' | awk '{if (n + $2 > 40960) $2 = 40960 - n; if ($2 > 0) print; n += $2}' > $S/free
  while read b n; do tr '\0' '\377' < /dev/zero | dd of=$D bs=4k seek=$b count=$n iflag=fullblock conv=notrunc,nocreat status=none; done < $S/free
  F="--name=f --directory=$MNT --numjobs=4 --size=16M --bs=4k --direct=1 --ioengine=libaio --iodepth=8 --verify=crc32c --verify_fatal=1 --fallocate=none --group_reporting"; fio $F --rw=write --do_verify=0 >$S/fio.log 2>&1; ok $? "written: $(st new) small writes, $(st new_no_stripe) without a free stripe"
  for f in $MNT/f*; do where $f; done > $S/used; n=$(awk 'NR==FNR{a[NR]=$1; b[NR]=$1+$2-1; k=NR; next} {for (i=1;i<=k;i++) {l=$1>a[i]?$1:a[i]; h=$2<b[i]?$2:b[i]; if (h>=l) s+=h-l+1}} END{print s+0}' $S/free $S/used); [ $n -gt 4096 ] && { [ "$name" = "free stripes" ] || [ $(st new_no_stripe) -gt 4096 ]; }; ok $? "$n blocks of them where the cache has old contents"
  sync; blockdev --flushbufs $D; echo 3 > $V/drop_caches; fio $F --rw=read >$S/fio.log 2>&1; ok $? "the data is still there after the cache was written back"; grep -m1 -iE 'verify:|error=' $S/fio.log | cut -c1-160
  echo $OLD > $V/dirty_writeback_centisecs; echo $OLDX > $V/dirty_expire_centisecs; umount $MNT; e2fsck -fn $D > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; done
echo "== a group that is found corrupt $(date -u +%T)"; fresh; NF=${NF:-240}; dd if=/dev/urandom of=$MNT/v bs=64k count=4 oflag=direct status=none; echo 0 > $P/hyb_on
for i in $(seq 0 $((NF - 1))); do dd if=/dev/urandom of=$MNT/f$i bs=256k count=1 oflag=direct status=none; done; sync; read x y <<< "$(where $MNT/v)"; G=$((x / 32768)); umount $MNT
W() { dd if=/dev/urandom of=$1 bs=4k count=1 seek=$2 oflag=direct conv=notrunc,nocreat status=none 2>>$S/err; }
# one block of file v is marked free behind ext4's back, with the counters right: it is found out when v is deleted
n=$(dumpe2fs $D 2>/dev/null | awk -v g=$G '$1 == "Group" && $2 + 0 == g{f = 1} f && / free blocks, /{print $1; exit}')
printf 'freeb %d\nset_bg %d free_blocks_count %d\nset_bg %d checksum calc\n' $x $G $((n + 1)) $G > $S/cmd; debugfs -w -f $S/cmd $D >/dev/null 2>&1; mount $D $MNT; echo 1 > $P/hyb_on; echo 0 > $P/hyb_stat; : > $S/err
for i in $(seq 1 2 15); do W $MNT/f$i 60; done; b=$(where $MNT/f15 | awk 'NR==2{print $1}'); [ -n "$b" ] && [ $((b / 32768)) = $G ]; ok $? "the open row is in group $G, and so is the file with the free block"
rm $MNT/v; for i in $(seq 100); do sync; dmesg | grep -q "block bitmap corrupt" && break; sleep .1; done; dmesg | grep -q "block bitmap corrupt"; ok $? "found out: $(dmesg | grep -m1 -o 'group [0-9]*, .*corrupt')"
c0=$(st cow); e=0; for i in $(seq 16 $((NF - 1))); do W $MNT/f$i $((i % 2 ? 60 : 64)) || e=$((e+1)); done; c1=$(st cow); [ $e = 0 ] && [ $((c1 - c0)) -gt 100 ]; ok $? "overwrites and new blocks after that: $e failed, $((c1 - c0)) copy-on-write $(head -1 $S/err | cut -c1-120)"
n=0; for i in $(seq 17 2 $((NF - 1))); do b=$(where $MNT/f$i | awk 'NR==2{print $1}'); [ -n "$b" ] && [ $((b / 32768)) = $G ] && n=$((n+1)); done; [ $n = 0 ]; ok $? "$n of them in the corrupt group"
md5sum $MNT/f* > $S/a; umount $MNT; e2fsck -fy $D > $S/fsck 2>&1; e2fsck -fn $D > $S/fsck 2>&1; ok $? "e2fsck, after a repair: $(tail -1 $S/fsck)"; mount $D $MNT; md5sum -c --quiet $S/a; ok $? "same data after that"; umount $MNT
echo "== a group that is refused when the data is already there, 1 of 4 $(date -u +%T)"; for eng in psync libaio; do fresh; F="--name=f --directory=$MNT --numjobs=8 --size=24M --direct=1 --ioengine=$eng --iodepth=8 --verify=crc32c --verify_fatal=1 --verify_interval=4k --fallocate=none --group_reporting --randrepeat=0"; echo 128 > $P/hyb_test_err
  fio $F --rw=write --bs=16k >$S/fio.log 2>&1; ok $? "$eng, new data: read back, $(st new) copy-on-write, $(st usual_after_all) the usual way after all $(grep -m1 -iE 'verify:|error=' $S/fio.log | cut -c1-120)"
  u=$(st usual_after_all); fio $F --rw=randwrite --bssplit=4k/50:20k/25:64k/25 >$S/fio.log 2>&1; ok $? "$eng, overwrites: read back, $(st cow) copy-on-write, $(($(st usual_after_all) - u)) the usual way after all $(grep -m1 -iE 'verify:|error=' $S/fio.log | cut -c1-120)"
  [ $u -gt 100 ] && [ $(st usual_after_all) -gt $((u + 100)) ] && [ $(st errors) = 0 ]; ok $? "it was refused, $(st errors) errors"; echo 0 > $P/hyb_test_err; sync; md5sum $MNT/f* > $S/a; umount $MNT; e2fsck -fn $D > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; mount $D $MNT; md5sum -c --quiet $S/a; ok $? "same data after a new mount"; umount $MNT; done
x=$(dmesg | grep -iE 'BUG|WARNING|Call Trace|restarted|hung'); [ -z "$x" ]; ok $? "nothing else in the kernel log $(echo "$x" | head -3)"; echo "==== h10: $pass passed, $fail failed ===="
