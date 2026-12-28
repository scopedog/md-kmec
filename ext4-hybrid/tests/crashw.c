// crashw write <file> <MiB> <bs> <threads> <state>  |  crashw check <file> <MiB> <bs> <state> [bump]
// Overwrites; every 4 KiB block says which block and which round it is.  state: per op the rounds issued, done, synced.
// env DSYNC=n: n % of the writes are O_DSYNC, and count as synced when they return.
// env SEQ=1: all threads together go through the file in order, again and again: neighbours are on their way at the same time.
// env MEM=512: from memory that is not page aligned, so the usual ext4 way; the last op of each writer is left out, so no two writers meet in a row of the array.
// env AT=<bytes>: the first op is there, not at 0.
// env NEW=1: the file starts empty: a hole, or a block past the end of the file, is round 0.
// check, after a cut: all blocks of an op valid and of ONE round, synced <= round <= issued.  With "blocks": each block for itself, also those beside unreadable ones.
// env LIST=1: "bad <n>" for each unreadable block of the file.  Exit: 1 wrong, 2 read errors, 4 read errors in writes that had finished.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
struct st { volatile uint32_t issued, done, synced, tmp; } *st;
static int fd, fds, dsync, nt, seq; static long nextop; static long nops, at; static int bs, mem;
static uint64_t mix(uint64_t x) { x ^= x >> 31; x *= 0x9E3779B97F4A7C15ULL; return x ^ (x >> 29); }
static void fill(uint64_t *b, long blk, uint32_t g) { for (int i = 0; i < 512; i++) b[i] = i ? mix(blk * 1000003ULL + g * 7919ULL + i) : ((uint64_t)blk << 32 | g); }
static long nsync; static void up(volatile uint32_t *p, uint32_t g) { uint32_t o = *p; while (o < g && !__atomic_compare_exchange_n(p, &o, g, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) ; }
static void *writer(void *a) {
	long t = (long)a, mine = nops / nt; uint64_t *b, s = t * 7777 + getpid(); if (posix_memalign((void **)&b, 4096, bs + 4096)) exit(1); b += mem / 8; long pick = mem && mine > 1 ? mine - 1 : mine;
	for (;;) { s = mix(s + 1); long o = seq ? __sync_fetch_and_add(&nextop, 1) % nops : t * mine + s % pick; uint32_t g = st[o].issued + 1; st[o].issued = g; __sync_synchronize();
		for (int k = 0; k < bs / 4096; k++) fill(b + k * 512, o * (bs / 4096) + k, g);
		int sy = dsync && (s >> 40) % 100 < dsync; if (pwrite(sy ? fds : fd, b, bs, at + o * bs) != bs) { perror("write"); exit(1); }
		__sync_synchronize(); st[o].done = g; if (sy) { up(&st[o].synced, g); __sync_fetch_and_add(&nsync, 1); } }
}
int main(int c, char **v) {
	int w = !strcmp(v[1], "write"); long mb = atol(v[3]); bs = atoi(v[4]); nt = w ? atoi(v[5]) : 1; nops = (mb << 20) / bs;
	int sf = open(v[w ? 6 : 5], O_RDWR | O_CREAT, 0600); if (ftruncate(sf, nops * sizeof *st)) return 1;
	st = mmap(0, nops * sizeof *st, PROT_READ | PROT_WRITE, MAP_SHARED, sf, 0); fd = open(v[2], O_RDWR | O_DIRECT | O_CREAT, 0600);
	if (fd < 0) { perror(v[2]); return 1; } fds = open(v[2], O_RDWR | O_DIRECT | O_DSYNC); dsync = getenv("DSYNC") ? atoi(getenv("DSYNC")) : 0; seq = !!getenv("SEQ"); mem = getenv("MEM") ? atoi(getenv("MEM")) : 0; at = getenv("AT") ? atol(getenv("AT")) : 0;
	if (w) { uint64_t *b; if (posix_memalign((void **)&b, 4096, bs)) return 1;	// round 0 is there already: "fill"
		if (nt == 0) { for (long o = 0; o < nops; o++) { for (int k = 0; k < bs / 4096; k++) fill(b + k * 512, o * (bs / 4096) + k, 0); if (pwrite(fd, b, bs, at + o * bs) != bs) return 1; } return fsync(fd); }
		pthread_t t; for (long i = 0; i < nt; i++) pthread_create(&t, 0, writer, (void *)i);
		for (;;) { for (long o = 0; o < nops; o++) st[o].tmp = st[o].done; __sync_synchronize(); if (fsync(fd)) { perror("fsync"); return 1; } for (long o = 0; o < nops; o++) up(&st[o].synced, st[o].tmp); usleep(100000); } }
	long eio = 0, eidle = 0;
	int bump = c > 6 && strcmp(v[6], "blocks"), blocks = c > 6 && !strcmp(v[6], "blocks");	/* blocks: each block on its own, synced <= round <= issued */ long bad = 0, torn = 0, lost = 0, nw = 0, back = 0; uint64_t *b, *x = malloc(4096); if (posix_memalign((void **)&b, 4096, bs)) return 1;
	int new = !!getenv("NEW"); long holes = 0;
	char *err = malloc(bs / 4096); int list = !!getenv("LIST");
	for (long o = 0; o < nops; o++) { int e = 0; memset(err, 0, bs / 4096); if (new) memset(b, 0, bs); long r = pread(fd, b, bs, at + o * bs); if (new && r >= 0) r = bs;
		if (r != bs) { for (int k = 0; k < bs / 4096; k++) { r = pread(fd, b + k * 512, 4096, at + o * bs + k * 4096L); err[k] = new ? r < 0 : r != 4096; e += err[k]; if (err[k] && list) printf("bad %ld\n", at / 4096 + o * (bs / 4096) + k); }
			if (e) { eio += e; if (st[o].done == st[o].issued) eidle += e; if (!blocks) continue; } }	/* blocks: the others of the same write are checked all the same */
		uint32_t g0 = 0; int first = 1;
		for (int k = 0; k < bs / 4096; k++) { if (err[k]) continue; uint32_t g = (uint32_t)b[k * 512]; if (first) { g0 = g; first = 0; }
			if (new && !g) { memset(x, 0, 4096); holes++; } else fill(x, o * (bs / 4096) + k, g);
			if (memcmp(x, b + k * 512, 4096)) { bad++; if (blocks) continue; break; }
			if (blocks) { if (g < st[o].synced || g > st[o].issued) lost++; } else if (g != g0) { torn++; break; } }
		if (!blocks && (g0 < st[o].synced + bump || g0 > st[o].issued)) lost++; if (g0 > 0) nw++; if (g0 < st[o].issued) back++; }
	printf("%ld ops: %ld not a valid block, %ld mixed, %ld lost or impossible; %ld overwritten, %ld older than the last write issued\n", nops, bad, torn, lost, nw, back);
	if (new) printf("holes: %ld blocks\n", holes);
	printf("unreadable: %ld blocks, %ld of them in writes finished before the cut\n", eio, eidle);
	return (bad || torn || lost ? 1 : 0) | (eio ? 2 : 0) | (eidle ? 4 : 0);
}
