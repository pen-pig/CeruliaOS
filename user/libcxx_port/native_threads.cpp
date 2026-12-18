#include <__external_threading>
#include <chrono>
#include <errno.h>
#include <exception>
#include <__system_error/system_error.h>
#include "runtime_crt.h"

#ifdef CERULIA_FULL_LIBCXX
#include <pthread.h>
#include <signal.h>
#endif

namespace {
constexpr unsigned kWorkers = 64, kTlsKeys = 128;
constexpr uint32_t kDefaultStack = 256 * 1024;
#ifdef CERULIA_FULL_LIBCXX
// Abseil saves and restores masks around thread identity changes. This
// is mask bookkeeping only: Cerulia has no POSIX signal delivery.
thread_local sigset_t blocked{};
#endif
struct Worker {
    uint32_t tid, stack, capacity;
    bool joining, detached;
    cerulia_thread_start_t entry;
    void* (*fn)(void*);
    void* arg;
    void* result;
#ifdef CERULIA_FULL_LIBCXX
    sigset_t inherited;
#endif
};
Worker workers[kWorkers]{};
cerulia_mutex_t worker_lock = CERULIA_MUTEX_INIT;
cerulia_mutex_t key_lock = CERULIA_MUTEX_INIT;
struct Lock {
    cerulia_mutex_t* m;
    explicit Lock(cerulia_mutex_t* mutex) : m(mutex) {
        if (cerulia_mutex_lock(m)) abort();
    }
    ~Lock() { if (cerulia_mutex_unlock(m)) abort(); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};
using Destructor = void (*)(void*);
struct Key { uint32_t generation; bool live; Destructor destroy; };
struct Value { uint32_t generation; void* ptr; };
Key keys[kTlsKeys]{};
thread_local Value values[kTlsKeys]{};

int status(int native) { return native == 0 ? 0 : EINVAL; }
int realtime(uint64_t* ms) { return cerulia_call3(SYS_REALTIME_MS, (uintptr_t)ms, 0, 0); }

// Keep the slot and stack pinned until the kernel confirms the task is
// off its stack, including all C++ TLS destructors. Never wait with the
// registry locked: the child may create or join another worker itself.
void collect_detached() {
    for (auto& w : workers) {
        if (!w.tid || !w.detached) continue;
        uint32_t code = 0;
        int done = cerulia_call3(SYS_THREAD_JOIN, w.tid, (uintptr_t)&code, RUNTIME_JOIN_NONBLOCK);
        if (done == (int)w.tid) {
            if (code) abort();
            w.tid = 0;
        }
    }
}
void reap_stacks() {
    for (const auto& w : workers) if (w.tid) return;
    for (auto& w : workers)
        if (w.stack && cerulia_call3(SYS_VM_RELEASE, w.stack, 0, 0) == 0) w = {};
}

uint32_t worker_entry(void* arg) {
    auto& worker = *static_cast<Worker*>(arg);
#ifdef CERULIA_FULL_LIBCXX
    blocked = worker.inherited;
#endif
    void* result = worker.fn(worker.arg);
    __atomic_store_n(&worker.result, result, __ATOMIC_RELEASE);
    for (unsigned pass = 0; pass < 4; ++pass) {
        bool changed = false;
        for (unsigned i = 0; i < kTlsKeys; ++i) {
            Value v = values[i];
            if (!v.ptr) continue;
            values[i].ptr = nullptr;
            Destructor destroy;
            {
                Lock guard(&key_lock);
                if (!keys[i].live || keys[i].generation != v.generation) continue;
                destroy = keys[i].destroy;
            }
            if (destroy) { changed = true; destroy(v.ptr); }
        }
        if (!changed) break;
    }
    return 0; // The CRT trampoline drains thread_local destructors.
}

int start_worker(uint32_t* tid, void* (*fn)(void*), void* arg, uint32_t bytes, bool detached) {
    if (!fn || !tid || bytes < RUNTIME_THREAD_MIN_STACK) return EINVAL;
    if (detached && !(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_THREAD_GROUP))
        return ENOTSUP;
    const int minimum = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    if (minimum < (int)RUNTIME_THREAD_MIN_STACK || bytes > RUNTIME_VM_END - RUNTIME_VM_BASE)
        return EAGAIN;
    bytes += (unsigned)minimum - RUNTIME_THREAD_MIN_STACK;
    Lock guard(&worker_lock);
    collect_detached();
    Worker* slot = nullptr;
    for (auto& w : workers) {
        if (w.tid) continue;
        if (!w.stack && !slot) slot = &w;
        if (w.capacity >= bytes && (!slot || !slot->stack || w.capacity < slot->capacity))
            slot = &w;
    }
    if (!slot) return EAGAIN;
    auto& w = *slot;
    if (!w.stack) {
        int address = cerulia_call3(SYS_VM_ALLOC, bytes, 0, 0);
        if (address <= 0) { reap_stacks(); return EAGAIN; }
        w.stack = (uint32_t)address;
        w.capacity = bytes;
    }
    w.fn = fn;
    w.arg = arg;
    w.entry = {worker_entry, &w};
    w.detached = detached;
    w.joining = false;
#ifdef CERULIA_FULL_LIBCXX
    w.inherited = blocked;
#endif
    const int id = cerulia_cxx_thread_start((void*)(uintptr_t)w.stack, &w.entry);
    if (id <= 0) { reap_stacks(); return EAGAIN; }
    *tid = w.tid = (uint32_t)id;
    return 0;
}

int join_worker(uint32_t tid, void** result, bool detach) {
    if (!tid) return ESRCH;
    if (!detach && tid == (uint32_t)cerulia_call3(SYS_GETTID, 0, 0, 0)) return EDEADLK;
    Worker* slot = nullptr;
    {
        Lock guard(&worker_lock);
        for (auto& w : workers) if (w.tid == tid) { slot = &w; break; }
        if (!slot) return ESRCH;
        if (slot->detached || slot->joining) return EINVAL;
        if (detach) {
            if (!(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_THREAD_GROUP))
                return ENOTSUP;
            slot->detached = true;
            collect_detached();
            reap_stacks();
            return 0;
        }
        slot->joining = true;
    }
    uint32_t code = 0;
    int done = cerulia_thread_join((int)tid, &code);
    Lock guard(&worker_lock);
    slot->joining = false;
    if (done != (int)tid) return ESRCH;
    if (code) abort();
    if (result) *result = __atomic_load_n(&slot->result, __ATOMIC_ACQUIRE);
    slot->tid = 0;
    collect_detached();
    reap_stacks();
    return 0;
}
}

namespace std { inline namespace _LIBCPP_ABI_NAMESPACE {

int __libcpp_mutex_lock(__libcpp_mutex_t* m) { return status(cerulia_mutex_lock(m)); }
bool __libcpp_mutex_trylock(__libcpp_mutex_t* m) { return cerulia_mutex_trylock(m); }
int __libcpp_mutex_unlock(__libcpp_mutex_t* m) { return status(cerulia_mutex_unlock(m)); }
int __libcpp_mutex_destroy(__libcpp_mutex_t* m) {
    return __atomic_load_n(&m->state, __ATOMIC_RELAXED) == 0 ? 0 : EBUSY;
}

int __libcpp_recursive_mutex_init(__libcpp_recursive_mutex_t* m) { *m = {}; return 0; }

int __libcpp_recursive_mutex_lock(__libcpp_recursive_mutex_t* m) {
    const auto tid = __libcpp_thread_get_current_id();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == tid) {
        if (m->depth == UINT32_MAX) return EAGAIN;
        ++m->depth;
        return 0;
    }
    if (int rc = __libcpp_mutex_lock(&m->lock)) return rc;
    __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
    m->depth = 1;
    return 0;
}

bool __libcpp_recursive_mutex_trylock(__libcpp_recursive_mutex_t* m) {
    const auto tid = __libcpp_thread_get_current_id();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == tid) {
        if (m->depth == UINT32_MAX) return false;
        ++m->depth;
        return true;
    }
    if (!__libcpp_mutex_trylock(&m->lock)) return false;
    __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
    m->depth = 1;
    return true;
}

int __libcpp_recursive_mutex_unlock(__libcpp_recursive_mutex_t* m) {
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != __libcpp_thread_get_current_id())
        return EPERM;
    if (--m->depth) return 0;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    return __libcpp_mutex_unlock(&m->lock);
}
int __libcpp_recursive_mutex_destroy(__libcpp_recursive_mutex_t* m) {
    return __libcpp_mutex_destroy(&m->lock);
}

