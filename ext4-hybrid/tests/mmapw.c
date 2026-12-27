// mmapw <file A> <MiB> <dir for other files> <seconds> <file system's free MiB to use>: blocks of A are written at the same time through O_DIRECT (tag 'D') and through mmap + msync
// (tag 'M'), each block = {tag, block number, count} repeated.  Meanwhile other files are made of all blocks that A frees (tag 'O'), synced, read back from disk and removed.
// Wrong: a block of A or of another file that holds somebody else's data on disk; a cached block of A that differs from the disk after a sync.
// env PUNCH=1: two threads punch holes in A and preallocate some of them again: most writes find no block, or one that was never written; a block may then be zeroes.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
struct cell { uint32_t tag, blk; uint64_t n; }; static char *A, *dir; static long nb, omb; static volatile int stop; static long nd_, nm, no, badA, badO, diff; static uint64_t cnt; static long eio;
static void fill(struct cell *c, uint32_t t, uint32_t b) { uint64_t n = __sync_add_and_fetch(&cnt, 1); for (int i = 0; i < 256; i++) c[i] = (struct cell){t, b, n}; }
static int punch; static long np_; static int good(struct cell *c, uint32_t b, int other) { if (punch && !other && !*(uint64_t *)c && !memcmp(c, (char *)c + 8, 4088)) return 1; for (int i = 0; i < 256; i++) if (c[i].blk != b || (other ? c[i].tag != 'O' : c[i].tag != 'D' && c[i].tag != 'M')) return 0; return 1; }
static void *direct(void *a) { unsigned s = (long)a; char *b; int fd = open(A, O_RDWR | O_DIRECT); posix_memalign((void **)&b, 4096, 32768); while (!stop) { long n = 1 + rand_r(&s) % 8, k = rand_r(&s) % (nb - n); for (long i = 0; i < n; i++) fill((void *)(b + i * 4096), 'D', k + i); if (pwrite(fd, b, n * 4096, k * 4096) != n * 4096) { if (errno == EIO && getenv("TOL")) { __sync_fetch_and_add(&eio, 1); continue; } perror("pwrite"); exit(2); } __sync_fetch_and_add(&nd_, 1); } return 0; }
static void *mapped(void *a) { unsigned s = (long)a; int fd = open(A, O_RDWR); char *m = mmap(0, nb * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), *t = malloc(4096); while (!stop) { long k = rand_r(&s) % nb; fill((void *)t, 'M', k); memcpy(m + k * 4096, t, 4096); if (rand_r(&s) % 4 == 0 && msync(m + k * 4096, 4096, MS_SYNC)) __sync_fetch_and_add(&eio, 1); __sync_fetch_and_add(&nm, 1); } return 0; }
static void *puncher(void *a) { unsigned s = (long)a; int fd = open(A, O_RDWR); while (!stop) { long n = 1 + rand_r(&s) % 32, k = rand_r(&s) % (nb - n); if (fallocate(fd, 3, k * 4096, n * 4096)) { perror("punch"); exit(2); } if (rand_r(&s) % 3) fallocate(fd, 1, k * 4096, n * 4096); __sync_fetch_and_add(&np_, 1); } return 0; }
static void *others(void *a) { char p[300], *b; long id = (long)a, mb = omb / 4; posix_memalign((void **)&b, 4096, 1 << 20); snprintf(p, 300, "%s/o.%ld", dir, id);
	while (!stop) { int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0600); long i, got; for (i = 0; i < mb && !stop; i++) { for (int k = 0; k < 256; k++) fill((void *)(b + k * 4096), 'O', i * 256 + k); if (pwrite(fd, b, 1 << 20, i << 20) != 1 << 20) break; } got = i; fsync(fd); usleep(300000);
		for (i = 0; i < got; i++) { if (pread(fd, b, 1 << 20, i << 20) != 1 << 20) { perror("pread"); exit(2); } for (int k = 0; k < 256; k++) if (!good((void *)(b + k * 4096), i * 256 + k, 1)) __sync_fetch_and_add(&badO, 1); } __sync_fetch_and_add(&no, got); close(fd); unlink(p); } return 0; }
int main(int c, char **v) { A = v[1]; nb = atol(v[2]) * 256; dir = v[3]; omb = atol(v[5]); char *b; posix_memalign((void **)&b, 4096, 4096); int fd = open(A, O_RDWR | O_CREAT, 0600); for (long i = 0; i < nb; i++) { fill((void *)b, 'D', i); pwrite(fd, b, 4096, i * 4096); } fsync(fd); posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	FILE *f = fopen("/sys/module/ext4/parameters/hyb_on", "w"); fputs("1", f); fclose(f); pthread_t t[30]; int n = 0; punch = !!getenv("PUNCH"); for (long i = 0; i < 2 * punch; i++) pthread_create(t + n++, 0, puncher, (void *)(i + 200)); for (long i = 0; i < 16; i++) pthread_create(t + n++, 0, direct, (void *)(i + 1)); for (long i = 0; i < 8; i++) pthread_create(t + n++, 0, mapped, (void *)(i + 100)); for (long i = 0; i < 4; i++) pthread_create(t + n++, 0, others, (void *)i);
	sleep(atoi(v[4])); stop = 1; while (n) pthread_join(t[--n], 0); sync(); char *q; posix_memalign((void **)&q, 4096, 4096); int fc = open(A, O_RDONLY); static char mixed; long torn = 0;
	for (long i = 0; i < nb; i++) { pread(fc, b, 4096, i * 4096); memcpy(q, b, 4096); fsync(fd); int f2 = open(A, O_RDONLY | O_DIRECT); posix_memalign((void **)&b, 4096, 4096); pread(f2, b, 4096, i * 4096); close(f2); if (!good((void *)b, i, 0)) badA++; if (memcmp(b, q, 4096)) diff++; free(b); posix_memalign((void **)&b, 4096, 4096); }
	if (punch) printf("%ld times holes, ", np_); printf("%ld direct writes, %ld mmap writes, %ld MiB of other files: wrong blocks in A %ld, in the others %ld; cached differs from disk %ld; errors returned %ld\n", nd_, nm, no, badA, badO, diff, eio); return badA || badO || (diff && !getenv("TOL")); }
