#include "src/base/page-allocator.h"
#include "runtime_crt.h"
#include "runtime_pages.h"

namespace {
using API = v8::PageAllocator;
constexpr size_t P = CERULIA_PAGE_SIZE;
#define CHECK(test) do { if (!(test)) return __LINE__; } while (false)
#define SAY(s) cerulia_call3(1, 1, reinterpret_cast<uintptr_t>(s), sizeof(s) - 1u)

uint32_t try_tail_release(void *base) {
    // The worker may release the empty suffix, not the committed head page.
    auto *p = static_cast<unsigned char *>(base);
    CHECK(cerulia_pages_release_tail(p, 2 * P) == -1);
    CHECK(cerulia_pages_release_tail(p + P, P) == 0);
    return 0;
}

__attribute__((noinline)) int run(API &pages, char mode) {
    const size_t span = 8 * 1024 * 1024;
    CHECK(pages.AllocatePageSize() == P && pages.CommitPageSize() == P);
    CHECK(!pages.AllocatePages(nullptr, P, P, API::kReadExecute));
    CHECK(!pages.CanAllocateSharedPages());
    auto *base = static_cast<unsigned char *>(pages.AllocatePages(nullptr, span, span, API::kNoAccess));
    CHECK(base && !(reinterpret_cast<uintptr_t>(base) & (span - 1)));
    auto *tail = base + span - 2 * P;
    CHECK(cerulia_pages_release_tail(base, P) == -1);
    CHECK(cerulia_pages_release_tail(tail + 1, 2 * P) == -1);
    CHECK(cerulia_pages_release_tail(tail, 3 * P) == -1);
    CHECK(cerulia_pages_release_tail(tail, 0xFFFFF000u) == -1);
    CHECK(pages.SetPermissions(tail, 2 * P, API::kReadWrite));
    CHECK(tail[0] == 0 && tail[P] == 0);
    tail[0] = 23; tail[P] = 91;
    if (mode == 'r') {
        CHECK(pages.SetPermissions(tail, P, API::kRead));
        SAY("PAGES read-only ready\n");
        *static_cast<volatile unsigned char *>(tail) = 7;
        return 125;
    }
    if (mode == 'h') {
        CHECK(pages.ReleasePages(base, span, span - P));
        SAY("PAGES hole ready\n");
        return *static_cast<volatile unsigned char *>(tail + P);
    }
    CHECK(pages.ReleasePages(base, span, span - P));
    CHECK(tail[0] == 23);
    auto *reused = pages.AllocatePages(tail + P, P, P, API::kReadWrite);
    CHECK(reused == tail + P && tail[P] == 0);
    CHECK(pages.FreePages(reused, P));
    CHECK(pages.DecommitPages(tail, P));
    CHECK(pages.RecommitPages(tail, P, API::kReadWrite) && tail[0] == 0);
    CHECK(pages.FreePages(base, span - P));

    auto *pair = static_cast<unsigned char *>(pages.AllocatePages(nullptr, 2 * P, P, API::kNoAccess));
    CHECK(pair && pages.SetPermissions(pair, P, API::kReadWrite));
    *pair = 14;
    int stack_bytes = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    CHECK(stack_bytes > 0);
    int stack = cerulia_call3(SYS_VM_ALLOC, static_cast<uint32_t>(stack_bytes), 0, 0);
    CHECK(stack > 0);
    const cerulia_thread_start_t task{try_tail_release, pair};
    auto *stack_base = reinterpret_cast<void *>(static_cast<uintptr_t>(stack));
    int tid = cerulia_cxx_thread_start(stack_base, &task);
    uint32_t code = 255;
    CHECK(tid > 0 && cerulia_thread_join(tid, &code) == tid && code == 0);
    CHECK(*pair == 14 && pages.FreePages(pair, P));
    CHECK(cerulia_pages_release(stack_base) == 0);
    SAY("V8 libbase PageAllocator PASS\n");
    return 0;
}
}  // namespace

extern "C" int main(int argc, char **argv, char **) {
    const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_VM_RELEASE_TAIL)) {
        SAY("PAGES unavailable\n");
        return 77;
    }
    v8::base::PageAllocator pages;
    return run(pages, argc > 1 ? argv[1][0] : 0);
}
