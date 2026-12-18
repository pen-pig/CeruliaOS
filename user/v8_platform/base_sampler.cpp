// Cerulia has no SIGPROF or cross-thread suspend/register facility.
// Only explicit, same-thread cooperative sampling can produce a real sample.
#include <src/libsampler/sampler.h>
#include <src/base/platform/platform.h>
#include <include/v8-unwinder.h>

#if !defined(V8_OS_CERULIA) || !defined(__i386__) || defined(USE_SIGNALS)
#error "Cerulia sampler requires the native IA32 configuration"
#endif

namespace v8::sampler {
class Sampler::PlatformData {
 public:
    const int tid = base::OS::GetCurrentThreadId();
};

Sampler::Sampler(Isolate* isolate)
    : isolate_(isolate), data_(std::make_unique<PlatformData>()) {}
Sampler::~Sampler() { DCHECK(!IsActive()); }
void Sampler::Start() { SetActive(true); }
void Sampler::Stop() { SetActive(false); }

void Sampler::DoSample() {
    if (!IsActive() || data_->tid != base::OS::GetCurrentThreadId()) return;
    RegisterState state;
    state.fp = __builtin_frame_address(0);
    asm volatile("1: movl $1b, %0\n\tmovl %%esp, %1"
                 : "=&r"(state.pc), "=&r"(state.sp) :: "memory");
    state.lr = nullptr;
    SetShouldRecordSample();
    SampleStack(state);
}
}  // namespace v8::sampler
