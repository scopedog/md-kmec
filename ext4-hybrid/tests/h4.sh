#!/bin/bash
# h4.sh: 1 MiB and 4 KiB overwrites of the SAME small range at once: extents split between the lookup and the switch (stat "again"), no transaction may be
# split over two, no hole may ever be seen, and at the end every block is one writer's, the filesystem stays clean.
. $(dirname $(readlink -f $0))/env.sh; S=/dev/shm/h4; MD=/dev/md183; MNT=/mnt/h4; P=/sys/module/ext4/parameters
pass=0; fail=0; ok() { if [ "$1" = 0 ]; then pass=$((pass+1)); echo "  ok: $2"; else fail=$((fail+1)); echo "  FAIL: $2"; fi; }
clean() { umount $MNT 2>/dev/null; $MDADM --stop $MD >/dev/null 2>&1; for l in $(losetup -nO NAME,BACK-FILE | awk -v s=$S '$2 ~ "^"s"/"{print $1}'); do losetup -d $l; done; rm -rf $S; }
trap clean EXIT; clean; mkdir -p $S $MNT; grep -q " ext4 " /proc/mounts && { echo "an ext4 is mounted"; exit 1; }; rmmod ext4 2>/dev/null; insmod $KO || exit 1; dmesg -C
cat > $S/r.c <<'C'
// readers and writers of one range; every block written is full of one non-zero byte: a zero or a mixture is a hole or a wrong block
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static char *f; static long mb; static volatile int stop; static long bad, zero, rd, wr;
static void *w(void *a) { long k = (long)a, bs = k < 6 ? 1 << 20 : 4096; char *b; unsigned s = k; int fd = open(f, O_RDWR | O_DIRECT); posix_memalign((void **)&b, 4096, bs);
	while (!stop) { memset(b, 1 + rand_r(&s) % 255, bs); if (pwrite(fd, b, bs, (rand_r(&s) % ((mb << 20) / bs)) * bs) != bs) { perror("write"); exit(2); } __sync_fetch_and_add(&wr, 1); } return 0; }
static void *r(void *a) { unsigned s = 99 + (long)a; char *b; int fd = open(f, O_RDONLY | O_DIRECT); posix_memalign((void **)&b, 4096, 65536);
	while (!stop) { if (pread(fd, b, 65536, (rand_r(&s) % (mb * 16)) * 65536L) != 65536) { perror("read"); exit(2); } for (int i = 0; i < 16; i++) { char *q = b + i * 4096; if (!q[0]) __sync_fetch_and_add(&zero, 1); if (memcmp(q, q + 1, 4095)) __sync_fetch_and_add(&bad, 1); } __sync_fetch_and_add(&rd, 1); } return 0; }
int main(int c, char **v) { pthread_t t[48]; f = v[1]; mb = atol(v[2]); for (long i = 0; i < 40; i++) pthread_create(t + i, 0, i < 32 ? w : r, (void *)i); sleep(atoi(v[3])); stop = 1; for (int i = 0; i < 40; i++) pthread_join(t[i], 0);
	// a read during a write of the same block may see half of it, with any filesystem; when all is quiet no block may be mixed
	long end = 0; char *b; int fd = open(f, O_RDONLY | O_DIRECT); posix_memalign((void **)&b, 4096, 1 << 20);
	for (long o = 0; o < mb; o++) { if (pread(fd, b, 1 << 20, o << 20) != 1 << 20) { perror("read"); exit(2); } for (int i = 0; i < 256; i++) { char *q = b + i * 4096; if (!q[0] || memcmp(q, q + 1, 4095)) end++; } }
	printf("%ld writes, %ld reads: %ld zero blocks; at the end %ld wrong blocks (seen half written meanwhile: %ld)\n", wr, rd, zero, end, bad); return zero || end; }
C
gcc -O2 -pthread -w -o $S/r $S/r.c || exit 1; L=(); for i in $(seq 0 9); do truncate -s 260M $S/d$i; L+=($(losetup -f --show $S/d$i)); done
$MDADM --create $MD --run --force --level=raidkm --parity-count=2 --raid-devices=10 --chunk=128 --layout=rotating --bitmap=internal --lost-list=stash --assume-clean "${L[@]}" >$S/c.log 2>&1 || { cat $S/c.log; exit 1; }
for pct in 100 100000; do echo "== padding limit $pct% $(date -u +%T)"; mkfs.ext4 -q -F -b 4096 -E stride=32,stripe_width=256 -J size=64 $MD; mount $MD $MNT; echo 0 > $P/hyb_on; tr '\0' '\1' < /dev/zero | dd of=$MNT/f bs=1M count=16 iflag=fullblock oflag=direct status=none
  echo $pct > $P/hyb_pad_pct; echo 0 > $P/hyb_stat; echo 1 > $P/hyb_on; o=$($S/r $MNT/f 16 12); ok $? "$o"; s() { awk -v k=$1 '$1==k{print $2}' $P/hyb_stat; }
  [ $(s again) -gt 0 ]; ok $? "extents were split under a write: again $(s again), cow $(s cow), in place $(s inplace_padding)"; [ $(s restarts) = 0 ] && [ $(s errors) = 0 ]; ok $? "no transaction split over two, no error"
  h=$(filefrag -v $MNT/f | awk '$1 ~ /^[0-9]+:$/{gsub(/[.:]/," "); if ($2 != n) h++; n = $3 + 1}END{print h+0, n}'); [ "$h" = "0 4096" ]; ok $? "no hole: holes and blocks $h"; umount $MNT; e2fsck -fn $MD >$S/fsck 2>&1; ok $? "e2fsck: $(tail -1 $S/fsck)"; done
x=$(dmesg | grep -iE 'ext4-fs (error|warn)|BUG|WARNING|Call Trace|restarted'); [ -z "$x" ]; ok $? "nothing in the kernel log $(echo "$x" | head -3)"; echo "==== h4: $pass passed, $fail failed ===="
