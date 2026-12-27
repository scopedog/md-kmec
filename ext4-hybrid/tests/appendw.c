// appendw <file> <seconds>: one program appends (O_APPEND | O_DIRECT), another writes asynchronously at and after what fstat says is the end.  The end is set when a write ends, so an append
// that waits for the others must look at the end again: it may never land on a block of a write that comes after it in the file.  Every place that both have reported must hold the
// other program's data ('X'): "append, then X" leaves X, "X, then append" puts the append behind it.  Exit 1: an append has replaced it.
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#define MAX (1 << 20)
static char *f, a[MAX], x[MAX]; static volatile int stop; static long na, nx;
static void *app(void *u) { char *b; posix_memalign((void **)&b, 4096, 4096); memset(b, 'A', 4096); int fd = open(f, O_WRONLY | O_APPEND | O_DIRECT); while (!stop) { if (write(fd, b, 4096) != 4096) { perror("append"); exit(2); } long k = lseek(fd, 0, SEEK_CUR) / 4096 - 1; if (k >= MAX) break; a[k] = 1; na++; } return 0; }
static void *ext(void *u) { char *b; posix_memalign((void **)&b, 4096, 4096); memset(b, 'X', 4096); int fd = open(f, O_WRONLY | O_DIRECT); aio_context_t c = 0; syscall(SYS_io_setup, 8, &c); struct stat st; struct io_event e[4];
	while (!stop) { fstat(fd, &st); long k = st.st_size / 4096; if (k + 4 >= MAX) break; struct iocb io[4], *p[4]; for (int i = 0; i < 4; i++) { memset(&io[i], 0, sizeof io[i]); io[i].aio_fildes = fd; io[i].aio_lio_opcode = IOCB_CMD_PWRITE; io[i].aio_buf = (long)b; io[i].aio_nbytes = 4096; io[i].aio_offset = (k + i) * 4096; p[i] = &io[i]; }
		if (syscall(SYS_io_submit, c, 4, p) != 4) { perror("io_submit"); exit(2); } for (int n = 0; n < 4;) { int r = syscall(SYS_io_getevents, c, 1, 4, e, 0); for (int i = 0; i < r; i++) if (e[i].res != 4096) { printf("aio %ld\n", (long)e[i].res); exit(2); } n += r; } for (int i = 0; i < 4; i++) x[k + i] = 1; nx += 4; } return 0; }
int main(int c, char **v) { f = v[1]; close(open(f, O_CREAT | O_TRUNC | O_RDWR, 0600)); pthread_t t[2]; pthread_create(t, 0, app, 0); pthread_create(t + 1, 0, ext, 0); sleep(atoi(v[2])); stop = 1; pthread_join(t[0], 0); pthread_join(t[1], 0);
	int fd = open(f, O_RDONLY); char b[4096]; struct stat st; fstat(fd, &st); long both = 0, bad = 0, wrong = 0; for (long k = 0; k < st.st_size / 4096; k++) { pread(fd, b, 4096, k * 4096); if (memcmp(b, b + 1, 4095)) wrong++; if (a[k] && x[k]) { both++; if (b[0] != 'X') bad++; } else if (b[0] != (a[k] ? 'A' : x[k] ? 'X' : 0)) wrong++; }
	printf("%ld appends, %ld others, same place %ld: append on top of a later write %ld, wrong blocks %ld\n", na, nx, both, bad, wrong); return bad || wrong; }
