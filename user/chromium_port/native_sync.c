// Shared by Rust std and Chromium's POSIX-facing thread utilities.
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include "runtime_sync.h"

int sched_yield(void) {
    if (cerulia_call3(SYS_THREAD_YIELD, 0, 0, 0)) {
        errno = ENOSYS;
        return -1;
    }
    return 0;
}

pthread_t pthread_self(void) {
    int tid = cerulia_call3(SYS_GETTID, 0, 0, 0);
    if (tid <= 0) abort();
    return (pthread_t)(uintptr_t)tid;
}

int (pthread_equal)(pthread_t a, pthread_t b) {
    return a == b;
}

int nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000) {
        errno = EINVAL;
        return -1;
    }
    uint64_t seconds = req->tv_sec;
    uint32_t frac = (req->tv_nsec + 999999L) / 1000000L;
    uint32_t word = 0;
    while (seconds || frac) {
        uint32_t chunk = seconds > 2000000 ? 2000000 : (uint32_t)seconds;
        if (cerulia_wait32(&word, 0, chunk * 1000 + frac) != CERULIA_TIMED_OUT) {
            errno = EIO;
            return -1;
        }
        seconds -= chunk;
        frac = 0;
    }
    return 0;
}

// Zero is an infinite wait at the kernel boundary. Rust handles zero-length
// durations before calling. Negative results indicate an invalid wait object.
int cerulia_std_wait32(uint32_t *word, uint32_t expected, uint32_t ms) {
    int rc = cerulia_wait32(word, expected, ms);
    if (rc < 0) abort();
    return rc;
}

int cerulia_std_wake32(uint32_t *word, uint32_t count) {
    int rc = cerulia_wake32(word, count);
    if (rc < 0) abort();
    return rc;
}

uint64_t cerulia_std_clock_ms(int wall) {
    uint64_t ms;
    if (cerulia_call3(wall ? SYS_REALTIME_MS : SYS_MONOTONIC_MS, (uintptr_t)&ms, 0, 0))
        abort();
    return ms;
}

// Private process-local mutexes and condition variables. Match the SDK's
// opaque storage, including all-zero static initializers, not Linux futexes.
typedef struct __attribute__((may_alias)) {
    cerulia_mutex_t lock;
    uint32_t owner, depth, type;
} native_mutex;
typedef struct __attribute__((may_alias)) {
    cerulia_cond_t cv;
    uint32_t monotonic;
} native_cond;
_Static_assert(sizeof(native_mutex) <= sizeof(pthread_mutex_t) &&
               _Alignof(native_mutex) <= _Alignof(pthread_mutex_t), "mutex ABI");
_Static_assert(sizeof(native_cond) <= sizeof(pthread_cond_t) &&
               _Alignof(native_cond) <= _Alignof(pthread_cond_t), "cond ABI");

int pthread_mutexattr_init(pthread_mutexattr_t *a) { a->__attr = PTHREAD_MUTEX_NORMAL; return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t *a) { (void)a; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type) {
    if (type != PTHREAD_MUTEX_NORMAL && type != PTHREAD_MUTEX_RECURSIVE &&
        type != PTHREAD_MUTEX_ERRORCHECK) return EINVAL;
    a->__attr = type;
    return 0;
}
int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
    *(native_mutex *)m = (native_mutex){.type = a ? a->__attr : PTHREAD_MUTEX_NORMAL};
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t *m) {
    return __atomic_load_n(&((native_mutex *)m)->lock.state, __ATOMIC_RELAXED) ? EBUSY : 0;
}
static int acquire(native_mutex *m, int try_only) {
    uint32_t me = (uintptr_t)pthread_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == me) {
        if (m->type != PTHREAD_MUTEX_RECURSIVE) return try_only ? EBUSY : EDEADLK;
        if (m->depth == UINT32_MAX) return EAGAIN;
        ++m->depth;
        return 0;
    }
    if (try_only) {
        if (!cerulia_mutex_trylock(&m->lock)) return EBUSY;
    } else if (cerulia_mutex_lock(&m->lock)) return EINVAL;
    m->depth = 1;
    __atomic_store_n(&m->owner, me, __ATOMIC_RELAXED);
    return 0;
}
int pthread_mutex_lock(pthread_mutex_t *m) { return acquire((native_mutex *)m, 0); }
int pthread_mutex_trylock(pthread_mutex_t *m) { return acquire((native_mutex *)m, 1); }
int pthread_mutex_unlock(pthread_mutex_t *mutex) {
    native_mutex *m = (native_mutex *)mutex;
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != (uintptr_t)pthread_self()) return EPERM;
    if (--m->depth) return 0;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    return cerulia_mutex_unlock(&m->lock) ? EINVAL : 0;
}

