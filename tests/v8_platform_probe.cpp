#include "runtime_crt.h"
#include "v8_platform/cooperative_platform.h"

namespace {
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define SAY(msg) cerulia_call3(1, 1, reinterpret_cast<uintptr_t>(msg), sizeof(msg) - 1u)

void report_clock(uint64_t t) {
    char message[] = "V8 UTC ms 0000000000000000\n";
    for (int i = 25; i >= 10; --i) {
        message[i] = "0123456789abcdef"[t & 15u];
        t >>= 4;
    }
    cerulia_call3(1, 1, reinterpret_cast<uintptr_t>(message), sizeof(message) - 1u);
}

struct Stats { uint32_t order = 0; uint32_t destroy = 0; bool nested = false; };

class Mark final : public v8::Task {
 public:
    Mark(Stats &s, uint32_t id, cerulia::CooperativeV8Platform *platform = nullptr)
        : stats_(s), id_(id), platform_(platform) {}
    ~Mark() override { ++stats_.destroy; }
    void Run() override {
        stats_.order = stats_.order * 10u + id_;
        if (platform_) stats_.nested = platform_->PumpOne();
    }
 private:
    Stats &stats_;
    uint32_t id_;
    cerulia::CooperativeV8Platform *platform_;
};

struct JobCounters { unsigned run = 0, join = 0, destroyed = 0; };
class CountJob final : public v8::JobTask {
 public:
    CountJob(JobCounters &c, unsigned left) : count_(c), left_(left) {}
    ~CountJob() override { ++count_.destroyed; }
    void Run(v8::JobDelegate *d) override {
        if (d->ShouldYield() || d->GetTaskId() != 0 || !left_) abort();
        --left_;
        ++count_.run;
        if (d->IsJoiningThread()) ++count_.join;
        d->NotifyConcurrencyIncrease();
    }
    size_t GetMaxConcurrency(size_t) const override { return left_; }
 private:
    JobCounters &count_;
    unsigned left_;
};
}  // namespace

extern "C" int main(int, char **, char **) {
    if (!cerulia::CooperativeV8Platform::Available()) {
        const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
        if (caps >= 0 && (caps & RUNTIME_CAP_REALTIME_MS)) SAY("V8 platform RTC unavailable\n");
        else SAY("V8 platform ABI unavailable\n");
        return 77;
    }

    Stats stats;
    std::shared_ptr<v8::TaskRunner> retained;
    {
        cerulia::CooperativeV8Platform platform;
        v8::Platform &api = platform;
        CHECK(api.NumberOfWorkerThreads() == 0 && api.GetTracingController());
        auto *pages = api.GetPageAllocator();
        void *page = pages->AllocatePages(nullptr, 4096, 4096, v8::PageAllocator::kReadWrite);
        CHECK(page && pages->FreePages(page, 4096));

        uint64_t wall = static_cast<uint64_t>(api.CurrentClockTimeMilliseconds());
        CHECK(wall > (UINT64_C(1) << 32) * 1000u);  // Test RTC is set beyond unsigned Unix seconds.
        CHECK(cerulia_call3(SYS_REALTIME_MS, 1, 0, 0) == -1);
        report_clock(wall);
        double start = api.MonotonicallyIncreasingTime();
        retained = api.GetForegroundTaskRunner(nullptr);
        CHECK(retained && retained->NonNestableTasksEnabled() &&
              retained->NonNestableDelayedTasksEnabled() && !retained->IdleTasksEnabled());
        CHECK(api.GetForegroundTaskRunner(nullptr).get() == retained.get());
        retained->PostDelayedTask(std::make_unique<Mark>(stats, 4), .100);
        retained->PostNonNestableTask(std::make_unique<Mark>(stats, 1, &platform));
        retained->PostTask(std::make_unique<Mark>(stats, 2));
        api.PostTaskOnWorkerThread(v8::TaskPriority::kBestEffort, std::make_unique<Mark>(stats, 3));
        CHECK(platform.PumpOne() && stats.order == 1 && !stats.nested);
        CHECK(platform.PumpOne() && platform.PumpOne() && stats.order == 123);
        CHECK(!platform.PumpOne() && platform.PumpOne(250) && stats.order == 1234);
        CHECK(api.MonotonicallyIncreasingTime() >= start + .09);
        CHECK(static_cast<uint64_t>(api.CurrentClockTimeMillis()) >= wall + 90);

        JobCounters jobs;
        auto job = api.PostJob(v8::TaskPriority::kUserVisible, std::make_unique<CountJob>(jobs, 3));
        CHECK(job->IsActive() && job->IsValid());
        CHECK(platform.PumpOne() && jobs.run == 1 && jobs.join == 0);
        job->Join();
        CHECK(jobs.run == 3 && jobs.join == 2 && jobs.destroyed == 1);
        CHECK(!job->IsActive() && !job->IsValid());
        CHECK(platform.PumpOne() && jobs.run == 3);  // Queued step has been invalidated.
        auto cancel = api.PostJob(v8::TaskPriority::kBestEffort, std::make_unique<CountJob>(jobs, 1));
        cancel->CancelAndDetach();
        CHECK(!cancel->IsValid() && platform.PumpOne() && jobs.run == 3 && jobs.destroyed == 2);
        retained->PostTask(std::make_unique<Mark>(stats, 5));
    }
    CHECK(stats.order == 1234 && stats.destroy == 5);
    retained->PostTask(std::make_unique<Mark>(stats, 6)); // Closed platform drops pending work.
    CHECK(stats.order == 1234 && stats.destroy == 6);
    SAY("V8 cooperative platform PASS\n");
    return 0;
}