int __libcpp_condvar_signal(__libcpp_condvar_t* cv) { return status(cerulia_cond_notify_one(cv)); }
int __libcpp_condvar_broadcast(__libcpp_condvar_t* cv) { return status(cerulia_cond_notify_all(cv)); }
int __libcpp_condvar_wait(__libcpp_condvar_t* cv, __libcpp_mutex_t* m) {
    return status(cerulia_cond_wait(cv, m));
}
int __libcpp_condvar_timedwait(__libcpp_condvar_t* cv, __libcpp_mutex_t* m, __libcpp_timespec_t* ts) {
    if (ts->tv_sec < 0) return ETIMEDOUT;
    if (ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000) return EINVAL;
    uint64_t wall, mono;
    if (realtime(&wall) || cerulia_monotonic_ms(&mono)) return EINVAL;
    uint64_t abs;
    if (__builtin_mul_overflow((uint64_t)ts->tv_sec, 1000u, &abs) ||
        __builtin_add_overflow(abs, ((uint32_t)ts->tv_nsec + 999999u) / 1000000u, &abs))
        abs = UINT64_MAX;
    if (abs <= wall) return ETIMEDOUT;
    uint64_t deadline;
    if (__builtin_add_overflow(mono, abs - wall, &deadline)) deadline = UINT64_MAX;
    const int rc = cerulia_cond_wait_until(cv, m, deadline);
    return rc == CERULIA_TIMED_OUT ? ETIMEDOUT : status(rc);
}
int __libcpp_condvar_destroy(__libcpp_condvar_t*) { return 0; }

