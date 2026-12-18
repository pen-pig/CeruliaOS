// Runs compiled code from the pinned V8 libbase, not a V8 isolate or engine.
#include "src/base/platform/condition-variable.h"
#include "src/base/platform/mutex.h"
#include "src/base/platform/platform.h"
#include "src/base/platform/time.h"

#include <thread>
#include "runtime_crt.h"

namespace {
using namespace v8::base;
LazyMutex lazy = LAZY_MUTEX_INITIALIZER;
Mutex outer;
RecursiveMutex recursive;
ConditionVariable changed;
unsigned ready, count;
bool go;
int worker_ids[2];

void check(bool result) {
    if (!result) abort();
}

void job(unsigned slot) {
    {
        MutexGuard lock(&outer);
        worker_ids[slot] = OS::GetCurrentThreadId();
        ++ready;
        changed.NotifyAll();
        while (!go) changed.Wait(&outer);
    }
    for (unsigned i = 0; i < 80; ++i) {
        MutexGuard lock(lazy.Pointer());
        recursive.Lock();
        check(recursive.TryLock());
        ++count;
        recursive.Unlock();
        recursive.Unlock();
    }
}
}

extern "C" int main(int, char**, char**) {
    using namespace v8::base;
    const int features = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    constexpr unsigned needed = RUNTIME_CAP_THREADS | RUNTIME_CAP_ATOMIC_WAIT |
                                RUNTIME_CAP_ELF_TLS | RUNTIME_CAP_REALTIME_MS |
                                RUNTIME_CAP_THREADED_VM_ALLOC;
    if (features < 0 || ((unsigned)features & needed) != needed) return 77;
    const TimeTicks before = TimeTicks::Now();
    const double utc_ms = Time::Now().ToJsTime();
    uint64_t rtc;
    check(cerulia_call3(SYS_REALTIME_MS, (uintptr_t)&rtc, 0, 0) == 0);
    check(utc_ms > 0 && utc_ms <= (double)rtc && utc_ms + 1000 >= (double)rtc);
    check(!ThreadTicks::IsSupported() && !TimeTicks::IsHighResolution());
    const int leader = OS::GetCurrentThreadId();
    std::thread a(job, 0u), b(job, 1u);
    {
        MutexGuard lock(&outer);
        // Predicate loop: ConditionVariable allows spurious wakeups.
        while (ready < 2)
            check(changed.WaitFor(&outer, TimeDelta::FromSeconds(4)));
        check(worker_ids[0] != worker_ids[1] && worker_ids[0] != leader &&
              worker_ids[1] != leader);
        check(!changed.WaitFor(&outer, TimeDelta::FromMicroseconds(-1)));
        const auto wait_start = TimeTicks::Now();
        check(!changed.WaitFor(&outer, TimeDelta::FromMilliseconds(31)));
        check(TimeTicks::Now() - wait_start >= TimeDelta::FromMilliseconds(31));
        go = true;
        changed.NotifyAll();
    }
    a.join();
    b.join();
    check(count == 160 && TimeTicks::Now() - before >= TimeDelta::FromMilliseconds(31));
    const char pass[] = "NATIVE V8 LIBBASE SYNC PASS\n";
    return cerulia_call3(1, 1, (uintptr_t)pass, sizeof(pass) - 1) != sizeof(pass) - 1;
}
