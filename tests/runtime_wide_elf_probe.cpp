// Statically linked at 256 MiB. A single writable segment spans three
// 4 MiB directories; no host OS symbols or runtime are linked.
#include "runtime_sync.h"

static constexpr unsigned second = 0x400000u / sizeof(uint32_t);
static constexpr unsigned third = 0x800000u / sizeof(uint32_t);
#if defined(WIDE_FRAG_LOAD)
static constexpr unsigned big_bytes = 0x4000000u; // larger than any admitted run in the 128 MiB VM
#elif defined(WIDE_FRAG_FORK)
static constexpr unsigned big_bytes = 0x2001004u; // two copies fit only across disjoint runs
#else
static constexpr unsigned big_bytes = 0x801004u;
#endif
static constexpr unsigned last = big_bytes / sizeof(uint32_t) - 1;
alignas(4096) static uint32_t big[big_bytes / sizeof(uint32_t)];
static __thread volatile uint32_t tls_value = 11;

static __attribute__((noreturn)) void finish(bool ok) {
    static const char pass[] = "WIDE ELF PASS\n";
    static const char fail[] = "WIDE ELF FAIL\n";
    cerulia_call3(1, 1, (uintptr_t)(ok ? pass : fail), sizeof(pass) - 1);
    cerulia_call3(2, !ok, 0, 0);
    __builtin_trap();
}

static uint32_t worker(void *) {
    if (tls_value != 11 || cerulia_wait32(&big[third], 0, 1) != 1) return 1;
    tls_value = 77;
    big[second] = 61;
    return 0;
}

extern "C" void _start(void) {
#ifdef WIDE_WRITE_TEXT
    static const char ready[] = "WIDE TEXT READY\n";
    cerulia_call3(1, 1, (uintptr_t)ready, sizeof(ready) - 1);
    *(volatile uint8_t *)(uintptr_t)_start = 0;
    finish(false);
#endif
    if (!(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_WIDE_ELF) ||
        (uintptr_t)_start < 0x10000000u || tls_value != 11 ||
        big[0] || big[second - 1] || big[second] || big[third] || big[last]) finish(false);
    big[0] = 13;
    big[second - 1] = 29;
    big[second] = 43;
    big[third] = 55;
    big[last] = 149;
    tls_value = 97;
    int stack_bytes = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    if (stack_bytes <= 0) finish(false);
    int stack = cerulia_call3(SYS_VM_ALLOC, (uint32_t)stack_bytes, 0, 0);
    if (stack <= 0) finish(false);
    cerulia_thread_start_t entry = {worker, 0};
    int tid = cerulia_thread_start((void *)(uintptr_t)stack, &entry);
    uint32_t status;
    if (tid <= 0 || cerulia_thread_join(tid, &status) != tid || status != 0 ||
        big[second] != 61 || tls_value != 97 ||
        cerulia_call3(SYS_VM_RELEASE, (uint32_t)stack, 0, 0) != 0) finish(false);
#ifdef WIDE_FRAG_LOAD
    finish(big[last] == 149);
#endif
    int pid = cerulia_call3(43, 0, 0, 0);
    if (pid < 0) finish(false);
    if (pid == 0) {
        if (big[0] != 13 || big[second - 1] != 29 || big[second] != 61 ||
            big[third] != 55 || big[last] != 149 || tls_value != 97) finish(false);
        big[0] = big[second] = big[third] = big[last] = 0;
        tls_value = 99;
        finish(true);
    }
    finish(cerulia_call3(44, (uint32_t)pid, (uintptr_t)&status, 0) == pid &&
           status == 0 && big[0] == 13 && big[second] == 61 &&
           big[third] == 55 && big[last] == 149 && tls_value == 97);
}
