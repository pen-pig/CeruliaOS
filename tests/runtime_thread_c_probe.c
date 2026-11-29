/* Built freestanding by the host's normal 32-bit toolchain, then exec'ed
 * in Cerulia. Use release/acquire for shared data, not volatile aliases. */
#include "runtime_threads.h"

static uint32_t result;

static uint32_t worker(void *arg) {
    uint32_t input = *(const uint32_t *)arg;
    __atomic_store_n(&result, input * 3u, __ATOMIC_RELEASE);
    return 73; /* the user-space dispatch helper turns return into exit */
}

static __attribute__((noreturn)) void report(int ok) {
    static const char pass[] = "C THREAD PASS\n";
    static const char fail[] = "C THREAD FAIL\n";
    const char *msg = ok ? pass : fail;
    cerulia_call3(1, 1, (uintptr_t)msg, sizeof(pass) - 1);
    cerulia_call3(2, !ok, 0, 0);
    __builtin_trap();
}

void _start(void) {
    uint32_t input = 81;
    cerulia_thread_start_t start = {worker, &input};
    int stack = cerulia_call3(SYS_VM_ALLOC, RUNTIME_THREAD_MIN_STACK, 0, 0);
    if (stack <= 0) report(0);
    int tid = cerulia_thread_start((void *)(uintptr_t)stack, &start);
    uint32_t status;
    if (tid <= 0 || cerulia_thread_join(tid, &status) != tid ||
        status != 73 || __atomic_load_n(&result, __ATOMIC_ACQUIRE) != 243)
        report(0);
    report(cerulia_call3(SYS_VM_RELEASE, (uint32_t)stack, 0, 0) == 0);
}
