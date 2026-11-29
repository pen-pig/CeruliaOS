#ifndef CERULIA_RUNTIME_SYNC_H
#define CERULIA_RUNTIME_SYNC_H

#include "runtime_threads.h"

/* Native synchronization substrate, not a POSIX or libc++ ABI. All
 * objects must stay mapped and alive for every concurrent operation. */
static inline int cerulia_wait32(uint32_t *word, uint32_t expected, uint32_t timeout_ms) {
    return cerulia_call3(SYS_ATOMIC_WAIT32, (uintptr_t)word, expected, timeout_ms);
}

static inline int cerulia_wake32(uint32_t *word, uint32_t max_waiters) {
    return cerulia_call3(SYS_ATOMIC_WAKE32, (uintptr_t)word, max_waiters, 0);
}

static inline int cerulia_monotonic_ms(uint64_t *now) {
    return cerulia_call3(SYS_MONOTONIC_MS, (uintptr_t)now, 0, 0);
}

typedef struct { uint32_t state; } cerulia_mutex_t;
typedef struct { uint32_t generation; } cerulia_cond_t;
#define CERULIA_MUTEX_INIT {0}
#define CERULIA_COND_INIT {0}
#define CERULIA_TIMED_OUT 2

/* Non-recursive. Owner-only unlock. trylock returns 1 if it acquired. */
static inline int cerulia_mutex_trylock(cerulia_mutex_t *m) {
    uint32_t unlocked = 0;
    return __atomic_compare_exchange_n(&m->state, &unlocked, 1, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline int cerulia_mutex_lock(cerulia_mutex_t *m) {
    if (cerulia_mutex_trylock(m)) return 0;
    /* 0=free, 1=fast path, 2=held with possible sleepers. An acquiring
     * waiter keeps the contended state so its unlock propagates a wake. */
    while (__atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE) != 0)
        if (cerulia_wait32(&m->state, 2, 0) < 0) return -1;
    return 0;
}

static inline int cerulia_mutex_unlock(cerulia_mutex_t *m) {
    uint32_t old = __atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE);
    if (old == 2) return cerulia_wake32(&m->state, 1) < 0 ? -1 : 0;
    return old == 1 ? 0 : -1;
}

static inline int cerulia_cond_notify(cerulia_cond_t *cv, uint32_t count) {
    if (!count) return -1;
    __atomic_add_fetch(&cv->generation, 1, __ATOMIC_RELEASE);
    return cerulia_wake32(&cv->generation, count) < 0 ? -1 : 0;
}

static inline int cerulia_cond_notify_one(cerulia_cond_t *cv) {
    return cerulia_cond_notify(cv, 1);
}

static inline int cerulia_cond_notify_all(cerulia_cond_t *cv) {
    return cerulia_cond_notify(cv, UINT32_MAX);
}

/* Called with m held. Reacquires m before returning (unless m itself
 * is invalid). Recheck the protected predicate after any success. */
static inline int cerulia_cond_wait(cerulia_cond_t *cv, cerulia_mutex_t *m) {
    uint32_t seq = __atomic_load_n(&cv->generation, __ATOMIC_RELAXED);
    if (cerulia_mutex_unlock(m) != 0) return -1;
    int rc = cerulia_wait32(&cv->generation, seq, 0);
    if (cerulia_mutex_lock(m) != 0) return -1;
    return rc < 0 ? -1 : 0;
}

/* Absolute deadline in the same monotonic millisecond domain; timeout
 * includes the condition wait, not any time later spent reacquiring m. */
static inline int cerulia_cond_wait_until(cerulia_cond_t *cv, cerulia_mutex_t *m, uint64_t deadline) {
    uint64_t now;
    if (cerulia_monotonic_ms(&now) != 0) return -1;
    if (now >= deadline) return CERULIA_TIMED_OUT;
    uint32_t seq = __atomic_load_n(&cv->generation, __ATOMIC_RELAXED);
    if (cerulia_mutex_unlock(m) != 0) return -1;
    int rc;
    for (;;) {
        uint64_t left = deadline - now;
        uint32_t slice = left > 0x7fffffffu ? 0x7fffffffu : (uint32_t)left;
        rc = cerulia_wait32(&cv->generation, seq, slice);
        if (rc != CERULIA_TIMED_OUT) break;
        if (cerulia_monotonic_ms(&now) != 0) { rc = -1; break; }
        if (now >= deadline) break;
    }
    if (cerulia_mutex_lock(m) != 0) return -1;
    return rc == 1 ? 0 : rc;
}

#endif
