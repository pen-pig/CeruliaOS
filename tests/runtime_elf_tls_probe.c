/* Real i386 local-exec relocations: no manual GS initialization. */
#include "runtime_threads.h"

#ifdef __cplusplus
#define TLS_VAR thread_local
#else
#define TLS_VAR __thread
#endif
#ifdef TLS_ZERO_ONLY
#define TLS_INITIAL 0u
#else
#define TLS_INITIAL 0x12345678u
#endif
static TLS_VAR volatile uint32_t value __attribute__((aligned(128))) = TLS_INITIAL;
static TLS_VAR volatile uint32_t zeros[1300] __attribute__((aligned(256)));

static int tls_matches(uint32_t v, uint32_t z) {
    const volatile uint32_t *p = &value;
    const volatile uint32_t *q = &zeros[0];
    /* Force GCC to materialize both addresses (including GS:0), in
     * addition to its direct negative-GS-offset loads/stores. */
    __asm__ volatile("" : "+r"(p), "+r"(q));
    return value == v && *p == v && zeros[0] == z && zeros[1299] == z &&
           ((uintptr_t)p & 127u) == 0 && ((uintptr_t)q & 255u) == 0 &&
           cerulia_call3(52, (uintptr_t)p, 4, 0) == -1;
}

static uint32_t worker(void *arg) {
    if (!tls_matches(TLS_INITIAL, 0)) return 1;
    value = *(const uint32_t *)arg;
    zeros[0] = zeros[1299] = 9;
    return tls_matches(*(const uint32_t *)arg, 9) ? 77 : 2;
}

static int run_workers(uint32_t input) {
    cerulia_thread_start_t start = {worker, &input};
    int bytes = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    if (bytes <= (int)RUNTIME_THREAD_MIN_STACK) return 0;
    int short_stack = cerulia_call3(SYS_VM_ALLOC, RUNTIME_THREAD_MIN_STACK, 0, 0);
    if (short_stack <= 0 ||
        cerulia_thread_start((void *)(uintptr_t)short_stack, &start) != -1 ||
        cerulia_call3(SYS_VM_RELEASE, (uint32_t)short_stack, 0, 0) != 0) return 0;
    int stack = cerulia_call3(SYS_VM_ALLOC, (uint32_t)bytes, 0, 0);
    if (stack <= 0) return 0;
    for (uint32_t i = 0; i < 2; ++i) { /* same VA must be reinitialized */
        int tid = cerulia_thread_start((void *)(uintptr_t)stack, &start);
        uint32_t status = 0;
        if (tid <= 0 || cerulia_thread_join(tid, &status) != tid || status != 77)
            return 0;
    }
    return cerulia_call3(SYS_VM_RELEASE, (uint32_t)stack, 0, 0) == 0;
}

static __attribute__((noreturn)) void finish(int ok) {
    static const char pass[] = "ELF TLS PASS\n";
    static const char fail[] = "ELF TLS FAIL\n";
    cerulia_call3(1, 1, (uintptr_t)(ok ? pass : fail), sizeof(pass) - 1);
    cerulia_call3(2, !ok, 0, 0);
    __builtin_trap();
}

#ifdef __cplusplus
extern "C"
#endif
void _start(void) {
    if (!tls_matches(TLS_INITIAL, 0) ||
        !(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_ELF_TLS))
        finish(0);
    value = 31;
    zeros[0] = zeros[1299] = 42;
    if (!run_workers(89) || !tls_matches(31, 42)) finish(0);
    int pid = cerulia_call3(43, 0, 0, 0);
    if (pid < 0) finish(0);
    if (pid == 0) {
        if (!tls_matches(31, 42)) finish(0);
        value = 55;
        zeros[0] = zeros[1299] = 63;
        finish(run_workers(67) && tls_matches(55, 63));
    }
    uint32_t status = 1;
    finish(cerulia_call3(44, (uint32_t)pid, (uintptr_t)&status, 0) == pid &&
           status == 0 && tls_matches(31, 42));
}
