#include "src/base/platform/platform.h"
#include "runtime_crt.h"
#include "runtime_sync.h"

#if !defined(__cerulia__) || !defined(__i386__) || defined(V8_FAST_TLS_SUPPORTED)
#error "Use the Cerulia/i686 thread ABI and disable platform-specific V8 fast TLS"
#endif

namespace v8::base {
namespace {
constexpr unsigned kStacks = 16, kDefaultStack = 1024 * 1024;
struct WorkerStack {
    uint32_t address, bytes, tid;
    cerulia_thread_start_t task;
};
WorkerStack stacks[kStacks]{};

bool IsLeader() {
    const int pid = cerulia_call3(45, 0, 0, 0); // native getpid
    return pid > 0 && pid == OS::GetCurrentThreadId();
}

void ReleaseIdleStacks() {
    for (const auto& s : stacks) if (s.tid) return;
    for (auto& s : stacks) {
        // A separately created native worker can also keep the VM busy.
        if (s.address && cerulia_call3(SYS_VM_RELEASE, s.address, 0, 0) == 0)
            s = {};
    }
}

WorkerStack* AllocateStack(unsigned size) {
    const int runtime_min = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    if (runtime_min < (int)RUNTIME_THREAD_MIN_STACK) return nullptr;
    if (!size) size = kDefaultStack;
    if (size < RUNTIME_THREAD_MIN_STACK) size = RUNTIME_THREAD_MIN_STACK;
    unsigned total;
    if (__builtin_add_overflow(size, (unsigned)runtime_min - RUNTIME_THREAD_MIN_STACK, &total) ||
        total > RUNTIME_VM_END - RUNTIME_VM_BASE) return nullptr;
    for (auto& s : stacks)
        if (!s.tid && s.address && s.bytes >= total) return &s;
    for (auto& s : stacks) {
        if (s.address) continue;
        const int addr = cerulia_call3(SYS_VM_ALLOC, total, 0, 0);
        if (addr <= 0) return nullptr;
        s.address = (unsigned)addr;
        s.bytes = total;
        return &s;
    }
    return nullptr;
}

uint32_t RunWorker(void* arg) {
    Stack::SetCurrentThreadStackStart();
    static_cast<Thread*>(arg)->NotifyStartedAndDispatch();
    return 0;
}

// V8 keys have no destructors. A slot generation makes reuse safe without
// walking the other threads' TLS or letting an old value appear under a new key.
constexpr unsigned kKeyBits = 6, kKeys = 1u << kKeyBits;
constexpr unsigned kLastGeneration = INT32_MAX >> kKeyBits;
struct KeySlot { uint32_t active_generation, last_generation; };
struct KeyValue { uint32_t generation; void* value; };
cerulia_mutex_t key_lock = CERULIA_MUTEX_INIT;
KeySlot keys[kKeys]{};
thread_local KeyValue local_values[kKeys]{};

unsigned Slot(Thread::LocalStorageKey key) { return (unsigned)key & (kKeys - 1u); }
unsigned Generation(Thread::LocalStorageKey key) { return (unsigned)key >> kKeyBits; }
bool ValidKey(Thread::LocalStorageKey key) {
    return key > 0 && Generation(key) != 0 &&
           __atomic_load_n(&keys[Slot(key)].active_generation, __ATOMIC_ACQUIRE) ==
                          Generation(key);
}
}

class Thread::PlatformData {
 public:
    WorkerStack* stack = nullptr;
};

Thread::Thread(const Options& options)
    : data_(new PlatformData), stack_size_(options.stack_size()),
      priority_(options.priority()), start_semaphore_(nullptr) {
    set_name(options.name());
}
Thread::~Thread() {
    if (data_->stack) abort(); // V8 must join before destroying the Run() receiver.
    delete data_;
}
void Thread::set_name(const char* name) {
    unsigned i = 0;
    if (name)
        for (; i + 1 < sizeof(name_) && name[i]; ++i) name_[i] = name[i];
    name_[i] = '\0';
}
bool Thread::Start() {
    if (!IsLeader() || data_->stack || stack_size_ < 0) return false;
    auto* stack = AllocateStack((unsigned)stack_size_);
    if (!stack) return false;
    stack->task = {RunWorker, this};
    const int tid = cerulia_cxx_thread_start((void*)(uintptr_t)stack->address, &stack->task);
    if (tid <= 0) { ReleaseIdleStacks(); return false; }
    stack->tid = (unsigned)tid;
    data_->stack = stack;
    return true;
}
void Thread::Join() {
    if (!IsLeader() || !data_->stack) abort();
    auto* stack = data_->stack;
    const int tid = (int)stack->tid;
    uint32_t result;
    if (cerulia_thread_join(tid, &result) != tid) abort();
    stack->tid = 0;
    data_->stack = nullptr;
    ReleaseIdleStacks();
    if (result) abort();
}

Thread::LocalStorageKey Thread::CreateThreadLocalKey() {
    if (cerulia_mutex_lock(&key_lock)) abort();
    for (unsigned i = 0; i < kKeys; ++i) {
        auto& k = keys[i];
        if (__atomic_load_n(&k.active_generation, __ATOMIC_RELAXED) ||
            k.last_generation == kLastGeneration) continue;
        const unsigned gen = ++k.last_generation;
        __atomic_store_n(&k.active_generation, gen, __ATOMIC_RELEASE);
        if (cerulia_mutex_unlock(&key_lock)) abort();
        return (LocalStorageKey)((gen << kKeyBits) | i);
    }
    abort();
}
void Thread::DeleteThreadLocalKey(LocalStorageKey key) {
    if (cerulia_mutex_lock(&key_lock) || !ValidKey(key)) abort();
    __atomic_store_n(&keys[Slot(key)].active_generation, 0, __ATOMIC_RELEASE);
    if (cerulia_mutex_unlock(&key_lock)) abort();
}
void* Thread::GetThreadLocal(LocalStorageKey key) {
    if (!ValidKey(key)) return nullptr;
    const auto& value = local_values[Slot(key)];
    return value.generation == Generation(key) ? value.value : nullptr;
}
void Thread::SetThreadLocal(LocalStorageKey key, void* value) {
    if (!ValidKey(key)) abort();
    local_values[Slot(key)] = {Generation(key), value};
}

int OS::GetCurrentThreadIdInternal() {
    const int id = cerulia_call3(SYS_GETTID, 0, 0, 0);
    if (id <= 0) abort();
    return id;
}

Stack::StackBounds Stack::ObtainCurrentThreadStackBounds() {
    runtime_stack_bounds_t bounds;
    if (cerulia_call3(SYS_STACK_BOUNDS, (uintptr_t)&bounds, 0, 0) != 0)
        return {nullptr, nullptr};
    return {(uintptr_t)bounds.high, (uintptr_t)bounds.low};
}
Stack::StackSlot Stack::GetCurrentStackPosition() {
    return __builtin_frame_address(0);
}
void Stack::SetCurrentThreadStackBounds(uintptr_t, uintptr_t) {
    // No mutable stack metadata: the VM and ELF loader own the actual range.
    abort();
}
}
