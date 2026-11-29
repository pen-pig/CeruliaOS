/* Freestanding regression: no host headers beyond compiler-provided types.
 * This fixture must exercise real compiler-generated C++ ABI calls. */
#include "runtime_crt.h"
#include "runtime_sync.h"

static unsigned stage;
static uint32_t entered, unlock_ctor, calls;
static uint32_t cleaned[3];
static bool good;

static void say(const char *text, size_t n) {
    cerulia_call3(1, 1, (uintptr_t)text, n);
}

template <size_t N> static void say(const char (&text)[N]) { say(text, N - 1); }

#define QUOTE_INNER(x) #x
#define QUOTE(x) QUOTE_INNER(x)
#define fail() do { say("NATIVE CXX FAIL at line " QUOTE(__LINE__) "\n"); _Exit(1); } while (0)

static void preinit() {
    if (stage != 0) fail();
    stage = 1;
}
using Hook = void (*)();
[[gnu::used, gnu::section(".preinit_array")]] static Hook preinit_slot = preinit;

__attribute__((constructor(120))) static void early() {
    if (stage != 1) fail();
    stage = 2;
}

struct Global {
    Global() {
        if (stage != 2) fail();
        stage = 3;
    }
    ~Global() {
        if (!good || stage != 6) fail();
        stage = 7;
    }
};
[[gnu::used]] static Global global;

__attribute__((destructor(120))) static void late() {
    if (stage != 7) fail();
    say("NATIVE CXX PASS\n");
}

struct Local {
    unsigned value;
    Local() : value(0) {
        if (__atomic_add_fetch(&calls, 1, __ATOMIC_ACQ_REL) != 1) abort();
        cerulia_wake32(&calls, UINT32_MAX);
        while (!__atomic_load_n(&unlock_ctor, __ATOMIC_ACQUIRE)) {
            int rc = cerulia_wait32(&unlock_ctor, 0, 4000);
            if (rc < 0 || rc == CERULIA_TIMED_OUT) abort();
        }
        value = 137;
    }
    ~Local() {
        if (stage != 5 || value != 137) fail();
        stage = 6;
    }
};

[[gnu::noinline]] static unsigned shared_value() {
    static Local value;
    return value.value;
}

struct Tls {
    unsigned slot;
    ~Tls() {
        if (slot >= 3) abort();
        __atomic_add_fetch(&cleaned[slot], 1, __ATOMIC_RELEASE);
        if (slot == 0) {
            if (stage != 3) fail();
            stage = 4;
        }
    }
};
static thread_local Tls tls{0};

struct Job { unsigned slot; uintptr_t mapping; };

static uint32_t worker(void *arg) {
    auto &job = *static_cast<Job *>(arg);
    if (tls.slot != 0) return 2;
    tls.slot = job.slot;
    __atomic_add_fetch(&entered, 1, __ATOMIC_RELEASE);
    cerulia_wake32(&entered, UINT32_MAX);
    if (shared_value() != 137) return 3;

    int vm = cerulia_call3(SYS_VM_ALLOC, 4096, 0, 0);
    if (vm <= 0) return 4;
    job.mapping = (uintptr_t)vm;
    auto *page = reinterpret_cast<uint32_t *>(job.mapping);
    if (*page) return 5;
    *page = 1234 + job.slot;

    // Force arena growth in both workers, not just access to the initial slab.
    constexpr size_t size = 768 * 1024;
    auto *memory = static_cast<unsigned char *>(aligned_alloc(4096, size));
    if (!memory || ((uintptr_t)memory & 4095u)) return 6;
    memory[0] = (unsigned char)job.slot;
    memory[size - 1] = 47;
    auto *grown = static_cast<unsigned char *>(realloc(memory, size * 2));
    if (!grown || grown[0] != job.slot || grown[size - 1] != 47) return 7;
    free(grown);
    return 0;
}

static void registered() {
    if (stage != 4) fail();
    stage = 5;
}

