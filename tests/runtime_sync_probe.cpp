// Run real C++ code on Cerulia's native worker ABI, without a host libc.
#include "runtime_sync.h"
#ifdef CERULIA_LIBCXX_HEADERS
#include <atomic>
#include <chrono>
#include <mutex>
#ifndef _LIBCPP_VERSION
#error "The optional header smoke must use actual libc++ headers"
#endif
#endif

static uint32_t gate, entered, returned;
static uint32_t available, consumed, produced;
static cerulia_mutex_t lock = CERULIA_MUTEX_INIT;
static cerulia_cond_t not_empty = CERULIA_COND_INIT;
static cerulia_cond_t not_full = CERULIA_COND_INIT;

static __attribute__((noreturn)) void report(int ok) {
    static const char pass[] = "NATIVE SYNC PASS\n";
    static const char fail[] = "NATIVE SYNC FAIL\n";
    cerulia_call3(1, 1, (uintptr_t)(ok ? pass : fail), sizeof(pass) - 1);
    cerulia_call3(2, !ok, 0, 0);
    __builtin_trap();
}

static void require(int pass) {
    if (!pass) report(0);
}

#ifdef CERULIA_LIBCXX_HEADERS
// This uses libc++'s generic RAII guard with a Cerulia BasicLockable.
// Neither std::mutex nor the host pthread implementation is linked.
struct NativeLock {
    cerulia_mutex_t state = CERULIA_MUTEX_INIT;
    void lock() { require(cerulia_mutex_lock(&state) == 0); }
    void unlock() { require(cerulia_mutex_unlock(&state) == 0); }
};
static NativeLock header_lock;
static std::atomic<uint32_t> header_atomic{0};
static uint32_t header_iterations;

static void check_headers() {
    std::lock_guard<NativeLock> guard(header_lock);
    ++header_iterations;
    header_atomic.fetch_add(1, std::memory_order_relaxed);
}
static constexpr uint64_t tick_window = std::chrono::milliseconds(20).count();
#else
static constexpr uint64_t tick_window = 20;
#endif

static int reach(uint32_t *word, uint32_t target) {
    for (;;) {
        uint32_t n = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        if (n == target) return 1;
        if (n > target) return 0;
        int rc = cerulia_wait32(word, n, 1500);
        if (rc < 0 || rc == CERULIA_TIMED_OUT) return 0;
    }
}

static uint32_t wait_on_gate(void *) {
    __atomic_add_fetch(&entered, 1, __ATOMIC_RELEASE);
    if (cerulia_wake32(&entered, 1) < 0 || cerulia_wait32(&gate, 0, 1000) != 0)
        return 1;
    __atomic_add_fetch(&returned, 1, __ATOMIC_RELEASE);
    return cerulia_wake32(&returned, 1) < 0 ? 2 : 0;
}

static uint32_t producer(void *) {
    for (unsigned i = 0; i < 48; ++i) {
#ifdef CERULIA_LIBCXX_HEADERS
        check_headers();
#endif
        if (cerulia_mutex_lock(&lock) != 0) return 3;
        while (available == 2) if (cerulia_cond_wait(&not_full, &lock) != 0) return 4;
        ++available;
        ++produced;
        if (cerulia_cond_notify_one(&not_empty) || cerulia_mutex_unlock(&lock)) return 5;
    }
    return 0;
}

static void join_ok(int tid) {
    uint32_t status = 0xff;
    require(tid > 0 && cerulia_thread_join(tid, &status) == tid && status == 0);
}

static void verify_process_keys() {
    int addr = cerulia_call3(SYS_VM_ALLOC, 4096, RUNTIME_VM_SHARED, 0);
    require(addr > 0);
    auto *shared = (uint32_t *)(uintptr_t)addr;
    int pid = cerulia_call3(43, 0, 0, 0);
    require(pid >= 0);
    if (!pid) {
        __atomic_store_n(shared, 1, __ATOMIC_RELEASE);
        cerulia_wake32(shared, 1);
        /* Parent has &gate at the same VA, but must not wake this child. */
        int result = cerulia_wait32(&gate, 0, 150);
        cerulia_call3(2, result == CERULIA_TIMED_OUT ? 0 : 6, 0, 0);
        __builtin_trap();
    }
    uint32_t delay = 0;
    require(reach(shared, 1));
    require(cerulia_wait32(&delay, 0, 25) == CERULIA_TIMED_OUT);
    require(cerulia_wake32(&gate, UINT32_MAX) == 0);
    uint32_t status = 1;
    require(cerulia_call3(44, (uint32_t)pid, (uintptr_t)&status, 0) == pid && status == 0);
    require(cerulia_call3(SYS_VM_RELEASE, (uint32_t)addr, 0, 0) == 0);
}

