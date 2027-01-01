// nvbench.c：只读的 NVMe 基准测试（O_DIRECT pread，N 个线程），用于比较 MSI-X 与 INTx。
// 用法：nvbench <dev> <rand|seq> <block_bytes> <threads> <seconds> <span_GiB>
// 从不写盘。打印 IOPS、MiB/s、平均延迟以及进程 CPU 时间（user+sys）。
// 编译（交叉编译，静态链接）：aarch64-linux-gnu-gcc -O2 -static -pthread -o nvbench.aarch64 nvbench.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static const char *dev;
static int is_rand;
static size_t bs;
static double secs;
static uint64_t span;
static volatile int stop;

typedef struct { int id; uint64_t ops; double lat_sum; } worker_t;

static double now(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static int parse_u64(const char *s, uint64_t *out) {
  if (!s || !*s || s[0] == '-') return -1;
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 0);
  if (errno || !end || *end != '\0') return -1;
  *out = (uint64_t)v;
  return 0;
}

static int parse_double_pos(const char *s, double *out) {
  if (!s || !*s) return -1;
  errno = 0;
  char *end = NULL;
  double v = strtod(s, &end);
  if (errno || !end || *end != '\0' || !(v > 0.0)) return -1;
  *out = v;
  return 0;
}

static void *run(void *arg) {
  worker_t *w = arg;
  int fd = open(dev, O_RDONLY | O_DIRECT);
  if (fd < 0) { perror("open"); exit(1); }
  void *buf;
  if (posix_memalign(&buf, 4096, bs)) { fprintf(stderr, "posix_memalign failed\n"); close(fd); exit(1); }
  uint64_t x = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(w->id + 1) * 0xBF58476D1CE4E5B9ULL;
  uint64_t blocks = span / bs, seq = (blocks / 64) * (uint64_t)w->id;
  while (!stop) {
    uint64_t blk;
    if (is_rand) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; blk = x % blocks; }
    else { blk = seq++ % blocks; }
    double t0 = now();
    ssize_t nr = pread(fd, buf, bs, (off_t)(blk * bs));
    if (nr < 0) { perror("pread"); free(buf); close(fd); exit(1); }
    if ((size_t)nr != bs) {
      fprintf(stderr, "pread short read/EOF at offset %llu: got %zd, expected %zu\n",
              (unsigned long long)(blk * bs), nr, bs);
      free(buf); close(fd); exit(1);
    }
    w->lat_sum += now() - t0;
    w->ops++;
  }
  close(fd); free(buf);
  return NULL;
}

int main(int argc, char **argv) {
  if (argc != 7) { fprintf(stderr, "usage: %s dev rand|seq bs threads secs span_GiB\n", argv[0]); return 2; }
  dev = argv[1];
  if (!strcmp(argv[2], "rand")) is_rand = 1;
  else if (!strcmp(argv[2], "seq")) is_rand = 0;
  else { fprintf(stderr, "ERROR: mode must be 'rand' or 'seq'\n"); return 2; }

  uint64_t bs_u = 0, n_u = 0, span_gib = 0;
  if (parse_u64(argv[3], &bs_u) || bs_u == 0 || (bs_u % 4096) != 0 || bs_u > (1ULL << 30)) {
    fprintf(stderr, "ERROR: bs must be a positive multiple of 4096 (<= 1 GiB)\n"); return 2;
  }
  if (parse_u64(argv[4], &n_u) || n_u == 0 || n_u > 4096) {
    fprintf(stderr, "ERROR: threads must be in 1..4096\n"); return 2;
  }
  if (parse_double_pos(argv[5], &secs)) {
    fprintf(stderr, "ERROR: secs must be > 0\n"); return 2;
  }
  if (parse_u64(argv[6], &span_gib) || span_gib == 0 || span_gib > (UINT64_MAX >> 30)) {
    fprintf(stderr, "ERROR: span_GiB must be positive and fit in uint64 bytes\n"); return 2;
  }
  bs = (size_t)bs_u;
  int n = (int)n_u;
  span = span_gib << 30;
  if (span < bs) { fprintf(stderr, "ERROR: span (%llu bytes) must be >= bs (%zu bytes)\n", (unsigned long long)span, bs); return 2; }

  worker_t *w = calloc((size_t)n, sizeof *w);
  pthread_t *th = calloc((size_t)n, sizeof *th);
  if (!w || !th) { fprintf(stderr, "ERROR: out of memory\n"); free(w); free(th); return 2; }
  double t0 = now();
  int started = 0;
  for (int i = 0; i < n; i++) {
    w[i].id = i;
    int rc = pthread_create(&th[i], 0, run, &w[i]);
    if (rc != 0) {
      fprintf(stderr, "ERROR: pthread_create(%d) failed: %s\n", i, strerror(rc));
      stop = 1;
      for (int j = 0; j < started; j++) pthread_join(th[j], 0);
      free(w); free(th);
      return 1;
    }
    started++;
  }
  while (now() - t0 < secs) usleep(10000);
  stop = 1;
  uint64_t ops = 0; double lat = 0;
  for (int i = 0; i < n; i++) { pthread_join(th[i], 0); ops += w[i].ops; lat += w[i].lat_sum; }
  double el = now() - t0;
  struct rusage ru; getrusage(RUSAGE_SELF, &ru);
  double cpu = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
  printf("%s bs=%zu thr=%d: %.0f IOPS  %.1f MiB/s  lat %.1f us  proc_cpu %.2f s / %.1f s\n",
         argv[2], bs, n, ops / el, ops * (double)bs / el / 1048576.0, ops ? lat / ops * 1e6 : 0, cpu, el);
  free(w); free(th);
  return 0;
}