int __libcpp_execute_once(__libcpp_exec_once_flag* flag, void (*init)()) {
    uint32_t unset = 0;
    if (__atomic_compare_exchange_n(flag, &unset, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
        init();
        __atomic_store_n(flag, 2, __ATOMIC_RELEASE);
        return cerulia_wake32(flag, UINT32_MAX) < 0 ? EINVAL : 0;
    }
    while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == 1)
        if (cerulia_wait32(flag, 1, 0) < 0) return EINVAL;
    return 0;
}

int __libcpp_thread_create(__libcpp_thread_t* t, void* (*fn)(void*), void* arg) {
    return start_worker(t, fn, arg, kDefaultStack, false);
}
int __libcpp_thread_join(__libcpp_thread_t* t) { return join_worker(*t, nullptr, false); }
int __libcpp_thread_detach(__libcpp_thread_t* t) { return join_worker(*t, nullptr, true); }
__libcpp_thread_id __libcpp_thread_get_current_id() {
    const int tid = cerulia_call3(SYS_GETTID, 0, 0, 0);
    if (tid <= 0) abort();
    return (uint32_t)tid;
}
void __libcpp_thread_yield() { __libcpp_thread_sleep_for(chrono::milliseconds(1)); }
void __libcpp_thread_sleep_for(const chrono::nanoseconds& duration) {
    const auto ns = duration.count();
    if (ns <= 0) return;
    uint64_t left = (uint64_t)ns / 1000000u + ((uint64_t)ns % 1000000u != 0);
    uint32_t never_signaled = 0;
    while (left) {
        const uint32_t chunk = left > 0x7fffffffu ? 0x7fffffffu : (uint32_t)left;
        if (cerulia_wait32(&never_signaled, 0, chunk) != CERULIA_TIMED_OUT) abort();
        left -= chunk;
    }
}

int __libcpp_tls_create(__libcpp_tls_key* key, void (*dtor)(void*)) {
    Lock guard(&key_lock);
    for (unsigned i = 0; i < kTlsKeys; ++i) {
        Key& k = keys[i];
        if (k.live) continue;
        k.live = true;
        k.destroy = dtor;
        *key = k.generation + i;
        return 0;
    }
    return EAGAIN;
}
void* __libcpp_tls_get(__libcpp_tls_key key) {
    Lock guard(&key_lock);
    const unsigned i = key % kTlsKeys;
    return keys[i].live && keys[i].generation == key - i && values[i].generation == key - i
               ? values[i].ptr : nullptr;
}
int __libcpp_tls_set(__libcpp_tls_key key, void* value) {
    Lock guard(&key_lock);
    const unsigned i = key % kTlsKeys;
    if (!keys[i].live || keys[i].generation != key - i) return EINVAL;
    values[i] = {key - i, value};
    return 0;
}

// Chromium builds the full libc++ and libc++abi, including these definitions.
#ifndef CERULIA_FULL_LIBCXX
// This port is built without C++ exceptions. An upstream error path must
// terminate instead of silently reporting that the operation succeeded.
[[noreturn]] void __throw_system_error(int, const char*) { abort(); }

namespace chrono {
steady_clock::time_point steady_clock::now() noexcept {
    uint64_t ms;
    if (cerulia_monotonic_ms(&ms) != 0) abort();
    return steady_clock::time_point(milliseconds(ms));
}
system_clock::time_point system_clock::now() noexcept {
    uint64_t ms;
    if (realtime(&ms) != 0) abort();
    return system_clock::time_point(milliseconds(ms));
}
}
#endif
}}

