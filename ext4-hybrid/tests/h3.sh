#!/bin/bash
# h3.sh: a power cut INSIDE md (every member frozen at its own moment), then a start without each member in turn; both ways of writing mixed.
# NOFREE=s: after s seconds no stripe counts as free any more, so every overwrite goes in place; SPLIT=N: whole stripes in one step (control: it must lose old data).
# case = arm:block size:writers:padding limit:% of O_DSYNC writes:hyb_sync:new.  new: the file starts empty (most writes are new data) on an array full of old data.  hyb: --lost-list=stash, copy-on-write or in place per write; churn of new small files fills the padding
# that was given back.  ctl: the same in place on --lost-list=stash-meta, where partial stripes of file data are NOT protected: it must show the write hole.  full: --lost-list=stash, all in place.  SEQ=1, MEM=512, AT=n: see crashw.c.
. $(dirname $(readlink -f $0))/env.sh; S=/var/tmp/h3$TAG; MD=/dev/md182; MNT=/mnt/h3; P=/sys/module/ext4/parameters; MB0=${MB:-60}; SZ=${SZ:-84M}
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
down() { pkill -x crashw; pkill -x churn; sleep .1; umount $MNT 2>/dev/null; $MDADM --stop $MD >/dev/null 2>&1; udevadm settle; for i in $(seq 0 9); do dmsetup remove --retry h3$i 2>/dev/null; done; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done
  for i in $(seq 50); do [ -z "$(losetup -nO BACK-FILE | grep "^$S/")$(dmsetup ls 2>/dev/null | grep ^h3)" ] && ! grep -q "^md182 " /proc/mdstat && return; [ $i = 50 ] && echo "  TEARDOWN"; sleep .1; $MDADM --stop $MD >/dev/null 2>&1; for l in $(dmsetup ls 2>/dev/null | grep -o "^h3[0-9]"); do dmsetup remove $l 2>/dev/null; done; done; }
