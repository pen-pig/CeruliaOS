// Anonymous mappings for PartitionAlloc and the JITless V8 platform.
// Use only Cerulia's page arena. In particular, MAP_FIXED must
// never replace an image, a thread stack, or another kind of mapping.
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include "runtime_pages.h"
#include "native_assets.h"

static uint32_t page_span(size_t length) {
    if (!length || length > RUNTIME_VM_END - RUNTIME_VM_BASE) return 0;
    return (length + CERULIA_PAGE_SIZE - 1) & ~(CERULIA_PAGE_SIZE - 1);
}

static int access_flags(int prot) {
    if (prot == PROT_NONE) return RUNTIME_VM_NO_ACCESS;
    if (prot == PROT_READ) return RUNTIME_VM_READ_ONLY;
    if (prot == PROT_WRITE || prot == (PROT_READ | PROT_WRITE)) return 0;
    errno = (prot & PROT_EXEC) ? EACCES : EINVAL;
    return -1;
}

static int edit(void *addr, uint32_t bytes, uint32_t op) {
    if (!bytes || ((uintptr_t)addr & (CERULIA_PAGE_SIZE - 1))) { errno = EINVAL; return -1; }
    int rc = cerulia_call3(SYS_VM_EDIT, (uintptr_t)addr, bytes, op);
    if (rc) errno = rc == -2 ? EBUSY : ENOMEM;
    return rc ? -1 : 0;
}

void *mmap(void *hint, size_t length, int prot, int flags, int fd, off_t offset) {
    uint32_t bytes = page_span(length);
    int access = access_flags(prot);
    if (access < 0) return MAP_FAILED;
    if (!(flags & MAP_ANONYMOUS)) return asset_map(fd, offset, length, prot, flags);
    if ((flags & MAP_TYPE) == MAP_SHARED) {
        if (!bytes || offset || fd != -1) { errno = EINVAL; return MAP_FAILED; }
        if (prot == PROT_NONE || (flags & ~(MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE))) {
            errno = ENOTSUP;
            return MAP_FAILED;
        }
        int base = cerulia_call3(SYS_VM_ALLOC, bytes, RUNTIME_VM_SHARED | access, 0);
        if (base < 0) { errno = ENOMEM; return MAP_FAILED; }
        return (void *)(uintptr_t)base;
    }
    if (!bytes || offset || fd != -1 ||
        (flags & MAP_TYPE) != MAP_PRIVATE ||
        (flags & ~(MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE | MAP_STACK))) {
        errno = !bytes ? EINVAL : ENOTSUP;
        return MAP_FAILED;
    }
    if (flags & MAP_FIXED) {
        // PartitionAlloc resets part of an existing reservation this way.
        if (prot != PROT_NONE) { errno = ENOTSUP; return MAP_FAILED; }
        return edit(hint, bytes, RUNTIME_VM_RESET) ? MAP_FAILED : hint;
    }
    void *p = hint ? cerulia_pages_reserve(bytes, CERULIA_PAGE_SIZE, hint) : NULL;
    if (!p) p = cerulia_pages_reserve(bytes, CERULIA_PAGE_SIZE, NULL);
    if (!p) { errno = ENOMEM; return MAP_FAILED; }
    if (prot != PROT_NONE && cerulia_pages_commit(p, bytes, access)) {
        // A failed commit rolls back all backing; even a worker can trim it.
        cerulia_pages_trim(p, bytes, 0);
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return p;
}

int munmap(void *addr, size_t length) {
    uint32_t bytes = page_span(length);
    int rc = asset_unmap(addr, bytes);
    return rc == 1 ? edit(addr, bytes, RUNTIME_VM_UNMAP) : rc;
}
int mprotect(void *addr, size_t length, int prot) {
    int op = access_flags(prot);
    if (op < 0) return -1;
    uint32_t bytes = page_span(length);
    // V8 seals page-aligned static data before starting its worker pool.
    // The kernel verifies ELF segment membership and only drops write access.
    if (op == RUNTIME_VM_READ_ONLY && (uintptr_t)addr < RUNTIME_VM_BASE &&
        bytes && !((uintptr_t)addr & (CERULIA_PAGE_SIZE - 1))) {
        if (!cerulia_call3(SYS_VM_PROTECT_RANGE, (uintptr_t)addr, bytes, op)) return 0;
        errno = EACCES;
        return -1;
    }
    return edit(addr, bytes, op);
}
int madvise(void *addr, size_t length, int advice) {
    if (advice != MADV_DONTNEED && advice != MADV_FREE) { errno = ENOTSUP; return -1; }
    return edit(addr, page_span(length), RUNTIME_VM_DISCARD);
}

int getpagesize(void) { return CERULIA_PAGE_SIZE; }
pid_t getpid(void) { return cerulia_call3(45, 0, 0, 0); }
void _exit(int code) { _Exit(code); }
int getrlimit(int resource, struct rlimit *out) {
    if (resource != RLIMIT_STACK) { errno = EINVAL; return -1; }
    runtime_stack_bounds_t bounds;
    if (cerulia_call3(SYS_STACK_BOUNDS, (uintptr_t)&bounds, 0, 0)) {
        errno = EIO;
        return -1;
    }
    out->rlim_cur = out->rlim_max = bounds.high - bounds.low;
    return 0;
}
long sysconf(int name) {
    switch (name) {
    case _SC_NPROCESSORS_CONF:
    case _SC_NPROCESSORS_ONLN: return 1; // guest scheduler is uniprocessor
    case _SC_PAGESIZE: return CERULIA_PAGE_SIZE;
    case _SC_THREAD_STACK_MIN: return RUNTIME_THREAD_MIN_STACK;
    case _SC_PHYS_PAGES:
    case _SC_AVPHYS_PAGES: {
        runtime_memory_info_t m;
        if (cerulia_call3(SYS_MEMORY_INFO, (uintptr_t)&m, 0, 0)) { errno = EIO; return -1; }
        return name == _SC_PHYS_PAGES ? m.total_pages : m.free_pages;
    }
    default: errno = EINVAL; return -1;
    }
}
