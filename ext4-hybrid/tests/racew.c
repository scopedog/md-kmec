// racew <dir> <files> <MiB each> <seconds> <writers> <readers> [command before the last check]: writers and readers side by side, every block checked.
// A block holds (file, block, round).  Each 64 KiB region has one writer, so a read must return a round that is not older than
// the last one finished before the read began, and not newer than the last one issued.  SHARED=1: a quarter of the regions, any writer:
// either of two writes at once may win, but a block must never hold another block's data.  Exit 1: a wrong or stale block.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define R 16	/* blocks of a region */
static int fd[64], nf, nw, stop; static long nblk; static volatile uint32_t *issued, *done; static int shared; static long wrong, stale, reads, writes, shown;
static uint64_t mix(uint64_t x) { x ^= x >> 31; x *= 0x9E3779B97F4A7C15ULL; return x ^ (x >> 29); }
static void fill(uint64_t *b, long id, uint32_t g) { b[0] = (uint64_t)id << 32 | g; for (int i = 1; i < 512; i++) b[i] = mix(id * 1000003ULL + g * 7919ULL + i); }
static void check(uint64_t *b, long id, uint32_t lo, uint32_t hi, const char *w) { static __thread uint64_t x[512]; uint32_t g = (uint32_t)b[0]; fill(x, id, g);
	if (memcmp(x, b, 4096)) { __sync_fetch_and_add(&wrong, 1); if (__sync_fetch_and_add(&shown, 1) < 4) printf("  %s: block %ld of file %ld holds block %lu round %u\n", w, id % nblk, id / nblk, (unsigned long)(b[0] >> 32), g); }
	else if (g < lo || g > hi) { __sync_fetch_and_add(&stale, 1); if (__sync_fetch_and_add(&shown, 1) < 4) printf("  %s: block %ld of file %ld round %u, expected %u..%u\n", w, id % nblk, id / nblk, g, lo, hi); } }
static void *writer(void *a) { long t = (long)a, regs = nblk / R * nf; uint64_t *b, s = t * 7777 + getpid(); if (posix_memalign((void **)&b, 4096, R * 4096)) exit(2);
	while (!stop) { s = mix(s + 1); long r = shared ? (s >> 8) % (regs / 4) * 4 : (s >> 8) % (regs / nw) * nw + t, f = r / (nblk / R), base = r % (nblk / R) * R; int n = 1 << ((s >> 3) % 5), o = (s >> 40) % (R - n + 1); if ((s >> 57) % 8) { n = 8; o = (s >> 40) % 2 * 8; }	/* mostly whole stripes: they free whole stripes */
		for (int k = 0; k < n; k++) { long id = f * nblk + base + o + k; fill(b + k * 512, id, __sync_add_and_fetch(&issued[id], 1)); } __sync_synchronize();
		if (pwrite(fd[f], b, n * 4096, (base + o) * 4096) != n * 4096) { perror("write"); exit(2); } __sync_synchronize();
		for (int k = 0; k < n; k++) { long id = f * nblk + base + o + k; if (!shared) done[id] = issued[id]; } __sync_fetch_and_add(&writes, 1); } return 0; }
static void *reader(void *a) { uint64_t *b, s = (long)a * 99991 + getpid(); uint32_t lo[R]; if (posix_memalign((void **)&b, 4096, R * 4096)) exit(2);
	while (!stop) { s = mix(s + 1); long f = (s >> 5) % nf, base = (s >> 13) % (nblk - R); int n = 1 + (s >> 50) % R;
		for (int k = 0; k < n; k++) lo[k] = done[f * nblk + base + k]; __sync_synchronize();
		if (pread(fd[f], b, n * 4096, base * 4096) != n * 4096) { perror("read"); exit(2); } __sync_synchronize();
		for (int k = 0; k < n; k++) check(b + k * 512, f * nblk + base + k, lo[k], issued[f * nblk + base + k], "read"); __sync_fetch_and_add(&reads, 1); } return 0; }
int main(int c, char **v) { shared = getenv("SHARED") != 0; nf = atoi(v[2]); nblk = atol(v[3]) * 256; int secs = atoi(v[4]), nr = atoi(v[6]); nw = atoi(v[5]); char p[300]; uint64_t *b; if (posix_memalign((void **)&b, 4096, 1 << 20)) return 2;
	issued = calloc(nf * nblk, 4); done = calloc(nf * nblk, 4);
	for (int f = 0; f < nf; f++) { snprintf(p, 300, "%s/r%d", v[1], f); fd[f] = open(p, O_RDWR | O_DIRECT | O_CREAT, 0600); if (fd[f] < 0) { perror(p); return 2; }
		for (long i = 0; i < nblk; i += 256) { for (int k = 0; k < 256; k++) fill(b + k * 512, f * nblk + i + k, 0); if (pwrite(fd[f], b, 1 << 20, i * 4096) != 1 << 20) { perror("fill"); return 2; } } fsync(fd[f]); }
	/* every 32 KiB once more, in order: with copy-on-write each is a stripe of its own then, and an overwrite gives a whole stripe back */
	for (int f = 0; f < nf; f++) for (long i = 0; i < nblk; i += 8) { for (int k = 0; k < 8; k++) { long id = f * nblk + i + k; issued[id] = done[id] = 1; fill(b + k * 512, id, 1); } if (pwrite(fd[f], b, 32768, i * 4096) != 32768) { perror("second pass"); return 2; } if (i % 4096 == 4088) { fsync(fd[f]); usleep(20000); } }
	if (getenv("START") && system(getenv("START"))) return 2;
	pthread_t t[512]; int n = 0; for (long i = 0; i < nw; i++) pthread_create(&t[n++], 0, writer, (void *)i); for (long i = 0; i < nr; i++) pthread_create(&t[n++], 0, reader, (void *)i + 1);
	for (int i = 0; i < secs * 10; i++) { usleep(100000); syncfs(fd[0]); } stop = 1; while (n--) pthread_join(t[n], 0);
	if (c > 7 && system(v[7])) return 2;	/* the delay off: the last check reads everything */
	long w0 = wrong, s0 = stale; for (int f = 0; f < nf; f++) for (long i = 0; i < nblk; i += 256) { if (pread(fd[f], b, 1 << 20, i * 4096) != 1 << 20) { perror("read"); return 2; } for (int k = 0; k < 256; k++) { long id = f * nblk + i + k; check(b + k * 512, id, done[id], shared ? issued[id] : done[id], "end"); } }
	printf("%ld writes, %ld reads: %ld wrong, %ld stale blocks read; at the end %ld wrong, %ld stale\n", writes, reads, w0, s0, wrong - w0, stale - s0); return wrong || stale; }