#ifndef CERULIA_FULL_LIBCXX
// libc++abi declares this in std, not in libc++'s inline ABI namespace.
namespace std {
[[noreturn]] void terminate() noexcept { abort(); }
}
#endif

#ifdef CERULIA_FULL_LIBCXX
// Only the GN SDK exports the C ABI used by base::PlatformThread. Its
// pthread_t is a scheduler TID. Both APIs share one registry and TLS keys.
extern "C" {
int pthread_sigmask(int how, const sigset_t* set, sigset_t* old) {
    if (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK)
        return EINVAL;
    sigset_t before = blocked;
    if (set) {
        // musl initializes only the words containing actual signals.
        sigset_t valid{};
        sigfillset(&valid);
        sigdelset(&valid, SIGKILL);
        sigdelset(&valid, SIGSTOP);
        for (unsigned i = 0; i < (_NSIG - 1u + 31u) / 32u; ++i) {
            unsigned long bits = set->__bits[i] & valid.__bits[i];
            if (how == SIG_BLOCK) blocked.__bits[i] |= bits;
            else if (how == SIG_UNBLOCK) blocked.__bits[i] &= ~bits;
            else blocked.__bits[i] = bits;
        }
    }
    if (old) *old = before;
    return 0;
}
int pthread_attr_init(pthread_attr_t* a) {
    *a = {};
    a->__u.__s[0] = kDefaultStack;
    return 0;
}
int pthread_attr_destroy(pthread_attr_t*) { return 0; }
int pthread_attr_setstacksize(pthread_attr_t* a, size_t size) {
    if (size < RUNTIME_THREAD_MIN_STACK || size > RUNTIME_VM_END - RUNTIME_VM_BASE)
        return EINVAL;
    a->__u.__s[0] = size;
    return 0;
}
int pthread_attr_getstacksize(const pthread_attr_t* a, size_t* size) {
    *size = a->__u.__s[0];
    return 0;
}
int pthread_attr_setdetachstate(pthread_attr_t* a, int state) {
    if (state != PTHREAD_CREATE_JOINABLE && state != PTHREAD_CREATE_DETACHED) return EINVAL;
    a->__u.__s[1] = state;
    return 0;
}
int pthread_attr_getdetachstate(const pthread_attr_t* a, int* state) {
    *state = a->__u.__s[1];
    return 0;
}
int pthread_getattr_np(pthread_t t, pthread_attr_t* a) {
    if (t != pthread_self()) return ENOTSUP;
    runtime_stack_bounds_t bounds;
    if (cerulia_call3(SYS_STACK_BOUNDS, (uintptr_t)&bounds, 0, 0)) return EINVAL;
    pthread_attr_init(a);
    a->__u.__s[0] = bounds.high - bounds.low;
    a->__u.__s[2] = bounds.low;
    Lock guard(&worker_lock);
    for (auto& w : workers) if (w.tid == t) a->__u.__s[1] = w.detached;
    return 0;
}
int pthread_attr_getstack(const pthread_attr_t* a, void** stack, size_t* size) {
    *stack = reinterpret_cast<void*>(a->__u.__s[2]);
    return pthread_attr_getstacksize(a, size);
}
int pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg) {
    uint32_t id;
    if (a && a->__u.__s[2]) return ENOTSUP; // not a caller-supplied stack
    int rc = start_worker(&id, fn, arg, a ? a->__u.__s[0] : kDefaultStack,
                          a && a->__u.__s[1] == PTHREAD_CREATE_DETACHED);
    if (!rc) *t = id;
    return rc;
}
int pthread_join(pthread_t t, void** result) { return join_worker(t, result, false); }
int pthread_detach(pthread_t t) { return join_worker(t, nullptr, true); }
int pthread_key_create(pthread_key_t* key, Destructor dtor) {
    return std::__libcpp_tls_create(key, dtor);
}
int pthread_key_delete(pthread_key_t key) {
    Lock guard(&key_lock);
    unsigned i = key % kTlsKeys;
    auto& k = keys[i];
    if (!k.live || k.generation != key - i) return EINVAL;
    // Invalidate this generation on all threads without touching their TLS.
    k = {k.generation + kTlsKeys, false, nullptr};
    return 0;
}
void* pthread_getspecific(pthread_key_t key) { return std::__libcpp_tls_get(key); }
int pthread_setspecific(pthread_key_t key, const void* value) {
    return std::__libcpp_tls_set(key, const_cast<void*>(value));
}
int pthread_once(pthread_once_t* flag, void (*init)()) {
    return std::__libcpp_execute_once(reinterpret_cast<uint32_t*>(flag), init);
}
}
#endif
