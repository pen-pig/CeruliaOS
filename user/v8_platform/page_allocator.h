#ifndef CERULIA_V8_PAGE_ALLOCATOR_H
#define CERULIA_V8_PAGE_ALLOCATOR_H

#include <v8-platform.h>

namespace cerulia {

/* Data-pages backend for the actual pinned V8 embedding API. Not a full
 * v8::Platform. It rejects executable mappings, shared allocations and
 * growth; it cannot enforce NX on the current Cerulia kernel. */
class V8PageAllocator final : public v8::PageAllocator {
 public:
    static bool Available();
    using v8::PageAllocator::AllocatePages;
    size_t AllocatePageSize() override;
    size_t CommitPageSize() override;
    void SetRandomMmapSeed(int64_t seed) override;
    void *GetRandomMmapAddr() override;
    void *AllocatePages(void *hint, size_t size, size_t alignment, Permission access) override;
    bool FreePages(void *address, size_t size) override;
    bool ReleasePages(void *address, size_t size, size_t remaining) override;
    bool SetPermissions(void *address, size_t size, Permission access) override;
    bool RecommitPages(void *address, size_t size, Permission access) override;
    bool DecommitPages(void *address, size_t size) override;
    bool DiscardSystemPages(void *, size_t) override { return false; }
 private:
    uint32_t hint_state_ = 0;  // deterministic test hints only, not ASLR
};

}  // namespace cerulia
#endif