extern "C" void _start(void) {
    uint32_t local = 0;
    uint64_t before, after;
    // Do this before the feature bit check, so an old kernel fails by ABI.
    require(cerulia_monotonic_ms(&before) == 0 &&
            (cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_ATOMIC_WAIT));
    require(cerulia_call3(SYS_MONOTONIC_MS, 0x00200000, 0, 0) == -1);
    require(cerulia_call3(SYS_ATOMIC_WAIT32, 0x00200000, 0, 1) == -1);
    require(cerulia_call3(SYS_ATOMIC_WAKE32, (uintptr_t)&gate + 1, 1, 0) == -1);
    require(cerulia_wake32(&gate, 0) == -1 && cerulia_wait32(&local, 7, 20) == 1);
    require(cerulia_wait32(&local, 0, 25) == CERULIA_TIMED_OUT);
    require(cerulia_monotonic_ms(&after) == 0 && after - before >= 25);

    require(cerulia_mutex_lock(&lock) == 0);
    require(cerulia_cond_wait_until(&not_empty, &lock, after + tick_window) == CERULIA_TIMED_OUT);
    require(cerulia_monotonic_ms(&before) == 0 && before >= after + tick_window);
    // Timeout always leaves the mutex held, including an already expired deadline.
    require(cerulia_cond_wait_until(&not_empty, &lock, after) == CERULIA_TIMED_OUT);
    require(cerulia_mutex_trylock(&lock) == 0 && cerulia_mutex_unlock(&lock) == 0);
    verify_process_keys();

    int bytes = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    require(bytes > 0);
    int a = cerulia_call3(SYS_VM_ALLOC, (uint32_t)bytes, 0, 0);
    int b = cerulia_call3(SYS_VM_ALLOC, (uint32_t)bytes, 0, 0);
    require(a > 0 && b > 0);
    cerulia_thread_start_t entry = {wait_on_gate, 0};
    int x = cerulia_thread_start((void *)(uintptr_t)a, &entry);
    int y = cerulia_thread_start((void *)(uintptr_t)b, &entry);
    require(x > 0 && y > 0 && reach(&entered, 2));
    require(cerulia_wait32(&local, 0, 25) == CERULIA_TIMED_OUT);
    require(cerulia_wake32(&gate, 1) == 1 && reach(&returned, 1));
    require(cerulia_wake32(&gate, UINT32_MAX) == 1 && reach(&returned, 2));
    join_ok(x);
    join_ok(y);
    require(cerulia_wake32(&gate, UINT32_MAX) == 0);

    entry.run = producer;
    require(cerulia_mutex_lock(&lock) == 0);
    x = cerulia_thread_start((void *)(uintptr_t)a, &entry);
    y = cerulia_thread_start((void *)(uintptr_t)b, &entry);
    require(x > 0 && y > 0);
    // Let both producers contend for the held mutex.
    require(cerulia_wait32(&local, 0, 25) == CERULIA_TIMED_OUT);
    require(cerulia_mutex_unlock(&lock) == 0);
    while (consumed != 96) {
        require(cerulia_mutex_lock(&lock) == 0);
        while (!available)
            require(cerulia_cond_wait(&not_empty, &lock) == 0);
        --available;
        ++consumed;
        require(cerulia_cond_notify_all(&not_full) == 0 && cerulia_mutex_unlock(&lock) == 0);
    }
    join_ok(x);
    join_ok(y);
    require(produced == 96 && available == 0);
#ifdef CERULIA_LIBCXX_HEADERS
    require(header_iterations == 96 && header_atomic.load() == 96);
    static const char ok[] = "LIBCXX HEADERS PASS\n";
    cerulia_call3(1, 1, (uintptr_t)ok, sizeof(ok) - 1);
#endif
    require(cerulia_call3(SYS_VM_RELEASE, (uint32_t)a, 0, 0) == 0);
    require(cerulia_call3(SYS_VM_RELEASE, (uint32_t)b, 0, 0) == 0);
    report(1);
}
