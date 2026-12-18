// Private dependencies of the fixed, single-threaded offline V8 test.
// Unsupported file and profiler operations return failure. No guest fd access.
#include "runtime_threads.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
static FILE console, errors;
FILE *stdout = &console, *stderr = &errors;
int fflush(FILE *f) { return f == stdout || f == stderr ? 0 : -1; }
size_t fwrite(const void *p, size_t size, size_t count, FILE *f) {
  if (!size || count > UINT32_MAX / size || fflush(f))
    return 0;
  int n = cerulia_call3(1, f == stderr ? 2 : 1, (uintptr_t)p, size * count);
  return n > 0 ? (unsigned)n / size : 0;
}
int fclose(FILE *f) { return -1; }
FILE *fopen(const char *p, const char *mode) { return NULL; }
size_t fread(void *p, size_t size, size_t count, FILE *f) { return 0; }
int setvbuf(FILE *f, char *buf, int mode, size_t n) { return -1; }
int open(const char *p, int mode, ...) { return -1; }
int close(int fd) { return -1; }
int backtrace(void **p, int n) { return 0; }
char **backtrace_symbols(void *const *p, int n) { return NULL; }
char *__cxa_demangle(const char *name, char *buf, size_t *size, int *result) {
  if (result)
    *result = -2;
  return NULL;
}
int sigaction(int sig, const void *act, void *old) { return -1; }
int sigemptyset(void *p) { return -1; }
unsigned long pthread_self(void) { return cerulia_call3(SYS_GETTID, 0, 0, 0); }
int pthread_kill(unsigned long t, int sig) { return 38; }
int sched_yield(void) { return -1; }
int clock_gettime(clockid_t id, struct timespec *t) {
  uint64_t ms;
  if (id != CLOCK_MONOTONIC && id != CLOCK_REALTIME)
    return -1;
  if (cerulia_call3(id == CLOCK_MONOTONIC ? SYS_MONOTONIC_MS : SYS_REALTIME_MS,
                    (uintptr_t)&ms, 0, 0))
    return -1;
  t->tv_sec = ms / 1000;
  t->tv_nsec = (ms % 1000) * 1000000;
  return 0;
}
int gettimeofday(struct timeval *tv, void *zone) {
  struct timespec t;
  if (clock_gettime(CLOCK_REALTIME, &t))
    return -1;
  tv->tv_sec = t.tv_sec;
  tv->tv_usec = t.tv_nsec / 1000;
  return 0;
}
int abs(int v) { return v < 0 ? -v : v; }
int isprint(int v) { return v >= 32 && v <= 126; }
int isspace(int v) { return v == ' ' || (v >= 9 && v <= 13); }
// Only fixed, decimal integer flags are accepted by this build.
long __isoc23_strtol(const char *p, char **end, int base) {
  if (base != 10)
    abort();
  long v = 0;
  while (*p >= '0' && *p <= '9') {
    if (v > (2147483647 - (*p - '0')) / 10)
      abort();
    v = v * 10 + (*p++ - '0');
  }
  if (end)
    *end = (char *)p;
  return v;
}
int __isoc23_sscanf(const char *s, const char *fmt, ...) { return -1; }
double strtod(const char *s, char **end) {
  if (end)
    *end = (char *)s;
  return 0;
}
long lrint(double x) {
  long v;
  __asm__("fistpl %0" : "=m"(v) : "t"(x) : "st");
  return v;
}