int pthread_condattr_init(pthread_condattr_t *a) { a->__attr = CLOCK_REALTIME; return 0; }
int pthread_condattr_destroy(pthread_condattr_t *a) { (void)a; return 0; }
int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock) {
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) return EINVAL;
    a->__attr = clock;
    return 0;
}
int pthread_cond_init(pthread_cond_t *cv, const pthread_condattr_t *a) {
    *(native_cond *)cv = (native_cond){.monotonic = a && a->__attr == CLOCK_MONOTONIC};
    return 0;
}
int pthread_cond_destroy(pthread_cond_t *cv) { (void)cv; return 0; }
int pthread_cond_signal(pthread_cond_t *cv) {
    return cerulia_cond_notify_one(&((native_cond *)cv)->cv) ? EINVAL : 0;
}
int pthread_cond_broadcast(pthread_cond_t *cv) {
    return cerulia_cond_notify_all(&((native_cond *)cv)->cv) ? EINVAL : 0;
}
static int wait_cond(native_cond *c, native_mutex *m, const struct timespec *ts) {
    uint32_t me = (uintptr_t)pthread_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != me) return EPERM;
    if (m->depth != 1) return EINVAL;
    uint64_t deadline = 0;
    if (ts) {
        if (ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) return EINVAL;
        if (ts->tv_sec < 0) return ETIMEDOUT;
        uint64_t secs = (uint64_t)ts->tv_sec;
        deadline = secs > (UINT64_MAX - 1000) / 1000 ? UINT64_MAX :
                   secs * 1000 + (ts->tv_nsec + 999999L) / 1000000L;
        if (!c->monotonic) {
            uint64_t wall, mono;
            if (cerulia_call3(SYS_REALTIME_MS, (uintptr_t)&wall, 0, 0) ||
                cerulia_monotonic_ms(&mono)) return EINVAL;
            uint64_t delta = deadline > wall ? deadline - wall : 0;
            deadline = delta > UINT64_MAX - mono ? UINT64_MAX : mono + delta;
        }
    }
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    int rc = ts ? cerulia_cond_wait_until(&c->cv, &m->lock, deadline)
                : cerulia_cond_wait(&c->cv, &m->lock);
    m->depth = 1;
    __atomic_store_n(&m->owner, me, __ATOMIC_RELAXED);
    return rc == CERULIA_TIMED_OUT ? ETIMEDOUT : rc ? EINVAL : 0;
}
int pthread_cond_wait(pthread_cond_t *cv, pthread_mutex_t *m) {
    return wait_cond((native_cond *)cv, (native_mutex *)m, NULL);
}
int pthread_cond_timedwait(pthread_cond_t *cv, pthread_mutex_t *m, const struct timespec *ts) {
    if (!ts) return EINVAL;
    return wait_cond((native_cond *)cv, (native_mutex *)m, ts);
}

// SkSemaphore calls these only on its contended path. Each post must wake
// one waiter even when other unconsumed tokens are already present.
int sem_init(sem_t *s, int shared, unsigned value) {
    if (shared || value > INT_MAX) { errno = shared ? ENOSYS : EINVAL; return -1; }
    __atomic_store_n(&s->__val[0], (int)value, __ATOMIC_RELAXED);
    return 0;
}
int sem_destroy(sem_t *s) { (void)s; return 0; }
int sem_getvalue(sem_t *s, int *value) {
    *value = __atomic_load_n(&s->__val[0], __ATOMIC_RELAXED);
    return 0;
}
int sem_post(sem_t *s) {
    int n = __atomic_load_n(&s->__val[0], __ATOMIC_RELAXED);
    do {
        if (n == INT_MAX) { errno = EOVERFLOW; return -1; }
    } while (!__atomic_compare_exchange_n(&s->__val[0], &n, n + 1, 0,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    if (cerulia_wake32((uint32_t *)&s->__val[0], 1) < 0) abort();
    return 0;
}
static int take_token(sem_t *s, int block, const struct timespec *deadline) {
    for (;;) {
        int n = __atomic_load_n(&s->__val[0], __ATOMIC_RELAXED);
        if (n) {
            if (__atomic_compare_exchange_n(&s->__val[0], &n, n - 1, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
            continue;
        }
        if (!block) { errno = EAGAIN; return -1; }
        uint32_t timeout = 0;
        if (deadline) {
            if (deadline->tv_nsec < 0 || deadline->tv_nsec >= 1000000000L) {
                errno = EINVAL;
                return -1;
            }
            uint64_t now;
            if (cerulia_call3(SYS_REALTIME_MS, (uintptr_t)&now, 0, 0)) { errno = EIO; return -1; }
            uint64_t sec = deadline->tv_sec < 0 ? 0 : (uint64_t)deadline->tv_sec;
            uint64_t end = sec > (UINT64_MAX - 1000) / 1000 ? UINT64_MAX :
                           sec * 1000 + (deadline->tv_nsec + 999999L) / 1000000L;
            if (end <= now) { errno = ETIMEDOUT; return -1; }
            timeout = end - now > INT_MAX ? INT_MAX : (uint32_t)(end - now);
        }
        if (cerulia_wait32((uint32_t *)&s->__val[0], 0, timeout) < 0) { errno = EINVAL; return -1; }
    }
}
int sem_wait(sem_t *s) { return take_token(s, 1, NULL); }
int sem_trywait(sem_t *s) { return take_token(s, 0, NULL); }
int sem_timedwait(sem_t *s, const struct timespec *ts) { return take_token(s, 1, ts); }
