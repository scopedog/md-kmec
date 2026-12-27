// newdata <file> <MiB> <threads> <seconds> <max blocks a write> [trunc]: many writers make one file out of nothing.
// The file starts empty; each 64 KiB slot has one writer (slot % threads: the writers lie between each other, as ranks of one job).  Ops: direct write (most), 8 direct writes at once (aio), O_DSYNC write, cached write,
// punch a hole, preallocate, read back.  A block holds (block, round); a hole reads as zeroes.  Checked: every block read, meanwhile and at the end (direct and cached); the size of the file never
// goes back under the end of a finished write, and is right at the end.  trunc: one more thread cuts and grows the file; then a block may also be zeroes, but never anything else.
// Exit 1: wrong data or size.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <linux/falloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#define SL 16
static char *f; static long nb, nslot; static int nt, maxn, trunc_; static volatile int stop; static uint32_t *gen; static volatile long top, stop_; static long shorts, bad, sizebad, nospc, cnt[6];
static uint64_t mix(uint64_t x) { x ^= x >> 31; x *= 0x9E3779B97F4A7C15ULL; return x ^ (x >> 29); }
static void fill(uint64_t *b, long k, uint32_t g) { for (int i = 0; i < 512; i++) b[i] = i ? mix(k * 1000003ULL + g * 7919ULL + i) : ((uint64_t)(k + 1) << 32 | g); }
static int zero(uint64_t *b) { return !b[0] && !memcmp(b, b + 1, 4088); }
#define ANY 0xffffffffu	/* a write or a hole that failed: old or new or zeroes */
// a cut may end inside a block: then the rest of it is zeroes
static int right(uint64_t *b, long k, uint32_t g) { static __thread uint64_t x[512]; int any = trunc_ || g == ANY; if (zero(b)) return any || !g; if (any) g = (uint32_t)b[0]; if (!g) return 0; fill(x, k, g); if (!memcmp(x, b, 4096)) return 1;
	if (!trunc_) return 0; char *p = (char *)x, *q = (char *)b; int i = 0; while (i < 4096 && p[i] == q[i]) i++; while (i < 4096 && !q[i]) i++; return i == 4096; }
static void raise_(long e) { long o = top; while (o < e && !__atomic_compare_exchange_n(&top, &o, e, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) ; }
// at a limit a write may be cut short: what it has written counts, also for the size
static void short_(long e) { long o = stop_; __sync_fetch_and_add(&shorts, 1); while (o < e && !__atomic_compare_exchange_n(&stop_, &o, e, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) ; }
static int rd(int fd, char *b, long k, int n) { memset(b, 0, n * 4096L); long r = pread(fd, b, n * 4096L, k * 4096); if (r < 0) { perror("pread"); exit(2); } return 0; }
static void check(char *b, long k, int n, char *what) { for (int i = 0; i < n; i++) if (!right((void *)(b + i * 4096L), k + i, gen[k + i])) { if (__sync_fetch_and_add(&bad, 1) < 5) printf("  wrong (%s): block %ld, round %u, on disk %016lx\n", what, k + i, gen[k + i], *(uint64_t *)(b + i * 4096L)); } }
// 8 writes on their way at once, each in another slot of this thread
static void aio8(int fd, aio_context_t ctx, char *b, long t, uint64_t *s, uint32_t *g) {
	struct iocb io[8], *p[8]; struct io_event ev[8]; long k[8], first = (*s >> 8) % (nslot / nt); int n[8], m = 0;
	for (int j = 0; j < 8 && j < nslot / nt; j++) { *s = mix(*s + 1); long sl = (first + j) % (nslot / nt) * nt + t; int o = (*s >> 40) % SL; n[m] = 1 + (*s >> 48) % maxn; if (o + n[m] > SL) n[m] = SL - o; k[m] = sl * SL + o; if (k[m] + n[m] > nb) continue;
		char *q = b + m * SL * 4096L; ++*g; for (int i = 0; i < n[m]; i++) fill((void *)(q + i * 4096L), k[m] + i, *g); for (int i = 0; i < n[m]; i++) gen[k[m] + i] = *g;
		memset(&io[m], 0, sizeof io[m]); io[m].aio_fildes = fd; io[m].aio_lio_opcode = IOCB_CMD_PWRITE; io[m].aio_buf = (long)q; io[m].aio_nbytes = n[m] * 4096L; io[m].aio_offset = k[m] * 4096; io[m].aio_data = m; p[m] = &io[m]; m++; }
	int in = 0; while (in < m) { int r = syscall(SYS_io_submit, ctx, m - in, p + in); if (r <= 0) { perror("io_submit"); exit(2); } in += r; }
	for (int got = 0; got < m; ) { int r = syscall(SYS_io_getevents, ctx, 1, 8, ev, 0); if (r < 0) { perror("io_getevents"); exit(2); }
		for (int i = 0; i < r; i++) { int x = ev[i].data; if (ev[i].res != n[x] * 4096L) { if ((long)ev[i].res < 0 && (long)ev[i].res != -ENOSPC && (long)ev[i].res != -EDQUOT) { printf("aio: %ld\n", (long)ev[i].res); exit(2); } if ((long)ev[i].res > 0) short_(k[x] * 4096 + (long)ev[i].res); __sync_fetch_and_add(&nospc, 1); for (int j = 0; j < n[x]; j++) gen[k[x] + j] = ANY; } else { raise_((k[x] + n[x]) * 4096); __sync_fetch_and_add(&cnt[0], 1); } } got += r; } }
static void *writer(void *a) {
	long t = (long)a; uint64_t s = t * 7777 + getpid(); char *b; posix_memalign((void **)&b, 4096, 8 * SL * 4096); uint32_t g = 0; struct stat st; aio_context_t ctx = 0; if (syscall(SYS_io_setup, 16, &ctx)) { perror("io_setup"); exit(2); }
	int fd = open(f, O_RDWR | O_DIRECT), fs = open(f, O_RDWR | O_DIRECT | O_DSYNC), fc = open(f, O_RDWR);
	while (!stop) { s = mix(s + 1); long sl = (s >> 8) % (nslot / nt) * nt + t; int o = (s >> 40) % SL, n = 1 + (s >> 48) % maxn, op = (s >> 24) % 100; if (o + n > SL) n = SL - o; long k = sl * SL + o; if (k + n > nb) continue;
		if (op < 6) { aio8(fd, ctx, b, t, &s, &g); continue; }
		if (op < 82) { int w = op < 70 ? 0 : op < 72 ? 1 : 2, h = w == 0 ? fd : w == 1 ? fs : fc; g++; for (int i = 0; i < n; i++) fill((void *)(b + i * 4096L), k + i, g); long r = pwrite(h, b, n * 4096L, k * 4096);
			if (r != n * 4096L) { if (r < 0 && errno != ENOSPC && errno != EDQUOT) { perror("pwrite"); exit(2); } if (r > 0) short_(k * 4096 + r); __sync_fetch_and_add(&nospc, 1); for (int i = 0; i < n; i++) gen[k + i] = ANY; continue; }
			for (int i = 0; i < n; i++) gen[k + i] = g; raise_((k + n) * 4096); if (!trunc_ && (op & 7) == 0) { long e = top; if (!fstat(fd, &st) && st.st_size < e) __sync_fetch_and_add(&sizebad, 1); } __sync_fetch_and_add(&cnt[w], 1);
		} else if (op < 86) { if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, k * 4096, n * 4096L)) { if (errno != ENOSPC && errno != EDQUOT) { perror("punch"); exit(2); } for (int i = 0; i < n; i++) gen[k + i] = ANY; continue; } for (int i = 0; i < n; i++) gen[k + i] = 0; __sync_fetch_and_add(&cnt[3], 1);
		} else if (op < 90) { if (fallocate(fd, FALLOC_FL_KEEP_SIZE, k * 4096, n * 4096L) && errno != ENOSPC && errno != EDQUOT) { perror("fallocate"); exit(2); } __sync_fetch_and_add(&cnt[4], 1);
		} else { rd(op < 96 ? fd : fc, b, k, n); check(b, k, n, op < 96 ? "direct" : "cached"); __sync_fetch_and_add(&cnt[5], 1); } }
	return 0; }