attach() { local i l; for i in $(seq 0 9); do l=$(losetup -f --show $1/d$i) || return 1; dmsetup create h3$i --table "0 $(blockdev --getsz $l) linear $l 0" || return 1; done; }
mem() { for i in $(seq 0 9); do [ "$i" = "$1" ] || echo /dev/mapper/h3$i; done; }
grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }; rmmod ext4 2>/dev/null; modprobe -a jbd2 mbcache; insmod $KO || exit 1
U=/run/udev/rules.d/64-md-raid-assembly.rules; mkdir -p ${U%/*}; ln -sf /dev/null $U; udevadm control --reload
trap 'down; rm -rf $S; rm -f $U; udevadm control --reload' EXIT; down; rm -rf $S; mkdir -p $S/live $S/img $S/deg $MNT; gcc -O2 -pthread -w -o $H/crashw $H/crashw.c && gcc -O2 -w -o $H/churn $H/churn.c || exit 1; dmesg -C
declare -A E ID TB W SH
for c in $CASES; do IFS=: read arm bs nt pct ds hs nw <<< "$c"; unset NEW; MB=${MB0:-60}; BAL=${BALLAST:-65}; [ "$nw" = new ] && { export NEW=1; MB=${MBN:-160}; BAL=${BALLAST:-30}; }; export DSYNC=${ds:-0}; echo ${hs:-N} > $P/hyb_sync; echo "== $arm bs $bs, $nt writers, padding limit ${pct:-100}%, O_DSYNC ${ds:-0}% (${hs:-N}) $nw $(date -u +%T)"; down; rm -f $S/{live,img,deg}/* $S/st*; for i in $(seq 0 9); do truncate -s $SZ $S/live/d$i; done; attach $S/live || { ok 1 attach; exit 1; }
  ll=stash on=1; [ $arm = ctl ] && ll=stash-meta on=0; [ $arm = full ] && on=0
  $MDADM --create $MD --run --force --level=raidkm --parity-count=2 --raid-devices=10 --chunk=128 --layout=rotating --bitmap=internal --lost-list=$ll --assume-clean $(mem) >$S/c.log 2>&1 || { ok 1 "create: $(tail -1 $S/c.log)"; exit 1; }
  [ "$nw" = new ] && tr '\0' '\252' < /dev/zero | dd of=$MD bs=1M oflag=direct iflag=fullblock status=none 2>/dev/null
  mkfs.ext4 -q -F -b 4096 -N 4000 -E stride=32,stripe_width=256,lazy_itable_init=0,lazy_journal_init=0 -J size=16 $MD; echo 0 > $P/hyb_on; mount -o commit=1 $MD $MNT || { ok 1 mount; exit 1; }; echo 1 > /sys/fs/ext4/md182/mb_group_prealloc
  echo $([ "$nw" = new ] && [ $arm != hyb ] && echo 1 || echo 0) > $P/hyb_share; if [ "$nw" = new ]; then : > $MNT/f; else $H/crashw write $MNT/f $MB $bs 0 $S/st || ok 1 fill; fi; fallocate -l $(( $(stat -fc %f $MNT) * 4096 / 100 * BAL )) $MNT/ballast; sync; echo 0 > $P/hyb_stat; echo ${pct:-100} > $P/hyb_pad_pct; echo $on > $P/hyb_on; echo ${SPLIT:-Y} > $P/hyb_split; echo 5 > $P/hyb_reserve_pct; mkdir $MNT/c; $H/churn $MNT/c 1500 2>/dev/null &
  $H/crashw write $MNT/f $MB $bs $nt $S/st 2>$S/w.err & [ -z "$NOFREE" ] || { sleep $NOFREE; echo 100 > $P/hyb_reserve_pct; }; sleep ${CUT:-1}.$((3 + RANDOM % 7)); pgrep -x crashw >/dev/null && pgrep -x churn >/dev/null; ok $? "the writers run"
  p=(); for i in $(seq 0 9); do dmsetup suspend --noflush --nolockfs h3$i & p+=($!); done; wait "${p[@]}"; sleep .1; cp $S/st $S/st.cut; for i in $(seq 0 9); do cp --reflink=always $S/live/d$i $S/img/; done
  echo "  $(python3 -c "import struct;d=open('$S/st.cut','rb').read();x=list(struct.iter_unpack('4I',d));print(sum(a[0] for a in x),'writes issued,',sum(a[0]!=a[1] for a in x),'in flight')"); $(grep -E '^(cow|inplace_[a-z]*|padding_blocks|new|new_no_stripe|sync_moved|inplace_two_steps|inplace_waited) ' $P/hyb_stat | tr '\n' ' ')"
  for i in $(seq 0 9); do dmsetup load h3$i --table "0 $(blockdev --getsz /dev/mapper/h3$i) error"; done; for i in $(seq 0 9); do dmsetup resume --noudevsync h3$i; done; down; echo 0 > $P/hyb_on
  e=0 id=0 tb=0 n=0 mf=0 fs=0 bv=0 lo=0 sh=0 po=0 np=0
  for m in ${MEMBERS:-0 1 2 3 4 5 6 7 8 9}; do rm -f $S/deg/*; for i in $(seq 0 9); do cp --reflink=always $S/img/d$i $S/deg/; done; attach $S/deg || { ok 1 attach; continue; }
    $MDADM --assemble --run $MD $(mem $m) >$S/a.log 2>&1; [ "$(cat /sys/block/md182/md/degraded 2>/dev/null)" = 1 ] || { ok 1 "start without $m: $(tail -1 $S/a.log)"; down; continue; }
    dd if=$MD of=/dev/null bs=1M iflag=direct conv=noerror status=none 2>/dev/null; tb=$((tb + $(sed -n 's/^count //p' /sys/block/md182/md/rk_lost)))
    mount $MD $MNT 2>/dev/null || { mf=$((mf+1)); echo "    mount refused without $m: $(dmesg | grep -iE 'ext4|jbd2' | tail -1)"; down; continue; }
    [ $sh = 0 ] && sh=$(python3 - $MNT <<'PY'
import subprocess,sys,glob
def stripes(fs):
    s=set(); n=0
    for i in range(0,len(fs),200):
        for l in subprocess.run(['filefrag','-v']+fs[i:i+200],capture_output=True,text=True).stdout.splitlines():
            q=l.split(':')
            if len(q)>=4 and q[0].strip().isdigit():
                a,b=[int(x.strip(' .')) for x in q[2].split('..')]
                for x in range(a,b+1): s.add((x//256,x%32))
    return s
m=sys.argv[1]; print(len(stripes([m+'/f']) & stripes(sorted(glob.glob(m+'/c/c*')))))
PY
)
    o=$($H/crashw check $MNT/f $MB $bs $S/st.cut blocks); u=${o##*unreadable:}; o=${o%%$'\n'*}; [[ "$o" == *" 0 not a valid block"* ]] || { bv=$((bv+1)); echo "    INVALID without $m: $o"; }; [[ "$o" == *" 0 lost or impossible"* ]] || { lo=$((lo+1)); echo "    LOST without $m: $o"; }
    set -- $(echo "$u" | sed -n 's/^ \([0-9]*\) blocks, \([0-9]*\).*/\1 \2/p'); e=$((e+$1)); id=$((id+$2)); n=$((n+1))
    if [ $arm = hyb ] && [ $((n % 5)) = 1 ]; then echo 1 > $P/hyb_on; echo ${pct:-100} > $P/hyb_pad_pct	# life goes on without the member: new overwrites of both kinds, then the untouched file again
      fio --name=post --filename=$MNT/post --size=24M --direct=1 --ioengine=libaio --iodepth=8 --rw=write --bs=1M --verify=crc32c --do_verify=0 >/dev/null 2>&1; fio --name=post --filename=$MNT/post --size=24M --direct=1 --ioengine=libaio --iodepth=6 --rw=randwrite --bs=4k --verify=crc32c --verify_fatal=1 --loops=2 >$S/post.log 2>&1 || { po=$((po+1)); echo "    POST without $m: $(grep -m1 -iE 'verify|error' $S/post.log)"; }
      echo 0 > $P/hyb_on; o2=$($H/crashw check $MNT/f $MB $bs $S/st.cut blocks); [ "${o2%%$'\n'*}" = "$o" ] || { po=$((po+1)); echo "    AFTER MORE WRITES without $m: $o2"; }; np=$((np+1)); fi
    umount $MNT; e2fsck -fn $MD >$S/fsck 2>&1 || { fs=$((fs+1)); grep -vE '^Pass|^$' $S/fsck | head -3; }; down; done
  echo "  $n starts: $tb blocks listed by md; unreadable in the file $e, of finished writes $id; starts with a wrong block $bv, a lost write $lo; mount refused $mf, e2fsck not clean $fs; stripes shared with new files $sh"; E[$arm]=$((E[$arm]+e)); ID[$arm]=$((ID[$arm]+id)); W[$arm]=$((W[$arm]+n)); SH[$arm]=$((SH[$arm]+sh))
  [ $n -gt 0 ] && [ $((mf + fs)) = 0 ] || [ $arm = ctl ]; ok $? "every start mounts, the filesystem is clean"; [ $((bv + lo)) = 0 ]; ok $? "no wrong block, no synced write lost"; [ $arm = full ] && { [ $e = 0 ]; ok $? "full stash alone: no unreadable block"; }; [ $arm = hyb ] && { [ $e = 0 ]; ok $? "hybrid: no unreadable block"; [ $po = 0 ] && [ $np -gt 0 ]; ok $? "$np starts: more hybrid writes with the member missing, all right"; }; done
for a in "${!W[@]}"; do echo "TOTAL $a: ${W[$a]} starts, unreadable ${E[$a]}, of finished writes ${ID[$a]}, shared stripes ${SH[$a]}"; done
[ -n "${W[ctl]}" ] && { [ ${ID[ctl]} -gt 0 ]; ok $? "control: without the stash finished writes do become unreadable"; }
x=$(dmesg | grep -iE 'BUG|WARNING|Call Trace|restarted' | grep -v 'ext4_convert_unwritten_extents.*returned -\(30\|5\)'); [ -z "$x" ]; ok $? "nothing bad in the kernel log $(echo "$x" | head -2)"; echo "==== h3: $pass passed, $fail failed ===="
