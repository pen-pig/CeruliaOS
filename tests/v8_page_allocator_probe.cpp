#include "runtime_crt.h"
#include "runtime_pages.h"
#include "v8_platform/page_allocator.h"

namespace {
using API = v8::PageAllocator;
constexpr unsigned P = CERULIA_PAGE_SIZE, MB = 1024u * 1024u;
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define SAY(msg) cerulia_call3(1, 1, reinterpret_cast<uintptr_t>(msg), sizeof(msg) - 1u)

struct WorkerRun { API *api; unsigned char *backed; };

uint32_t worker(void *arg) {
    auto &ctx = *static_cast<WorkerRun *>(arg);
    // The reservation fits the virtual arena but commit fails in a 128 MiB guest.
    // This tests that workers can roll back the unbacked reservation.
    CHECK(!ctx.api->AllocatePages(nullptr, 96*MB, 8*MB, API::kReadWrite));
    auto *page = static_cast<unsigned char *>(ctx.api->AllocatePages(nullptr, P, P, API::kReadWrite));
    CHECK(page);
    *page = 0x5a;
    CHECK(!ctx.api->FreePages(page, P));  // Backing cannot be removed from a worker.
    ctx.backed = page;
    return 0;
}

__attribute__((noinline)) int exercise(API &pages, char mode) {
    CHECK(pages.AllocatePageSize() == P && pages.CommitPageSize() == P);
    CHECK(!pages.GetRandomMmapAddr());
    pages.SetRandomMmapSeed(12345);
    void *hint = pages.GetRandomMmapAddr();
    pages.SetRandomMmapSeed(12345);
    CHECK(hint && hint == pages.GetRandomMmapAddr());
    CHECK(!pages.AllocatePages(nullptr, P, P, API::kReadExecute));
    CHECK(!pages.AllocatePages(nullptr, P, P, API::kReadWriteExecute));
    CHECK(!pages.AllocatePages(nullptr, P, P, API::kNoAccessWillJitLater));
    CHECK(!pages.CanAllocateSharedPages());

    const size_t span = 96 * MB;
    auto *base = static_cast<unsigned char *>(pages.AllocatePages(nullptr, span, 8*MB, API::kNoAccess));
    CHECK(base && !(reinterpret_cast<uintptr_t>(base) & (8u*MB - 1u)));
    auto *a = reinterpret_cast<volatile uint32_t *>(base + 4*MB - P);
    auto *b = a + P/4;
    auto *tail = base + span - 2*P;
    CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kReadWrite));
    *a = 0x12345678u;
    if (mode == 'h') {
        CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kNoAccess));
        SAY("PAGES hole ready\n");
        return *a;
    }
    if (mode == 'r') {
        CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kRead));
        SAY("PAGES read-only ready\n");
        *a = 1;
        return 125;
    }
    CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), 2*P, API::kReadWrite));
    CHECK(*a == 0x12345678u && *b == 0); // mixed existing/uncommitted, crosses a PDE
    *b = 0x45670000u;
    CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kNoAccess));
    CHECK(!pages.SetPermissions(base, span, API::kReadWrite)); // not enough guest RAM

    int child = cerulia_call3(43, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) {
        CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kReadWrite));
        CHECK(*a == 0x12345678u && *b == 0x45670000u);
        *a = 321;
        return 0;
    }
    uint32_t status = 255;
    CHECK(cerulia_call3(44, static_cast<uint32_t>(child), reinterpret_cast<uintptr_t>(&status), 0)
          == child && status == 0);
    CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kReadWrite));
    CHECK(*a == 0x12345678u && *b == 0x45670000u);
    CHECK(pages.SetPermissions(const_cast<uint32_t *>(a), P, API::kNoAccess));
    CHECK(pages.DecommitPages(const_cast<uint32_t *>(a), P)); // discard previously hidden backing
    CHECK(pages.RecommitPages(const_cast<uint32_t *>(a), P, API::kReadWrite));
    CHECK(*a == 0 && *b == 0x45670000u);

    CHECK(pages.SetPermissions(tail, 2*P, API::kReadWrite));
    tail[0] = 8; tail[P] = 9;
    CHECK(!pages.FreePages(base, span-P));
    CHECK(!pages.ReleasePages(base, span-P, span-2*P));
    CHECK(pages.ReleasePages(base, span, span-2*P));
    auto *fresh = pages.AllocatePages(tail, 2*P, P, API::kReadWrite);
    CHECK(fresh == tail && tail[0] == 0 && tail[P] == 0);
    auto *other = pages.AllocatePages(tail, P, P, API::kNoAccess);
    CHECK(other && other != tail);
    CHECK(pages.FreePages(other, P) && pages.FreePages(fresh, 2*P));
    CHECK(pages.FreePages(base, span-2*P));

    int stack_size = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    CHECK(stack_size > 0);
    int stack = cerulia_call3(SYS_VM_ALLOC, static_cast<uint32_t>(stack_size), 0, 0);
    CHECK(stack > 0);
    WorkerRun ctx{&pages, nullptr};
    const cerulia_thread_start_t start{worker, &ctx};
    int tid = cerulia_cxx_thread_start(reinterpret_cast<void *>(static_cast<uintptr_t>(stack)), &start);
    CHECK(tid > 0 && cerulia_thread_join(tid, &status) == tid && status == 0);
    CHECK(ctx.backed && *ctx.backed == 0x5a && pages.FreePages(ctx.backed, P));
    CHECK(cerulia_pages_release(reinterpret_cast<void *>(static_cast<uintptr_t>(stack))) == 0);
    fresh = pages.AllocatePages(base, span, 8*MB, API::kNoAccess);
    CHECK(fresh == base && pages.FreePages(fresh, span)); // failed worker commit leaked no VA
    SAY("V8 PageAllocator adapter PASS\n");
    return 0;
}
}  // namespace

extern "C" int main(int argc, char **argv, char **) {
    if (!cerulia::V8PageAllocator::Available()) {
        SAY("PAGES unavailable\n");
        return 77;
    }
    cerulia::V8PageAllocator pages;
    return exercise(pages, argc > 1 ? argv[1][0] : 0);
}
