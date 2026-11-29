#ifndef CERULIA_RUNTIME_THREADS_H
#define CERULIA_RUNTIME_THREADS_H

#include <stdint.h>
#include "runtime_abi.h"

/* Freestanding i386 C/C++ helpers for the native compute-worker ABI.
 * Not a pthread implementation. Test RUNTIME_CAP_THREADED_VM_ALLOC
 * before adding mappings with workers active on older kernels. */
static inline int cerulia_call3(uint32_t number, uint32_t a, uint32_t b, uint32_t c) {
    int result;
    __asm__ volatile("int $0x80" : "=a"(result) : "0"(number), "b"(a), "c"(b), "d"(c)
                     : "cc", "memory");
    return result;
}

typedef struct {
    uint32_t (*run)(void *);
    void *arg;
} cerulia_thread_start_t;

static inline __attribute__((noreturn)) void cerulia_thread_exit(uint32_t code) {
    (void)cerulia_call3(SYS_THREAD_EXIT, code, 0, 0);
    __builtin_trap(); /* wrong calling context; worker exit never returns */
}

static inline __attribute__((noreturn)) void cerulia_thread_dispatch(void *context) {
    const cerulia_thread_start_t *start = (const cerulia_thread_start_t *)context;
    cerulia_thread_exit(start->run(start->arg));
}

/* Keep the start packet alive and immutable until join. stack_region is
 * the base of an existing private anonymous region, not its top. */
static inline int cerulia_thread_start(void *stack_region, const cerulia_thread_start_t *start) {
    return cerulia_call3(SYS_THREAD_CREATE, (uintptr_t)cerulia_thread_dispatch,
                         (uintptr_t)stack_region, (uintptr_t)start);
}

static inline int cerulia_thread_join(int tid, uint32_t *status) {
    return cerulia_call3(SYS_THREAD_JOIN, (uint32_t)tid, (uintptr_t)status, 0);
}

#endif