static void *cutter(void *a) { unsigned s = 5; int fd = open(f, O_RDWR); while (!stop) { struct stat st; fstat(fd, &st); long v = rand_r(&s) % 2 ? st.st_size / 2 + rand_r(&s) % (st.st_size / 2 + 1) : st.st_size + rand_r(&s) % (4 << 20); if (v > nb * 4096) v = nb * 4096; if (ftruncate(fd, v)) { perror("ftruncate"); exit(2); } usleep(3000); } return 0; }
int main(int c, char **v) { f = v[1]; nb = atol(v[2]) * 256; nt = atoi(v[3]); maxn = atoi(v[5]); trunc_ = c > 6; nslot = nb / SL; gen = calloc(nb, 4); int fd = open(f, O_RDWR | O_CREAT | O_TRUNC, 0600); pthread_t t[129];
	for (long i = 0; i < nt; i++) pthread_create(t + i, 0, writer, (void *)i); if (trunc_) pthread_create(t + nt, 0, cutter, 0); sleep(atoi(v[4])); stop = 1; for (int i = 0; i < nt + !!trunc_; i++) pthread_join(t[i], 0);
	struct stat st; fstat(fd, &st); long want = top > stop_ ? top : stop_; if (!trunc_ && st.st_size != want) { printf("  size %ld, not %ld\n", (long)st.st_size, want); sizebad++; } if (shorts) printf("  %ld writes cut short%s\n", shorts, stop_ > top ? ", ONE OF THEM IS THE END OF THE FILE" : ""); char *b; posix_memalign((void **)&b, 4096, SL * 4096); int d = open(f, O_RDONLY | O_DIRECT);
	for (long k = 0; k < nb; k += SL) { rd(fd, b, k, SL); check(b, k, SL, "end, cached"); } fsync(fd); posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); for (long k = 0; k < nb; k += SL) { rd(d, b, k, SL); check(b, k, SL, "end, direct"); }
	printf("%ld direct, %ld synced, %ld cached writes, %ld holes, %ld preallocated, %ld reads: %ld wrong blocks, %ld wrong sizes; no space %ld\n", cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], cnt[5], bad, sizebad, nospc); return bad || sizebad; }