extern "C" int __cxa_guard_acquire(long long *);
extern "C" void __cxa_guard_abort(long long *);
extern "C" void __cxa_guard_release(long long *);

extern "C" int main(int argc, char **argv, char **envp) {
    if (argc != 2 || !argv || argv[2] || !argv[1] || argv[1][0] != 'q' ||
        argv[1][1] != 0 || !envp || envp != environ || envp[0] || stage != 3 ||
        tls.slot != 0) fail();
    // Exercise a retry after abandoning initialization, without exceptions.
    alignas(8) static long long guard;
    if (__cxa_guard_acquire(&guard) != 1 || (guard & 255u)) fail();
    __cxa_guard_abort(&guard);
    if (__cxa_guard_acquire(&guard) != 1) fail();
    __cxa_guard_release(&guard);
    if (__cxa_guard_acquire(&guard) || (guard & 255u) != 1) fail();

    int stack_bytes = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    Job jobs[2] = {{1, 0}, {2, 0}};
    int stacks[2], tids[2];
    for (unsigned i = 0; i < 2; ++i) {
        stacks[i] = cerulia_call3(SYS_VM_ALLOC, (uint32_t)stack_bytes, 0, 0);
        if (stacks[i] <= 0) fail();
    }
    cerulia_thread_start_t call[2] = {{worker, &jobs[0]}, {worker, &jobs[1]}};
    for (unsigned i = 0; i < 2; ++i) {
        tids[i] = cerulia_cxx_thread_start((void *)(uintptr_t)stacks[i], &call[i]);
        if (tids[i] <= 0) fail();
    }
    for (;;) {
        uint32_t n = __atomic_load_n(&entered, __ATOMIC_ACQUIRE);
        if (n == 2) break;
        int rc = cerulia_wait32(&entered, n, 4000);
        if (rc < 0 || rc == CERULIA_TIMED_OUT) fail();
    }
    while (!__atomic_load_n(&calls, __ATOMIC_ACQUIRE)) {
        int rc = cerulia_wait32(&calls, 0, 4000);
        if (rc < 0 || rc == CERULIA_TIMED_OUT) fail();
    }
    __atomic_store_n(&unlock_ctor, 1, __ATOMIC_RELEASE);
    if (cerulia_wake32(&unlock_ctor, UINT32_MAX) < 0) fail();
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t rc = UINT32_MAX;
        if (cerulia_thread_join(tids[i], &rc) != tids[i]) fail();
        if (rc == 4) say("NATIVE CXX WORKER VM UNAVAILABLE\n");
        if (rc || __atomic_load_n(&cleaned[i + 1], __ATOMIC_ACQUIRE) != 1 ||
            *(uint32_t *)jobs[i].mapping != 1235 + i) fail();
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (cerulia_call3(SYS_VM_RELEASE, (uintptr_t)stacks[i], 0, 0) ||
            cerulia_call3(SYS_VM_RELEASE, jobs[i].mapping, 0, 0)) fail();
    }

    struct alignas(256) Aligned { uint32_t value; };
    auto *items = new Aligned[12]{};
    __asm__ volatile("" : : "r"(items) : "memory"); // keep allocation in the ELF
    if (((uintptr_t)items & 255u) || items[11].value) fail();
    delete[] items;

    volatile size_t huge = SIZE_MAX;
    if (malloc(huge) || calloc(huge, 2) || aligned_alloc(256, 7)) fail();
    auto *zero = static_cast<unsigned char *>(calloc(421, 13));
    if (!zero || ((uintptr_t)zero & 15u) || zero[5472]) fail();
    zero[0] = 211;
    if (realloc(zero, huge) || zero[0] != 211) fail();
    free(zero);
    if (atexit(registered) || __atomic_load_n(&calls, __ATOMIC_ACQUIRE) != 1 ||
        jobs[0].mapping == jobs[1].mapping) fail();
    good = true;
    return 0;
}
