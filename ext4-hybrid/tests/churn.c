// churn <dir> <files>: new small files (1-3 blocks, direct, each block names file and block), the oldest removed: they get the free blocks beside finished data
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main(int c, char **v) { uint64_t *b; char p[300]; int n = atoi(v[2]); srand(getpid()); if (posix_memalign((void **)&b, 4096, 12288)) return 1;
	for (long i = 0;; i++) { snprintf(p, 300, "%s/c%ld", v[1], i % n); unlink(p); int fd = open(p, O_CREAT | O_RDWR | O_DIRECT, 0600), k = 1 + rand() % 3; if (fd < 0) return 1;
		for (int j = 0; j < k * 512; j++) b[j] = (uint64_t)i << 20 | j; if (pwrite(fd, b, k * 4096, 0) != k * 4096) return 1; if (i % 16 == 0) fsync(fd); close(fd); } }
