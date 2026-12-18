#include "src/base/platform/semaphore.h"
#include "src/base/platform/time.h"
#include "runtime_crt.h"

#if !defined(__cerulia__) || !defined(__i386__)
#error "Use the native Cerulia/i686 semaphore"
#endif

namespace v8::base {
namespace {
bool Take(uint32_t* counter) {
    uint32_t n = __atomic_load_n(counter, __ATOMIC_RELAXED);
    while (n)
        if (__atomic_compare_exchange_n(counter, &n, n - 1, true, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) return true;
    return false;
}
}

Semaphore::Semaphore(int count) : native_handle_((uint32_t)count) {
    if (count < 0) abort();
}
Semaphore::~Semaphore() = default;
void Semaphore::Signal() {
    auto* counter = &native_handle_;
    const uintptr_t wait_address = (uintptr_t)counter;
    uint32_t n = __atomic_load_n(counter, __ATOMIC_RELAXED);
    do {
        if (n == UINT32_MAX) abort();
    } while (!__atomic_compare_exchange_n(counter, &n, n + 1, true, __ATOMIC_RELEASE,
                                          __ATOMIC_RELAXED));
    // StartSynchronously() can free its semaphore as soon as it gets the
    // token. After publication, touch no object memory: the kernel checks
    // the VA and any wake at an already reused key is merely spurious.
    (void)cerulia_call3(SYS_ATOMIC_WAKE32, wait_address, 1, 0);
}
void Semaphore::Wait() {
    while (!Take(&native_handle_))
        if (cerulia_wait32(&native_handle_, 0, 0) < 0) abort();
}
bool Semaphore::WaitFor(const TimeDelta& delta) {
    if (Take(&native_handle_)) return true;
    const int64_t us = delta.InMicroseconds();
    if (us <= 0) return false;
    uint64_t now, end;
    if (cerulia_monotonic_ms(&now)) abort();
    const uint64_t duration = (uint64_t)us / 1000u + (us % 1000 != 0);
    if (__builtin_add_overflow(now, duration, &end)) end = UINT64_MAX;
    for (;;) {
        if (now >= end) return false;
        const uint32_t ms = end - now > 0x7fffffffu ? 0x7fffffffu : (uint32_t)(end - now);
        if (cerulia_wait32(&native_handle_, 0, ms) < 0) abort();
        if (Take(&native_handle_)) return true;
        if (cerulia_monotonic_ms(&now)) abort();
    }
}
}
