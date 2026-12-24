// Clock ABI for Chromium and its in-tree libc++. Use the SDK's time64
// declarations so that the symbol names match the i686 callers.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "runtime_threads.h"

// Cerulia exposes UTC only until a timezone database is implemented.
long timezone = 0;
int daylight = 0;
static char utc_zone[] = "UTC";
char *tzname[2] = {utc_zone, utc_zone};
void tzset(void) {}

// No zone database yet. Keep libc in UTC, including musl's tm_zone
// pointer, and use the same time64 conversions for pre/post-2038 dates.
const char __utc[] = "UTC";
static _Thread_local struct tm broken_down;

struct tm *localtime_r(const time_t *seconds, struct tm *result) {
    return gmtime_r(seconds, result);
}

struct tm *gmtime(const time_t *seconds) {
    return gmtime_r(seconds, &broken_down);
}

struct tm *localtime(const time_t *seconds) {
    return localtime_r(seconds, &broken_down);
}

time_t mktime(struct tm *value) { return timegm(value); }

unsigned sleep(unsigned seconds) {
    struct timespec duration = {seconds, 0};
    // The current runtime does not deliver POSIX signals; on failure report
    // the duration as unslept rather than claiming the timer completed.
    return nanosleep(&duration, NULL) == 0 ? 0 : seconds;
}

int usleep(useconds_t us) {
    struct timespec duration = {us / 1000000u, (long)(us % 1000000u) * 1000};
    return nanosleep(&duration, NULL);
}

static int read_ms(clockid_t id, uint64_t *ms) {
    if (id != CLOCK_MONOTONIC && id != CLOCK_REALTIME) {
        errno = EINVAL;
        return -1;
    }
    if (cerulia_call3(id == CLOCK_MONOTONIC ? SYS_MONOTONIC_MS : SYS_REALTIME_MS,
                      (uintptr_t)ms, 0, 0)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int clock_gettime(clockid_t id, struct timespec *out) {
    uint64_t ms;
    if (read_ms(id, &ms)) return -1;
    out->tv_sec = ms / 1000;
    out->tv_nsec = (long)(ms % 1000) * 1000000;
    return 0;
}

int gettimeofday(struct timeval *out, void *zone) {
    (void)zone;
    uint64_t ms;
    if (read_ms(CLOCK_REALTIME, &ms)) return -1;
    out->tv_sec = ms / 1000;
    out->tv_usec = (ms % 1000) * 1000;
    return 0;
}

time_t time(time_t *out) {
    uint64_t ms;
    if (read_ms(CLOCK_REALTIME, &ms)) return (time_t)-1;
    time_t seconds = ms / 1000;
    if (out) *out = seconds;
    return seconds;
}
