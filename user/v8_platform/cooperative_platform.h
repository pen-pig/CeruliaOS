#ifndef CERULIA_V8_COOPERATIVE_PLATFORM_H
#define CERULIA_V8_COOPERATIVE_PLATFORM_H

#include "page_allocator.h"

namespace cerulia {
class ForegroundRunner;

/* One-isolate platform for the offline, --single-threaded --jitless shell.
 * All callbacks and refcounts are confined to the constructing guest thread.
 * This is not the threaded platform needed by Chromium's renderer. */
class CooperativeV8Platform final : public v8::Platform {
 public:
    CooperativeV8Platform();
    ~CooperativeV8Platform() override;
    static bool Available();
    using v8::Platform::GetForegroundTaskRunner;
    v8::PageAllocator *GetPageAllocator() override;
    int NumberOfWorkerThreads() override;
    std::shared_ptr<v8::TaskRunner> GetForegroundTaskRunner(
        v8::Isolate *isolate, v8::TaskPriority priority) override;
    double MonotonicallyIncreasingTime() override;
    int64_t CurrentClockTimeMilliseconds() override;
    double CurrentClockTimeMillis() override;
    v8::TracingController *GetTracingController() override;

    // Executes at most one due task; returns false for an empty or nested pump.
    // An optional wait uses the native scheduler, never a busy loop.
    bool PumpOne(uint32_t max_wait_ms = 0);

 protected:
    std::unique_ptr<v8::JobHandle> CreateJobImpl(
        v8::TaskPriority, std::unique_ptr<v8::JobTask>, const v8::SourceLocation &) override;
    void PostTaskOnWorkerThreadImpl(v8::TaskPriority, std::unique_ptr<v8::Task>,
                                   const v8::SourceLocation &) override;
    void PostDelayedTaskOnWorkerThreadImpl(v8::TaskPriority, std::unique_ptr<v8::Task>, double,
                                          const v8::SourceLocation &) override;
 private:
    V8PageAllocator pages_;
    v8::TracingController tracing_;
    std::shared_ptr<ForegroundRunner> runner_;
    v8::Isolate *isolate_ = nullptr;
};
}  // namespace cerulia
#endif
