// Single-isolate offline bootstrap. No file, socket, or background-thread API.
#include "src/base/platform/platform.h"
#include "runtime_pages.h"
#include "runtime_sync.h"
#include "src/base/platform/mutex.h"
#include "src/base/platform/time.h"
#include <stdlib.h>
#include <string.h>

namespace v8 {
namespace base {
constexpr unsigned page = CERULIA_PAGE_SIZE;
static unsigned round_pages(size_t n) { return (n + page - 1) & ~(page - 1); }
VirtualMemory::VirtualMemory() : address_(nullptr), size_(0) {}
VirtualMemory::VirtualMemory(size_t size) : VirtualMemory(size, page) {}
VirtualMemory::VirtualMemory(size_t size, size_t align)
    : address_(cerulia_pages_reserve(round_pages(size), align, nullptr)),
      size_(address_ ? round_pages(size) : 0) {}
VirtualMemory::~VirtualMemory() {
  if (IsReserved())
    Release();
}
bool VirtualMemory::IsReserved() { return address_ != nullptr; }
void VirtualMemory::Reset() {
  address_ = nullptr;
  size_ = 0;
}
bool VirtualMemory::Commit(void *p, size_t n, bool x) {
  return CommitRegion(p, n, x);
}
bool VirtualMemory::Uncommit(void *p, size_t n) { return UncommitRegion(p, n); }
bool VirtualMemory::Guard(void *p) { return UncommitRegion(p, page); }
void *VirtualMemory::ReserveRegion(size_t n) {
  return cerulia_pages_reserve(round_pages(n), page, nullptr);
}
// Classic 32-bit paging has no NX. This backend is NOT for untrusted code.
bool VirtualMemory::CommitRegion(void *p, size_t n, bool) {
  return cerulia_call3(SYS_VM_SET_ACCESS, (uintptr_t)p, round_pages(n), 0) == 0;
}
bool VirtualMemory::UncommitRegion(void *p, size_t n) {
  return cerulia_pages_decommit(p, round_pages(n)) == 0;
}
bool VirtualMemory::ReleaseRegion(void *p, size_t) {
  return cerulia_pages_release(p) == 0;
}
bool VirtualMemory::HasLazyCommits() { return false; }
void *OS::Allocate(size_t n, size_t *allocated, bool x) {
  void *p = VirtualMemory::ReserveRegion(n);
  if (!p)
    return nullptr;
  if (!VirtualMemory::CommitRegion(p, n, x)) {
    cerulia_pages_release(p);
    return nullptr;
  }
  *allocated = round_pages(n);
  return p;
}
void OS::Free(void *p, size_t) {
  if (cerulia_pages_release(p))
    abort();
}
void OS::ProtectCode(void *p, size_t n) {
  if (cerulia_pages_protect(p, round_pages(n), RUNTIME_VM_READ_ONLY))
    abort();
}
void OS::Guard(void *p, size_t n) {
  if (cerulia_pages_decommit(p, round_pages(n)))
    abort();
}
size_t OS::AllocateAlignment() { return page; }
intptr_t OS::CommitPageSize() { return page; }
int OS::ActivationFrameAlignment() { return 16; }
int OS::NumberOfProcessorsOnline() { return 1; }
intptr_t OS::MaxVirtualMemory() { return RUNTIME_VM_END - RUNTIME_VM_BASE; }
uint64_t OS::TotalPhysicalMemory() { return 0; }
double OS::nan_value() { return __builtin_nan(""); }
int OS::GetCurrentThreadId() { return cerulia_call3(SYS_GETTID, 0, 0, 0); }
int OS::GetCurrentProcessId() { return GetCurrentThreadId(); }
int OS::GetUserTime(uint32_t *, uint32_t *) { return -1; }
double OS::TimeCurrentMillis() {
  uint64_t ms;
  return cerulia_call3(SYS_REALTIME_MS, (uintptr_t)&ms, 0, 0) ? nan_value()
                                                              : double(ms);
}
TimezoneCache *OS::CreateTimezoneCache() { return nullptr; }
void OS::ClearTimezoneCache(TimezoneCache *) {}
void OS::DisposeTimezoneCache(TimezoneCache *) {}
const char *OS::LocalTimezone(double, TimezoneCache *) { return "UTC"; }
double OS::LocalTimeOffset(TimezoneCache *) { return 0; }
double OS::DaylightSavingsOffset(double, TimezoneCache *) { return 0; }
std::vector<OS::SharedLibraryAddress> OS::GetSharedLibraryAddresses() {
  return {};
}
void OS::SignalCodeMovingGC() {}
void OS::Initialize(int64_t, bool, const char *) {}
void OS::Abort() { abort(); }
void OS::DebugBreak() { abort(); }
int OS::GetLastError() { return 0; }
FILE *OS::FOpen(const char *, const char *) { return nullptr; }
FILE *OS::OpenTemporaryFile() { return nullptr; }
const char *const OS::LogFileOpenMode = "w";
int OS::VSNPrintF(char *dst, int len, const char *fmt, va_list args) {
  if (len <= 0)
    return -1;
  int n = vsnprintf(dst, len, fmt, args);
  return n >= len ? -1 : n;
}
int OS::SNPrintF(char *dst, int len, const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  int n = VSNPrintF(dst, len, fmt, a);
  va_end(a);
  return n;
}
void OS::VFPrint(FILE *out, const char *fmt, va_list a) {
  char buf[512];
  vsnprintf(buf, sizeof(buf), fmt, a);
  cerulia_call3(1, out == stderr ? 2 : 1, (uintptr_t)buf, strlen(buf));
}
void OS::FPrint(FILE *out, const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  VFPrint(out, fmt, a);
  va_end(a);
}
void OS::Print(const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  VFPrint(stdout, fmt, a);
  va_end(a);
}
void OS::PrintError(const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  VFPrint(stderr, fmt, a);
  va_end(a);
}
void OS::VPrint(const char *fmt, va_list a) { VFPrint(stdout, fmt, a); }
void OS::VPrintError(const char *fmt, va_list a) { VFPrint(stderr, fmt, a); }
char *OS::StrChr(char *s, int c) { return strchr(s, c); }
void OS::StrNCpy(char *d, int len, const char *s, size_t n) {
  if (len <= 0)
    return;
  if (n >= (unsigned)len)
    n = len - 1;
  strncpy(d, s, n);
  d[n] = 0;
}

static unsigned keys;
static __thread void *slots[32];
Thread::LocalStorageKey Thread::CreateThreadLocalKey() {
  if (keys == 32)
    abort();
  return LocalStorageKey(keys++);
}
void *Thread::GetThreadLocal(LocalStorageKey k) { return slots[(unsigned)k]; }
void Thread::SetThreadLocal(LocalStorageKey k, void *v) {
  slots[(unsigned)k] = v;
}
Thread::Thread(const Options &opt)
    : data_(nullptr), stack_size_(opt.stack_size()), start_semaphore_(nullptr) {
  OS::StrNCpy(name_, sizeof(name_), opt.name(), sizeof(name_) - 1);
}
Thread::~Thread() {}
void Thread::Start() {
  OS::PrintError("unexpected worker: %s\n", name_);
  abort();
}
void Thread::Join() { abort(); }
void Thread::YieldCPU() { abort(); }
#define VALUE (*(unsigned *)&native_handle_)
Mutex::Mutex() { VALUE = 0; }
Mutex::~Mutex() {}
bool Mutex::TryLock() {
  if (VALUE)
    return false;
  VALUE = 1;
  return true;
}
void Mutex::Lock() {
  if (!TryLock())
    abort();
}
void Mutex::Unlock() {
  if (!VALUE)
    abort();
  VALUE = 0;
}
RecursiveMutex::RecursiveMutex() { VALUE = 0; }
RecursiveMutex::~RecursiveMutex() {}
bool RecursiveMutex::TryLock() {
  ++VALUE;
  return true;
}
void RecursiveMutex::Lock() { ++VALUE; }
void RecursiveMutex::Unlock() {
  if (!VALUE)
    abort();
  --VALUE;
}
Semaphore::Semaphore(int n) { VALUE = n; }
Semaphore::~Semaphore() {}
void Semaphore::Signal() { ++VALUE; }
void Semaphore::Wait() {
  if (!VALUE)
    abort();
  --VALUE;
}
bool Semaphore::WaitFor(const TimeDelta &) {
  if (!VALUE)
    return false;
  --VALUE;
  return true;
}
} // namespace base
} // namespace v8
void v8::base::OS::Sleep(v8::base::TimeDelta) { abort(); }
namespace std {
template class basic_string<char>;
void __throw_bad_alloc() { abort(); }
void __throw_bad_array_new_length() { abort(); }
void __throw_length_error(const char *) { abort(); }
void __throw_out_of_range_fmt(const char *, ...) { abort(); }
} // namespace std
