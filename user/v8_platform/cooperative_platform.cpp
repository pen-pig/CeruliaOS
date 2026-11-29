#include "cooperative_platform.h"
#include "runtime_sync.h"

namespace cerulia {
namespace {
int tid() { return cerulia_call3(SYS_GETTID, 0, 0, 0); }

void on_thread(int thread) {
    if (tid() != thread) abort();
}

uint64_t monotonic_ms() {
    uint64_t t;
    if (cerulia_monotonic_ms(&t) != 0) abort();
    return t;
}

bool realtime_ms(uint64_t *out) {
    return cerulia_call3(SYS_REALTIME_MS, reinterpret_cast<uintptr_t>(out), 0, 0) == 0;
}

uint64_t deadline(double delay) {
    uint64_t now = monotonic_ms();
    if (!(delay > 0)) return now;  // Includes NaN and negative delays.
    double ms = delay * 1000.0;
    if (ms >= 0x1p52) return UINT64_MAX;
    uint64_t whole = static_cast<uint64_t>(ms);
    uint64_t rounded = whole + (static_cast<double>(whole) < ms);
    return rounded > UINT64_MAX - now ? UINT64_MAX : now + rounded;
}
}  // namespace

class ForegroundRunner final : public v8::TaskRunner {
 public:
    ForegroundRunner() : owner_(tid()) {}
    ~ForegroundRunner() override { Close(); }
    void CheckThread() const { on_thread(owner_); }
    bool IdleTasksEnabled() override { return false; }
    bool NonNestableTasksEnabled() const override { return true; }
    bool NonNestableDelayedTasksEnabled() const override { return true; }

    void Close() {
        CheckThread();
        closed_ = true;
        while (head_) {
            Node *n = head_;
            head_ = n->next;
            delete n;
        }
    }

    bool PumpOne(uint32_t max_wait) {
        CheckThread();
        if (closed_ || pumping_ || !head_) return false;
        uint64_t now = monotonic_ms();
        if (head_->due > now && max_wait) {
            uint64_t remaining = head_->due - now;
            if (max_wait > 0x7fffffffu) max_wait = 0x7fffffffu;
            uint32_t slice = remaining > max_wait ? max_wait : static_cast<uint32_t>(remaining);
            uint32_t word = 0;
            if (cerulia_wait32(&word, 0, slice) < 0) abort();
            now = monotonic_ms();
        }
        if (head_->due > now) return false;
        Node *n = head_;
        head_ = n->next;
        pumping_ = true;
        n->task->Run();
        delete n;
        pumping_ = false;
        return true;
    }

 protected:
    void PostTaskImpl(std::unique_ptr<v8::Task> task, const v8::SourceLocation &) override {
        Post(std::move(task), 0);
    }
    void PostNonNestableTaskImpl(std::unique_ptr<v8::Task> task,
                                 const v8::SourceLocation &) override {
        Post(std::move(task), 0);
    }
    void PostDelayedTaskImpl(std::unique_ptr<v8::Task> task, double delay,
                             const v8::SourceLocation &) override {
        Post(std::move(task), delay);
    }
    void PostNonNestableDelayedTaskImpl(std::unique_ptr<v8::Task> task, double delay,
                                        const v8::SourceLocation &) override {
        Post(std::move(task), delay);
    }
 private:
    struct Node { uint64_t due; std::unique_ptr<v8::Task> task; Node *next; };

    void Post(std::unique_ptr<v8::Task> task, double delay) {
        CheckThread();
        if (closed_ || !task) return;
        uint64_t due = deadline(delay);
        Node **where = &head_;
        while (*where && (*where)->due <= due) where = &(*where)->next;
        *where = new Node{due, std::move(task), *where};
    }

