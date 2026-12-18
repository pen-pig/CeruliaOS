// Uses actual libc++ standard thread and synchronization classes.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "runtime_crt.h"

#if !_LIBCPP_HAS_THREADS || !_LIBCPP_HAS_THREAD_API_EXTERNAL
#error "The test must use the libc++ external thread backend"
#endif

namespace {
std::mutex gate;
std::recursive_mutex nested;
std::condition_variable cv;
std::once_flag initialize;
std::atomic<unsigned> destructed{};
unsigned ready, work_done, once_calls, nested_calls;
bool go;
struct ExitCheck {
    bool valid = false;
    ~ExitCheck() { if (valid) ++destructed; }
};
thread_local ExitCheck at_exit;

void worker() {
    at_exit.valid = true;
    std::call_once(initialize, [] { ++once_calls; });
    {
        std::unique_lock lk(gate);
        ++ready;
        cv.notify_all();
        cv.wait(lk, [] { return go; });
    }
    for (unsigned i = 0; i < 80; ++i) {
        std::lock_guard first(nested);
        std::lock_guard second(nested);
        ++nested_calls;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        std::lock_guard lk(gate);
        ++work_done;
        cv.notify_all();
    }
}

void check(bool ok) {
    if (!ok) abort();
}
}

extern "C" int main(int, char**, char**) {
    constexpr unsigned caps = RUNTIME_CAP_THREADS | RUNTIME_CAP_ATOMIC_WAIT |
                              RUNTIME_CAP_ELF_TLS | RUNTIME_CAP_THREADED_VM_ALLOC |
                              RUNTIME_CAP_REALTIME_MS;
    const int available = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (available < 0 || ((unsigned)available & caps) != caps) return 77;
    const auto me = std::this_thread::get_id();
    const auto start = std::chrono::steady_clock::now();
    std::thread a(worker), b(worker);
    check(a.get_id() != b.get_id() && a.get_id() != me && b.get_id() != me);
    {
        std::unique_lock lk(gate);
        using namespace std::chrono_literals;
        check(cv.wait_for(lk, 5s, [] { return ready == 2; }));
        check(cv.wait_for(lk, 25ms) == std::cv_status::timeout && lk.owns_lock());
        go = true;
        cv.notify_all();
    }
    a.join();
    b.join();
    check(!a.joinable() && !b.joinable() && destructed == 2 && work_done == 2 &&
          once_calls == 1 && nested_calls == 160 &&
          std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(40));
    // Verify another launch after the previous stacks have been reclaimed.
    std::thread again([] { at_exit.valid = true; });
    again.join();
    check(destructed == 3);
    const char pass[] = "NATIVE LIBCXX THREADS PASS\n";
    return cerulia_call3(1, 1, (uintptr_t)pass, sizeof(pass) - 1) != sizeof(pass) - 1;
}
