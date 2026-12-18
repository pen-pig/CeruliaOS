#include "src/base/platform/platform.h"
#include "src/base/platform/time.h"
#include "runtime_crt.h"

namespace {
using namespace v8::base;
constexpr unsigned kStack = 384u * 1024;
thread_local int elf_tls = 3;
Semaphore first(0), proceed(0);
Thread::LocalStorageKey old_key, new_key;
int ids[2], cookies[2];

void Check(bool ok) { if (!ok) abort(); }
void Bounds(unsigned minimum, bool worker) {
    runtime_stack_bounds_t native{};
    Check(cerulia_call3(SYS_STACK_BOUNDS, (uintptr_t)&native, 0, 0) == 0);
    Check(cerulia_call3(SYS_STACK_BOUNDS, 0, 0, 0) == -1);
    Check(cerulia_call3(SYS_STACK_BOUNDS, (uintptr_t)&native, 1, 0) == -1);
    const auto v8 = Stack::GetStackBounds();
    const auto frame = (uintptr_t)Stack::GetCurrentStackPosition();
    Check(v8.start.value == native.high && v8.reserved_limit.value == native.low);
    Check(native.high - native.low >= minimum && native.low <= frame && frame < native.high);
    Check((uintptr_t)&elf_tls >= native.high);
    Check(Stack::HasCustomCurrentThreadStackStart() == worker);
    if (worker)
        Check(frame <= Stack::GetEffectiveStackStart().value &&
              Stack::GetEffectiveStackStart().value <= native.high);
}

class Job final : public Thread {
 public:
    explicit Job(unsigned slot)
        : Thread(Options("cerulia-v8-thread-test", kStack)), slot_(slot) {}
    void Run() override {
        Bounds(kStack, true);
        Check(elf_tls == 3 && !Thread::HasThreadLocal(old_key));
        elf_tls += (int)slot_ + 1;
        ids[slot_] = OS::GetCurrentThreadId();
        Thread::SetThreadLocal(old_key, &cookies[slot_]);
        Check(Thread::GetExistingThreadLocal(old_key) == &cookies[slot_]);
        // Current Cerulia ABI intentionally refuses nested worker creation.
        Job never_started(0);
        Check(!never_started.StartSynchronously());
        first.Signal();
        proceed.Wait();
        Check(!Thread::HasThreadLocal(old_key) && !Thread::HasThreadLocal(new_key));
        Thread::SetThreadLocal(new_key, &cookies[slot_]);
        Check(Thread::GetExistingThreadLocal(new_key) == &cookies[slot_]);
        Check(elf_tls == (int)slot_ + 4);
    }
 private:
    unsigned slot_;
};
}

extern "C" int main(int, char**, char**) {
    using namespace v8::base;
    const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_STACK_BOUNDS)) return 77;
    Bounds(RUNTIME_THREAD_MIN_STACK, false);
    Check(!first.WaitFor(TimeDelta::FromMicroseconds(-1)));
    const auto before = TimeTicks::Now();
    Check(!first.WaitFor(TimeDelta::FromMilliseconds(21)));
    Check(TimeTicks::Now() - before >= TimeDelta::FromMilliseconds(21));
    const int leader = OS::GetCurrentThreadId();
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        old_key = Thread::CreateThreadLocalKey();
        Thread::SetThreadLocal(old_key, &cookies[0]);
        Job a(0), b(1);
        Check(a.name()[Thread::kMaxThreadNameLength - 1] == 0);
        Check(a.StartSynchronously() && b.StartSynchronously() && !a.Start());
        Check(first.WaitFor(TimeDelta::FromSeconds(4)) &&
              first.WaitFor(TimeDelta::FromSeconds(4)));
        Check(ids[0] != ids[1] && ids[0] != leader && ids[1] != leader);
        Check(Thread::GetThreadLocal(old_key) == &cookies[0]);
        Thread::DeleteThreadLocalKey(old_key);
        new_key = Thread::CreateThreadLocalKey();
        Check(new_key != old_key && !Thread::HasThreadLocal(new_key));
        proceed.Signal();
        proceed.Signal();
        a.Join();
        b.Join();
        Check(!Thread::HasThreadLocal(new_key) && elf_tls == 3);
        Thread::DeleteThreadLocalKey(new_key);
    }
    const char pass[] = "NATIVE V8 THREAD PLATFORM PASS\n";
    return cerulia_call3(1, 1, (uintptr_t)pass, sizeof(pass) - 1) != sizeof(pass) - 1;
}
