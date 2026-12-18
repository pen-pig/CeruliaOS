// Virtual-memory primitives for the upstream (internal) v8::base::PageAllocator.
// No hosted mmap, POSIX thread operations, or executable-page claims.
#include <src/base/platform/platform.h>

#include "page_allocator.h"
#include "runtime_crt.h"
#include "runtime_pages.h"

namespace v8::base {
namespace {
cerulia::V8PageAllocator allocator;

using Perm = OS::MemoryPermission;
using V8Perm = v8::PageAllocator::Permission;

V8Perm access_for(Perm access) {
    if (access == Perm::kNoAccessWillJitLater) return v8::PageAllocator::kNoAccess;
    return static_cast<V8Perm>(access);
}
}

size_t OS::AllocatePageSize() { return CERULIA_PAGE_SIZE; }
size_t OS::CommitPageSize() { return CERULIA_PAGE_SIZE; }
bool OS::HasLazyCommits() { return false; }
void OS::SetRandomMmapSeed(int64_t seed) { allocator.SetRandomMmapSeed(seed); }
void *OS::GetRandomMmapAddr() { return allocator.GetRandomMmapAddr(); }

void *OS::Allocate(void *hint, size_t size, size_t alignment, Perm access,
                   std::optional<SharedMemoryHandle> handle) {
    const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (handle || caps < 0 || !(caps & RUNTIME_CAP_VM_RELEASE_TAIL)) return nullptr;
    return allocator.AllocatePages(hint, size, alignment, access_for(access));
}

void OS::Free(void *address, size_t size) {
    if (!allocator.FreePages(address, size)) abort();
}

void OS::Release(void *tail, size_t bytes) {
    if (cerulia_pages_release_tail(tail, bytes) != 0) abort();
}

bool OS::SetPermissions(void *address, size_t size, Perm access) {
    return allocator.SetPermissions(address, size, access_for(access));
}

bool OS::RecommitPages(void *address, size_t size, Perm access) {
    return allocator.RecommitPages(address, size, access_for(access));
}

bool OS::DiscardSystemPages(void *, size_t) { return false; }
bool OS::SealPages(void *, size_t) { return false; }
bool OS::DecommitPages(void *address, size_t size) {
    return allocator.DecommitPages(address, size);
}

// V8's RegionAllocator owns the nonoverlap/allocation bookkeeping inside
// each subspace. All children share one kernel reservation, so releasing a
// child must decommit its range, never unmap its parent's allocation.
namespace {
bool Within(const AddressSpaceReservation& r, void* ptr, size_t n) {
    const auto start = reinterpret_cast<uintptr_t>(r.base());
    const auto at = reinterpret_cast<uintptr_t>(ptr);
    return n && !((at | n) & (CERULIA_PAGE_SIZE - 1)) &&
           at >= start && n <= r.size() && at - start <= r.size() - n;
}
}
bool OS::CanReserveAddressSpace() { return allocator.Available(); }
std::optional<AddressSpaceReservation> OS::CreateAddressSpaceReservation(
    void* hint, size_t size, size_t alignment, Perm max, std::optional<SharedMemoryHandle> handle) {
    // The kernel has no per-reservation max-permission field. Only advertise
    // the data-only RW ceiling we can actually implement, not RX or RO caps.
    if (handle || max != Perm::kReadWrite) return std::nullopt;
    auto p = OS::Allocate(hint, size, alignment, Perm::kNoAccess);
    if (!p) return std::nullopt;
    return AddressSpaceReservation(p, size);
}
void OS::FreeAddressSpaceReservation(AddressSpaceReservation r) { OS::Free(r.base(), r.size()); }
std::optional<AddressSpaceReservation> AddressSpaceReservation::CreateSubReservation(
    void* addr, size_t n, Perm max) {
    if (!Within(*this, addr, n) || max != Perm::kReadWrite) return std::nullopt;
    return AddressSpaceReservation(addr, n);
}
bool AddressSpaceReservation::FreeSubReservation(AddressSpaceReservation r) {
    return r.DecommitPages(r.base(), r.size());
}
bool AddressSpaceReservation::Allocate(void* addr, size_t n, Perm perm) {
    if (!Within(*this, addr, n)) return false;
    if (perm == Perm::kNoAccess) return true; // new or already decommitted range
    if (perm != Perm::kReadWrite && perm != Perm::kRead) return false;
    return cerulia_pages_commit(addr, n, perm == Perm::kRead ? RUNTIME_VM_READ_ONLY : 0) == 0;
}
bool AddressSpaceReservation::Free(void* addr, size_t n) { return DecommitPages(addr, n); }
bool AddressSpaceReservation::DecommitPages(void* addr, size_t n) {
    return Within(*this, addr, n) && OS::DecommitPages(addr, n);
}
bool AddressSpaceReservation::SetPermissions(void* addr, size_t n, Perm perm) {
    return Within(*this, addr, n) && OS::SetPermissions(addr, n, perm);
}
bool AddressSpaceReservation::RecommitPages(void* addr, size_t n, Perm perm) {
    return Within(*this, addr, n) && OS::RecommitPages(addr, n, perm);
}
bool AddressSpaceReservation::DiscardSystemPages(void*, size_t) { return false; }
bool AddressSpaceReservation::AllocateShared(void*, size_t, Perm, SharedMemoryHandle, uint64_t) {
    return false;
}
bool AddressSpaceReservation::FreeShared(void*, size_t) { return false; }
void* OS::AllocateShared(void*, size_t, Perm, SharedMemoryHandle, uint64_t) { return nullptr; }
void OS::FreeShared(void*, size_t) { abort(); } // cannot own such a mapping
bool OS::SetMemoryRegionName(const void*, size_t, const char*) { return false; }
}  // namespace v8::base
