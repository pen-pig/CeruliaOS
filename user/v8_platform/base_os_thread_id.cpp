#include "src/base/platform/platform.h"
#include "runtime_crt.h"

#if !defined(__cerulia__) || !defined(__i386__)
#error "This V8 OS adapter only supports native Cerulia/i686"
#endif

namespace v8::base {
int OS::GetCurrentThreadId() {
    const int tid = cerulia_call3(SYS_GETTID, 0, 0, 0);
    if (tid <= 0) abort();
    return tid;
}
}
