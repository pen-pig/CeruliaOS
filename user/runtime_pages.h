#ifndef CERULIA_RUNTIME_PAGES_H
#define CERULIA_RUNTIME_PAGES_H

#include "runtime_threads.h"

#define CERULIA_PAGE_SIZE 4096u

/* Anonymous reservation API for a native page allocator. There are no
 * execute flags, file mappings or host mmap dependencies. NULL exact
 * requests any suitable address; a non-NULL exact address is not a hint. */
static inline void *cerulia_pages_reserve(uint32_t bytes, uint32_t align, void *exact) {
    int base = cerulia_call3(SYS_VM_RESERVE, bytes, align, (uint32_t)(uintptr_t)exact);
    return base < 0 ? 0 : (void *)(uintptr_t)(uint32_t)base;
}

static inline int cerulia_pages_commit(void *base, uint32_t bytes, uint32_t flags) {
    return cerulia_call3(SYS_VM_COMMIT, (uint32_t)(uintptr_t)base, bytes, flags);
}

static inline int cerulia_pages_protect(void *base, uint32_t bytes, uint32_t flags) {
    return cerulia_call3(SYS_VM_PROTECT_RANGE, (uint32_t)(uintptr_t)base, bytes, flags);
}

static inline int cerulia_pages_decommit(void *base, uint32_t bytes) {
    return cerulia_call3(SYS_VM_DECOMMIT, (uint32_t)(uintptr_t)base, bytes, 0);
}

static inline int cerulia_pages_release(void *base) {
    return cerulia_call3(SYS_VM_RELEASE, (uint32_t)(uintptr_t)base, 0, 0);
}

static inline int cerulia_pages_set_access(void *base, uint32_t bytes, uint32_t flags) {
    return cerulia_call3(SYS_VM_SET_ACCESS, (uint32_t)(uintptr_t)base, bytes, flags);
}

static inline int cerulia_pages_trim(void *base, uint32_t old_bytes, uint32_t new_bytes) {
    return cerulia_call3(SYS_VM_TRIM, (uint32_t)(uintptr_t)base, old_bytes, new_bytes);
}

static inline int cerulia_pages_release_tail(void *tail, uint32_t bytes) {
    return cerulia_call3(SYS_VM_RELEASE_TAIL, (uint32_t)(uintptr_t)tail, bytes, 0);
}

#endif
