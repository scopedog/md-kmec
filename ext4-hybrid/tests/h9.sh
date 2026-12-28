#!/bin/bash
# h9.sh: overwrites that go the usual ext4 way (here: from memory that is not page aligned) and would overwrite whole stripes, so they are cut into pieces.  Data compared with a copy in
# memory, also for writes past the end; and a medium that fails in the middle of such a write: an error, and no block may get what belongs somewhere else.
. $(dirname $(readlink -f $0))/env.sh; S=/dev/shm/h9; DM=h9-test; D=/dev/mapper/$DM; MNT=/mnt/h9; P=/sys/module/ext4/parameters
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { umount $MNT 2>/dev/null; [ -e $D ] && dmsetup remove --retry $DM; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT; grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }
[ $H/piecew -nt $H/piecew.c ] || gcc -O2 -w -o $H/piecew $H/piecew.c || exit 1
rmmod ext4 2>/dev/null; insmod $KO || exit 1; dmesg -C; echo "module $(modinfo -F srcversion $KO)"; st() { awk -v k=$1 '$1==k{print $2}' $P/hyb_stat; }
truncate -s 1G $S/d; L=$(losetup -f --show $S/d); N=$((1 << 21)); dmsetup create $DM --table "0 $N linear $L 0" || exit 1
fresh() { mkfs.ext4 -q -F -b 4096 -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0 -J size=32 $D && mount $D $MNT || exit 1; echo 1 > $P/hyb_on; echo ${1:-5} > $P/hyb_reserve_pct; echo 0 > $P/hyb_stat; }
for how in "copy-on-write" "in place"; do echo "== the small ones between them: $how $(date -u +%T)"; fresh; [ -n "$ON" ] && echo $ON > $P/hyb_on; [ "$how" = "in place" ] && { fio --name=f --directory=$MNT --filename_format='f$jobnum' --numjobs=4 --size=16M --bs=4k --rw=write --direct=1 --ioengine=libaio --iodepth=32 --fallocate=none >/dev/null; echo 100 > $P/hyb_reserve_pct; }
  p=(); for i in 0 1 2 3; do $H/piecew rand $MNT/f$i 16 ${SEC:-10} $((RANDOM + i)) > $S/r$i 2>&1 & p+=($!); done; for i in 0 1 2 3; do wait ${p[$i]}; ok $? "$(cat $S/r$i)"; done
  n=$(st inplace_two_steps); [ $n -gt 50 ]; ok $? "cut in pieces: $n"; md5sum $MNT/f* > $S/a; umount $MNT; e2fsck -fn $D > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; mount $D $MNT; md5sum -c --quiet $S/a; ok $? "same data after a new mount"; umount $MNT; done
echo "== a file in one piece $(date -u +%T)"; fresh; echo 0 > $P/hyb_on; fio --name=f --filename=$MNT/f --size=8M --bs=1M --rw=write --direct=1 --fallocate=none >/dev/null; $H/piecew fill $MNT/f 2048; echo 1 > $P/hyb_on; echo 100 > $P/hyb_reserve_pct
for c in "40960 1 1 MiB across two rows" "512 1 1 MiB, the first and the last block not whole" "0 0 a whole row" "1048576 0 the next one"; do set -- $c; echo 0 > $P/hyb_stat; r=$($H/piecew over $MNT/f 256 $1); n=$(st inplace_two_steps); [[ $r == "returned 1048576 "* ]] && [ $n = $2 ]; ok $? "${c#* * } from $1 on: $r, cut in pieces: $n"; done
E=17592184995840; for i in $(seq 0 20); do rm -f $MNT/end; [ $i = 0 ] || dd if=/dev/zero of=$MNT/gap$i bs=4k count=$((i * 13)) oflag=direct status=none	# until they begin at a row, so that they fill stripes
  $H/piecew over $MNT/end 255 $E >/dev/null; w=$(filefrag -v -b4096 $MNT/end | awk -F: '$1+0==$1 && NF>4{split($3,a,"."); n++; if (a[1] % 256) n=9} END{print n+0}'); [ $w = 1 ] && break; done
echo 0 > $P/hyb_stat; r=$($H/piecew over $MNT/end 255 $E); n=$(st inplace_two_steps); [ $w = 1 ] && [[ $r == "returned 1044480 "* ]] && [ $n = 1 ]; ok $? "the last blocks that a file can have (try $i, at a row: $w): $r, cut in pieces: $n"
x=$(filefrag $MNT/f); [[ $x == *": 1 extent found" ]]; ok $? "$x"; c=$($H/piecew check $MNT/f 2048); [ $? = 0 ] && [[ $c == *", 512 new" ]]; ok $? "$c"; umount $MNT; e2fsck -fn $D > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"
echo "== an error in the middle $(date -u +%T)"; for bad in 2 10 17 31; do fresh; fio --name=f --filename=$MNT/f --size=128k --bs=32k --rw=write --direct=1 --fallocate=none >/dev/null; echo 100 > $P/hyb_reserve_pct; $H/piecew fill $MNT/f 32
  echo 0 > $P/hyb_stat; s=$(( $($H/piecew where $MNT/f $bad) * 8 )); dmsetup suspend $DM; dmsetup reload $DM --table "0 $s linear $L 0
$s 8 error
$((s + 8)) $((N - s - 8)) linear $L $((s + 8))"; dmsetup resume $DM; r=$($H/piecew over $MNT/f 32); dmsetup suspend $DM; dmsetup reload $DM --table "0 $N linear $L 0"; dmsetup resume $DM; echo 3 > /proc/sys/vm/drop_caches
  [[ $r == "returned -1"* ]] && [ $(st inplace_two_steps) -gt 0 ]; ok $? "block $bad fails: $r (in pieces: $(st inplace_two_steps))"; c=$($H/piecew check $MNT/f 32); ok $? "$c"; umount $MNT; e2fsck -fn $D > $S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; done
x=$(dmesg | grep -iE 'ext4-fs (error|warn)|BUG|WARNING|Call Trace|restarted|hung'); [ -z "$x" ]; ok $? "nothing in the kernel log $(echo "$x" | head -3)"; echo "==== h9: $pass passed, $fail failed ===="
