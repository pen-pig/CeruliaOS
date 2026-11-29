#include "page_allocator.h"
#include "runtime_pages.h"

namespace cerulia {
namespace {
constexpr size_t page_size = CERULIA_PAGE_SIZE;
static_assert(sizeof(size_t) == sizeof(uint32_t), "Cerulia v8 allocation is i686 only");

bool native_access(v8::PageAllocator::Permission access, uint32_t &flags) {
    switch (access) {
    case v8::PageAllocator::kReadWrite: flags = 0; return true;
    case v8::PageAllocator::kRead: flags = RUNTIME_VM_READ_ONLY; return true;
    case v8::PageAllocator::kNoAccess: flags = RUNTIME_VM_NO_ACCESS; return true;
    default: return false;  // Writable/executable permissions are not implemented.
    }
}
}  // namespace

bool V8PageAllocator::Available() {
    int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    return caps >= 0 && (static_cast<uint32_t>(caps) & RUNTIME_CAP_VM_PAGE_ALLOCATOR) != 0;
}

size_t V8PageAllocator::AllocatePageSize() { return page_size; }
size_t V8PageAllocator::CommitPageSize() { return page_size; }

void V8PageAllocator::SetRandomMmapSeed(int64_t seed) {
    uint64_t bits = static_cast<uint64_t>(seed);
    uint32_t state = static_cast<uint32_t>(bits ^ (bits >> 32));
    __atomic_store_n(&hint_state_, state ? state : 1u, __ATOMIC_RELAXED);
}

void *V8PageAllocator::GetRandomMmapAddr() {
    uint32_t last = __atomic_load_n(&hint_state_, __ATOMIC_RELAXED);
    uint32_t next;
    do {
        if (!last) return nullptr;  // There is no kernel ASLR source here.
        next = last ^ (last << 13);
        next ^= next >> 17;
        next ^= next << 5;
    } while (!__atomic_compare_exchange_n(&hint_state_, &last, next, false,
                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    auto index = next % ((RUNTIME_VM_END - RUNTIME_VM_BASE) / page_size);
    return reinterpret_cast<void *>(RUNTIME_VM_BASE + index * page_size);
}

void *V8PageAllocator::AllocatePages(void *hint, size_t size, size_t align, Permission access) {
    uint32_t flags;
    if (!Available() || !native_access(access, flags)) return nullptr;
    void *base = hint ? cerulia_pages_reserve(size, align, hint) : nullptr;
    if (!base) base = cerulia_pages_reserve(size, align, nullptr);  // advisory hint
    if (!base || flags == RUNTIME_VM_NO_ACCESS) return base;
    if (cerulia_pages_commit(base, size, flags) == 0) return base;
    // A failed commit leaves no backed pages. Even a worker can roll back.
    if (cerulia_pages_trim(base, size, 0) != 0) abort();
    return nullptr;
}

bool V8PageAllocator::FreePages(void *address, size_t size) {
    return cerulia_pages_trim(address, size, 0) == 0;
}

bool V8PageAllocator::ReleasePages(void *address, size_t size, size_t remaining) {
    return remaining && cerulia_pages_trim(address, size, remaining) == 0;
}

bool V8PageAllocator::SetPermissions(void *address, size_t size, Permission access) {
    uint32_t flags;
    return native_access(access, flags) && cerulia_pages_set_access(address, size, flags) == 0;
}

bool V8PageAllocator::RecommitPages(void *address, size_t size, Permission access) {
    return access != kNoAccess && SetPermissions(address, size, access);
}

bool V8PageAllocator::DecommitPages(void *address, size_t size) {
    return cerulia_pages_decommit(address, size) == 0;
}

}  // namespace cerulia
