#include "runtime_crt.h"
#include "runtime_pages.h"
#include "runtime_sync.h"

#define MIB (1024u * 1024u)
#define P CERULIA_PAGE_SIZE
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

static uint32_t ptr(const void *p) { return (uint32_t)(uintptr_t)p; }

static void print(const char *s, uint32_t n) {
    cerulia_call3(1, 1, ptr(s), n);
}
#define PRINT(s) print(s, sizeof(s) - 1u)

static uint32_t progress;
static uint32_t *worker_page;

static uint32_t worker(void *unused) {
    (void)unused;
    uint32_t *area = cerulia_pages_reserve(P, P, 0);
    if (area && cerulia_pages_commit(area, P, 0) == 0) {
        *area = 0x7612u;
        worker_page = area;
    }
    __atomic_store_n(&progress, 1, __ATOMIC_RELEASE);
    cerulia_wake32(&progress, 1u);
    while (__atomic_load_n(&progress, __ATOMIC_ACQUIRE) == 1u)
        if (cerulia_wait32(&progress, 1, 2000) == CERULIA_TIMED_OUT) return 1;
    return 0;
}

int main(int argc, char **argv, char **env) {
    (void)env;
    int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_VM_RESERVATION)) {
        PRINT("PAGES unavailable\n");
        return 77;
    }
    unsigned char *base = cerulia_pages_reserve(96u * MIB, 8u * MIB, 0);
    CHECK(base && !(ptr(base) & (8u * MIB - 1u)));
    if (argc > 1 && argv[1][0] == 'h') {
        PRINT("PAGES hole ready\n");
        return *(volatile int *)base;
    }
    if (argc > 1 && argv[1][0] == 'r') {
        CHECK(cerulia_pages_commit(base, P, RUNTIME_VM_READ_ONLY) == 0);
        PRINT("PAGES read-only ready\n");
        *(volatile int *)base = 1;
        return 125;
    }
    CHECK(!cerulia_pages_reserve(P, 3u * P, 0));
    CHECK(!cerulia_pages_reserve(P, P, base));
    CHECK(!cerulia_pages_reserve(P, P, base + 1));
    CHECK(cerulia_pages_commit(base, 96u * MIB, 0) == -1); /* 128 MiB VM, less usable RAM */
    int legacy = cerulia_call3(SYS_VM_ALLOC, P, 0, 0);
    CHECK(legacy > 0 && ((uint32_t)legacy < ptr(base) || (uint32_t)legacy >= ptr(base) + 96u * MIB));
    CHECK(cerulia_pages_commit((void *)(uintptr_t)(uint32_t)legacy, P, 0) == -1);
    CHECK(cerulia_pages_release_tail((void *)(uintptr_t)(uint32_t)legacy, P) == -1);
    CHECK(cerulia_pages_release((void *)(uintptr_t)(uint32_t)legacy) == 0);

    uint32_t *p = (uint32_t *)(base + 4u * MIB - P); /* span two page tables */
    uint32_t *q = (uint32_t *)(base + 80u * MIB);
    CHECK(cerulia_pages_commit((unsigned char *)base + 96u * MIB - P, 2u * P, 0) == -1);
    CHECK(cerulia_pages_commit(p, 2u * P, 0) == 0);
    CHECK(cerulia_pages_commit(q, P, RUNTIME_VM_READ_ONLY) == 0 && *q == 0);
    CHECK(cerulia_pages_protect(q, 2u * P, 0) == -1);
    CHECK(cerulia_pages_commit(p, P, 0) == -1);
    CHECK(cerulia_pages_protect(q, P, 0) == 0);
    CHECK(*p == 0 && p[P / 4] == 0);
    *p = 0x1234u;
    p[P / 4] = 0x5678u;
    *q = 0x9abcu;
    CHECK(cerulia_pages_decommit(p, P) == 0 && cerulia_pages_decommit(p, P) == 0);
    CHECK(p[P / 4] == 0x5678u && *q == 0x9abcu);
    CHECK(cerulia_pages_commit(p, P, 0) == 0 && *p == 0);
    CHECK(cerulia_wait32(p, 1, 0) == 1);
    *p = 0x8765u;

    int child = cerulia_call3(43, 0, 0, 0);
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(*p == 0x8765u && *q == 0x9abcu && p[P / 4] == 0x5678u);
        CHECK(!cerulia_pages_reserve(P, P, base + 16u * MIB));
        CHECK(cerulia_pages_decommit(q, P) == 0);
        *p = 0x3333u;
        return 0;
    }
    uint32_t status = 255u;
    CHECK(cerulia_call3(44, (uint32_t)child, ptr(&status), 0) == child && status == 0);
    CHECK(*p == 0x8765u && *q == 0x9abcu);

    int stack = cerulia_call3(SYS_VM_ALLOC, (uint32_t)cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0), 0, 0);
    CHECK(stack > 0);
    const cerulia_thread_start_t start = {worker, 0};
    int tid = cerulia_cxx_thread_start((void *)(uintptr_t)(uint32_t)stack, &start);
    CHECK(tid > 0);
    while (!__atomic_load_n(&progress, __ATOMIC_ACQUIRE))
        CHECK(cerulia_wait32(&progress, 0, 2000) != CERULIA_TIMED_OUT);
    CHECK(worker_page && *worker_page == 0x7612u);
    CHECK(cerulia_pages_decommit(q, P) == -1 && cerulia_pages_protect(q, P, RUNTIME_VM_READ_ONLY) == -1);
    __atomic_store_n(&progress, 2, __ATOMIC_RELEASE);
    cerulia_wake32(&progress, 1u);
    CHECK(cerulia_thread_join(tid, &status) == tid && status == 0);
    CHECK(cerulia_pages_release(worker_page) == 0);
    CHECK(cerulia_pages_release((void *)(uintptr_t)(uint32_t)stack) == 0);
    CHECK(cerulia_pages_release(base) == 0);
    CHECK(cerulia_pages_reserve(96u * MIB, 8u * MIB, base) == base);
    if (caps & RUNTIME_CAP_VM_RELEASE_TAIL) {
        unsigned char *tail = (unsigned char *)base + 96u * MIB - P;
        CHECK(cerulia_pages_commit(tail, P, 0) == 0);
        *tail = 11;
        CHECK(cerulia_pages_release_tail(base, P) == -1 && *tail == 11);
        CHECK(cerulia_pages_release_tail(tail, P) == 0);
        CHECK(cerulia_pages_reserve(P, P, tail) == tail);
        CHECK(cerulia_pages_commit(tail, P, 0) == 0 && *tail == 0);
        CHECK(cerulia_pages_release_tail(tail, P) == 0);
        CHECK(cerulia_pages_release_tail(base, 96u * MIB - P) == 0);
    } else {
        CHECK(cerulia_pages_release(base) == 0);
    }
    PRINT("PAGES reservation PASS\n");
    return 0;
}