    int owner_;
    Node *head_ = nullptr;
    bool closed_ = false, pumping_ = false;
};

namespace {
struct JobState {
    std::weak_ptr<ForegroundRunner> runner;
    std::unique_ptr<v8::JobTask> task;
    int owner;
    bool queued = false, running = false;
};

class Delegate final : public v8::JobDelegate {
 public:
    explicit Delegate(bool joining) : joining_(joining) {}
    bool ShouldYield() override { return false; }
    void NotifyConcurrencyIncrease() override {}  // Single runner; no other worker to wake.
    uint8_t GetTaskId() override { return 0; }
    bool IsJoiningThread() const override { return joining_; }
 private:
    bool joining_;
};

void Schedule(const std::shared_ptr<JobState> &job);

class JobStep final : public v8::Task {
 public:
    explicit JobStep(std::shared_ptr<JobState> job) : job_(std::move(job)) {}
    void Run() override {
        job_->queued = false;
        if (!job_->task || !job_->task->GetMaxConcurrency(0)) return;
        job_->running = true;
        Delegate d(false);
        job_->task->Run(&d);
        job_->running = false;
        Schedule(job_);
    }
 private:
    std::shared_ptr<JobState> job_;
};

void Schedule(const std::shared_ptr<JobState> &job) {
    if (!job->task || job->queued || job->running || !job->task->GetMaxConcurrency(0))
        return;
    if (auto runner = job->runner.lock()) {
        job->queued = true;
        runner->PostTask(std::make_unique<JobStep>(job));
    }
}

class CooperativeJob final : public v8::JobHandle {
 public:
    explicit CooperativeJob(std::shared_ptr<JobState> job) : job_(std::move(job)) {}
    ~CooperativeJob() override { Cancel(); }
    void NotifyConcurrencyIncrease() override { Check(); Schedule(job_); }
    void Join() override {
        Check();
        if (job_->running) abort();
        if (!job_->task) return;
        Delegate d(true);
        job_->running = true;
        while (job_->task->GetMaxConcurrency(0)) job_->task->Run(&d);
        job_->running = false;
        job_->task.reset();
    }
    void Cancel() override {
        Check();
        if (job_->running) abort();
        job_->task.reset();  // Queued steps can still be drained, but cannot invoke it.
    }
    void CancelAndDetach() override { Cancel(); } // No work is concurrent.
    bool IsActive() override {
        Check();
        return job_->running || (job_->task && job_->task->GetMaxConcurrency(0));
    }
    bool IsValid() override { Check(); return job_->task != nullptr; }
 private:
    void Check() const { on_thread(job_->owner); }
    std::shared_ptr<JobState> job_;
};
}  // namespace

CooperativeV8Platform::CooperativeV8Platform() : runner_(std::make_shared<ForegroundRunner>()) {}
CooperativeV8Platform::~CooperativeV8Platform() { runner_->Close(); }

bool CooperativeV8Platform::Available() {
    int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    constexpr unsigned need = RUNTIME_CAP_VM_PAGE_ALLOCATOR | RUNTIME_CAP_REALTIME_MS |
                              RUNTIME_CAP_ATOMIC_WAIT;
    uint64_t sample;
    return caps >= 0 && (static_cast<unsigned>(caps) & need) == need && realtime_ms(&sample);
}

v8::PageAllocator *CooperativeV8Platform::GetPageAllocator() { return &pages_; }
int CooperativeV8Platform::NumberOfWorkerThreads() { return 0; }
std::shared_ptr<v8::TaskRunner> CooperativeV8Platform::GetForegroundTaskRunner(
        v8::Isolate *isolate, v8::TaskPriority) {
    runner_->CheckThread();
    if (isolate) {
        if (isolate_ && isolate_ != isolate) abort();
        isolate_ = isolate;
    }
    return runner_;
}
double CooperativeV8Platform::MonotonicallyIncreasingTime() {
    return static_cast<double>(monotonic_ms()) / 1000.0;
}
int64_t CooperativeV8Platform::CurrentClockTimeMilliseconds() {
    uint64_t now;
    if (!realtime_ms(&now)) abort();
    return static_cast<int64_t>(now);
}
double CooperativeV8Platform::CurrentClockTimeMillis() {
    return static_cast<double>(CurrentClockTimeMilliseconds());
}
v8::TracingController *CooperativeV8Platform::GetTracingController() { return &tracing_; }
bool CooperativeV8Platform::PumpOne(uint32_t wait) { return runner_->PumpOne(wait); }

std::unique_ptr<v8::JobHandle> CooperativeV8Platform::CreateJobImpl(
        v8::TaskPriority, std::unique_ptr<v8::JobTask> task, const v8::SourceLocation &) {
    runner_->CheckThread();
    // V8's public PostJob() calls NotifyConcurrencyIncrease() after creation.
    return std::make_unique<CooperativeJob>(std::make_shared<JobState>(
        JobState{runner_, std::move(task), tid()}));
}
void CooperativeV8Platform::PostTaskOnWorkerThreadImpl(
        v8::TaskPriority, std::unique_ptr<v8::Task> task, const v8::SourceLocation &) {
    runner_->PostNonNestableTask(std::move(task));
}
void CooperativeV8Platform::PostDelayedTaskOnWorkerThreadImpl(
        v8::TaskPriority, std::unique_ptr<v8::Task> task, double delay, const v8::SourceLocation &) {
    runner_->PostNonNestableDelayedTask(std::move(task), delay);
}
}  // namespace cerulia
