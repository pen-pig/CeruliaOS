/* Native static C/C++ startup and the used subset of the Itanium C++ ABI.
 * No host CRT, dynamic loader, exception unwinder, or POSIX dependency. */
#include "runtime_crt.h"
#include "runtime_sync.h"

typedef void (*hook_t)(void);
extern hook_t __preinit_array_start[], __preinit_array_end[];
extern hook_t __init_array_start[], __init_array_end[];
extern hook_t __fini_array_start[], __fini_array_end[];
static char *empty_env[1];
char **environ = empty_env;

/* Static executables have exactly one DSO, but honor the handle argument
 * so explicitly finalizing a handle can't drain unrelated registrations. */
void *__dso_handle __attribute__((visibility("hidden"))) = &__dso_handle;

typedef struct cleanup {
    struct cleanup *next;
    void (*object)(void *);
    void (*plain)(void);
    void *arg;
    void *dso;
} cleanup_t;
static cleanup_t *process_cleanups;
static cerulia_mutex_t cleanup_lock = CERULIA_MUTEX_INIT;
static __thread cleanup_t *thread_cleanups;

static void run_cleanup(cleanup_t *entry) {
    void (*object)(void *) = entry->object;
    void (*plain)(void) = entry->plain;
    void *arg = entry->arg;
    free(entry);
    if (plain) plain();
    else object(arg);
}

static int register_cleanup(void (*object)(void *), void (*plain)(void),
                            void *arg, void *dso) {
    if (!object && !plain) return -1;
    cleanup_t *entry = malloc(sizeof(*entry));
    if (!entry) return -1;
    if (cerulia_mutex_lock(&cleanup_lock) != 0) abort();
    *entry = (cleanup_t){process_cleanups, object, plain, arg, dso};
    process_cleanups = entry;
    if (cerulia_mutex_unlock(&cleanup_lock) != 0) abort();
    return 0;
}

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso) {
    return register_cleanup(fn, 0, arg, dso);
}

int atexit(void (*fn)(void)) {
    return register_cleanup(0, fn, 0, &__dso_handle);
}

void __cxa_finalize(void *dso) {
    for (;;) {
        if (cerulia_mutex_lock(&cleanup_lock) != 0) abort();
        cleanup_t **link = &process_cleanups;
        while (*link && dso && (*link)->dso != dso) link = &(*link)->next;
        cleanup_t *entry = *link;
        if (entry) *link = entry->next;
        if (cerulia_mutex_unlock(&cleanup_lock) != 0) abort();
        if (!entry) break;
        /* Removing the entry first permits recursive finalize and new
         * registrations from destructors without calling any entry twice. */
        run_cleanup(entry);
    }
}

int __cxa_thread_atexit(void (*fn)(void *), void *arg, void *dso) {
    if (!fn) return -1;
    cleanup_t *entry = malloc(sizeof(*entry));
    if (!entry) return -1;
    *entry = (cleanup_t){thread_cleanups, fn, 0, arg, dso};
    thread_cleanups = entry;
    return 0;
}

/* Clang/GCC and runtimes on ELF may reference either spelling. */
int __cxa_thread_atexit_impl(void (*fn)(void *), void *arg, void *dso) {
    return __cxa_thread_atexit(fn, arg, dso);
}

static void finish_thread(void) {
    while (thread_cleanups) {
        cleanup_t *entry = thread_cleanups;
        thread_cleanups = entry->next;
        run_cleanup(entry);
    }
}

static __attribute__((noreturn)) void cxx_dispatch(void *arg) {
    const cerulia_thread_start_t *start = arg;
    cerulia_cxx_thread_exit(start->run(start->arg));
}

int cerulia_cxx_thread_start(void *stack, const cerulia_thread_start_t *start) {
    return cerulia_call3(SYS_THREAD_CREATE, (uintptr_t)cxx_dispatch,
                         (uintptr_t)stack, (uintptr_t)start);
}

void cerulia_cxx_thread_exit(uint32_t code) {
    finish_thread();
    cerulia_thread_exit(code);
}

/* First byte stays zero during initialization for the compiler's fast
 * path. Use a naturally aligned 32-bit wait key inside the 64-bit guard. */
enum { GUARD_DONE = 1, GUARD_PENDING = 0x100 };
typedef uint32_t __attribute__((may_alias)) guard_word_t;

int __cxa_guard_acquire(long long *guard) {
    guard_word_t *word = (guard_word_t *)guard;
    for (;;) {
        uint32_t state = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        if (state == GUARD_DONE) return 0;
        if (state == GUARD_PENDING) {
            if (cerulia_wait32(word, GUARD_PENDING, 0) < 0) abort();
        } else {
            uint32_t zero = 0;
            if (state != 0) abort();
            if (__atomic_compare_exchange_n(word, &zero, GUARD_PENDING, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
        }
    }
}

static void change_guard(long long *guard, uint32_t next) {
    guard_word_t *word = (guard_word_t *)guard;
    __atomic_store_n(word, next, __ATOMIC_RELEASE);
    if (cerulia_wake32(word, UINT32_MAX) < 0) abort();
}

void __cxa_guard_release(long long *guard) { change_guard(guard, GUARD_DONE); }
void __cxa_guard_abort(long long *guard) { change_guard(guard, 0); }

void _Exit(int code) {
    (void)cerulia_call3(2u, (uint32_t)code, 0, 0);
    __builtin_trap();
}

void abort(void) {
    /* Works during static initialization, before stdio and the heap. The
     * address is in this executable and can be resolved from its own ELF. */
    uintptr_t ip = (uintptr_t)__builtin_return_address(0);
    char msg[] = "abort at 0x00000000\n";
    for (int i = 0; i < 8; ++i, ip >>= 4) msg[18-i] = "0123456789abcdef"[ip & 15u];
    (void)cerulia_call3(1u, 2, (uintptr_t)msg, sizeof(msg)-1);
    _Exit(134);
}
void __cxa_pure_virtual(void) { abort(); }
void __cxa_deleted_virtual(void) { abort(); }

void exit(int code) {
    finish_thread();
    /* The scheduler's worker SYS_EXIT is local to that worker. Never
     * destruct process-wide objects from that path. */
    if (cerulia_call3(SYS_GETTID, 0, 0, 0) == cerulia_call3(45u, 0, 0, 0)) {
        __cxa_finalize(0);
        for (hook_t *p = __fini_array_end; p != __fini_array_start;) (*--p)();
    }
    _Exit(code);
}

/* A static program has just one executable/module path. Snapshot it before
 * constructors or command-line processing can rewrite argv. */
static char program_path[256];
const char *cerulia_executable_path(void) {
    return program_path[0] ? program_path : 0;
}

__attribute__((noreturn)) void cerulia_crt_start(int argc, char **argv) {
    if (argc > 0 && argv && argv[0] && argv[0][0] == '/') {
        size_t n = 0;
        while (n < sizeof(program_path) && argv[0][n]) ++n;
        if (n < sizeof(program_path)) {
            for (size_t i = 0; i < n; ++i) program_path[i] = argv[0][i];
        }
    }
    for (hook_t *p = __preinit_array_start; p != __preinit_array_end; ++p) (*p)();
    for (hook_t *p = __init_array_start; p != __init_array_end; ++p) (*p)();
    exit(main(argc, argv, environ));
}
