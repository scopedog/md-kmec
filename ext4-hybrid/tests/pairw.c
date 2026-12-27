// pairw <file> <MiB>: every block once: a direct write and, a random moment later, a store through mmap + msync of the same block, by two threads (16 pairs side by side, each its own blocks).
// Which one wins is open, but afterwards the cache and the disk must agree: otherwise the data changes by itself when the page leaves the cache.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#define NP 16
static char *A, *m; static long nb, eio; static pthread_barrier_t br[NP];
static void fill(uint32_t *c, uint32_t t, uint32_t b) { for (int i = 0; i < 1024; i += 2) { c[i] = t; c[i + 1] = b; } }
static void *direct(void *a) { long p = (long)a; char *b; int fd = open(A, O_RDWR | O_DIRECT); posix_memalign((void **)&b, 4096, 4096); for (long k = p; k < nb; k += NP) { fill((void *)b, 'D', k); pthread_barrier_wait(br + p); if (pwrite(fd, b, 4096, k * 4096) != 4096) { perror("pwrite"); exit(2); } } return 0; }
static void *mapped(void *a) { long p = (long)a; unsigned s = p; char *t = malloc(4096); for (long k = p; k < nb; k += NP) { fill((void *)t, 'M', k); (void)*(volatile char *)(m + k * 4096); pthread_barrier_wait(br + p); struct timespec d = {0, rand_r(&s) % 600000}, x, y; clock_gettime(CLOCK_MONOTONIC, &x); do clock_gettime(CLOCK_MONOTONIC, &y); while ((y.tv_sec - x.tv_sec) * 1000000000L + y.tv_nsec - x.tv_nsec < d.tv_nsec);
		memcpy(m + k * 4096, t, 4096); if (msync(m + k * 4096, 4096, MS_SYNC)) __sync_fetch_and_add(&eio, 1); } return 0; }
int main(int c, char **v) { A = v[1]; nb = atol(v[2]) * 256; int fd = open(A, O_RDWR); m = mmap(0, nb * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); pthread_t t[2 * NP]; for (long i = 0; i < NP; i++) { pthread_barrier_init(br + i, 0, 2); pthread_create(t + i, 0, direct, (void *)i); pthread_create(t + NP + i, 0, mapped, (void *)i); } for (int i = 0; i < 2 * NP; i++) pthread_join(t[i], 0);
	static uint32_t ca[1024]; uint32_t *di; posix_memalign((void **)&di, 4096, 4096); int f2 = open(A, O_RDONLY | O_DIRECT); long diff = 0, bad = 0, M = 0; fsync(fd);
	for (long k = 0; k < nb; k++) { memcpy(ca, m + k * 4096, 4096); pread(f2, di, 4096, k * 4096); if (memcmp(ca, di, 4096)) diff++; if (di[1] != k || (di[0] != 'D' && di[0] != 'M')) bad++; M += di[0] == 'M'; }
	printf("%ld blocks, each written directly and through mmap at once: cached differs from disk %ld, wrong %ld (mmap won %ld times, errors %ld)\n", nb, diff, bad, M, eio); return diff || bad; }
