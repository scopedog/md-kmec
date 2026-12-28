// piecew: direct writes from memory that is not page aligned: they go the usual ext4 way, and in pieces where they would overwrite a whole stripe.
//   piecew rand <file> <MB> <seconds> <seed>   random sizes and places, some past the end, between small aligned ones; compared with a copy in memory
//   piecew where <file> <block>                its place on the device
//   piecew fill <file> <blocks> | over <file> <blocks> [first byte] | check <file> <blocks>   each block knows its number and its round
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define B 4096L
static char *buf;	/* 512 bytes off a page */
static void mark(char *p, long blk, int round) { for (int i = 0; i < B / 8; i++) ((unsigned *)p)[2 * i] = blk, ((unsigned *)p)[2 * i + 1] = round; }
int main(int c, char **v)
{
	char *m; posix_memalign((void **)&m, B, (1 << 20) + 2 * B); buf = m + 512;
	int fd = open(v[2], O_RDWR | O_CREAT | O_DIRECT, 0644); if (fd < 0) { perror(v[2]); return 2; }
	if (!strcmp(v[1], "where")) { int b = atoi(v[3]); if (ioctl(fd, FIBMAP, &b)) { perror("FIBMAP"); return 2; } printf("%d\n", b); return 0; }
	if (!strcmp(v[1], "fill")) { for (long b = 0; b < atol(v[3]); b++) { mark(m, b, 1); if (pwrite(fd, m, B, b * B) != B) { perror("fill"); return 2; } } return fsync(fd); }
	if (!strcmp(v[1], "over")) { long n = atol(v[3]), at; at = c > 4 ? atol(v[4]) : 0; for (long i = 0; i < n * B; i += 8) ((unsigned *)(buf + i))[0] = (at + i) / B, ((unsigned *)(buf + i))[1] = 2; ssize_t r = pwrite(fd, buf, n * B, at); printf("returned %zd %s\n", r, r < 0 ? strerror(errno) : ""); return 0; }
	if (!strcmp(v[1], "check")) { long n = atol(v[3]), bad = 0, new = 0; for (long b = 0; b < n; b++) { if (pread(fd, m, B, b * B) != B) { perror("read"); return 2; } unsigned *u = (unsigned *)m; for (int i = 0; i < B / 8; i++) if (u[2 * i] != b || (u[2 * i + 1] != 1 && u[2 * i + 1] != 2)) { bad++; break; } new += u[1] == 2; }
		printf("%ld blocks of other places, %ld new\n", bad, new); return bad != 0; }
	long mb = atol(v[3]), size = 0, big = 0, small = 0, ext = 0; time_t end = time(0) + atol(v[4]); srand(atoi(v[5])); char *copy = calloc(mb, 1 << 20);
	while (time(0) < end) {
		int s = rand() % 4; long n = s ? 1 + rand() % 16 : 1 + rand() % 256, max = mb * 256 - n, b = rand() % 8 ? rand() % (max + 1) : size / B; char *p = s > 1 ? m : buf;
		if (b > max) b = max; if (b * B > size) b = size / B;	/* no holes */
		for (long i = 0; i < n; i++) mark(p + i * B, rand(), rand());
		ssize_t r = pwrite(fd, p, n * B, b * B); if (r != n * B) { printf("write of %ld at %ld, size %ld, %s: %zd %s\n", n * B, b * B, size, p == buf ? "unaligned" : "aligned", r, r < 0 ? strerror(errno) : "(short)"); return 2; }
		memcpy(copy + b * B, p, n * B); if ((b + n) * B > size) { size = (b + n) * B; ext++; } if (p == buf) big++; else small++;
		if (rand() % 200 == 0) { size = rand() % 2 ? size / 2 / B * B : size; if (ftruncate(fd, size)) return 2; memset(copy + size, 0, (mb << 20) - size); }
	}
	struct stat st; fstat(fd, &st); long bad = st.st_size != size;
	for (long b = 0; b < size / B; b++) { if (pread(fd, m, B, b * B) != B) { perror("read"); return 2; } bad += memcmp(m, copy + b * B, B) != 0; }
	printf("%ld unaligned and %ld aligned writes, %ld past the end, %ld MiB: %ld wrong blocks\n", big, small, ext, size >> 20, bad); return bad != 0;
}
