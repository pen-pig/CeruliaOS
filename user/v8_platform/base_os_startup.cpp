// Pinned V8 libbase hooks for native, offline i686 startup. This is not a
// POSIX compatibility layer; unsupported diagnostics fail explicitly.
#include <src/base/platform/platform.h>
#include <src/base/platform/time.h>
#include <src/base/abort-mode.h>
#include <src/base/timezone-cache.h>
#include "runtime_pages.h"
#include <cerrno>
#include <cstdio>

#include "runtime_crt.h"
#include "runtime_filemap.h"
#include "runtime_sync.h"

#if !defined(V8_OS_CERULIA) || !defined(V8_TARGET_OS_CERULIA) || \
    defined(V8_OS_LINUX) || !defined(__i386__)
#error "Use the Cerulia V8 config overlay and i686 compiler"
#endif

namespace v8::base {
namespace {
// V8 owns this process-lifetime flag string. It names an optional profiler
// marker, not a file required to initialize the engine.
const char* gc_marker_path = nullptr;
class ReadOnlyAsset final : public OS::MemoryMappedFile {
 public:
    ReadOnlyAsset(const void* base, uint32_t size) : base_(base), size_(size) {}
    ~ReadOnlyAsset() override {
        // Like the other native reservation owners, destroy only after all
        // compute workers have been joined. Losing the reservation is fatal.
        if (base_ && cerulia_file_unmap(base_) != 0) abort();
    }
    void* memory() const override { return const_cast<void*>(base_); }
    size_t size() const override { return size_; }

 private:
    const void* const base_;
    const uint32_t size_;
};
}

void OS::Initialize(const char* gc_fake_mmap) {
    gc_marker_path = gc_fake_mmap;
}
const char* OS::GetGCFakeMMapFile() { return gc_marker_path; }
bool OS::IsHardwareEnforcedShadowStacksEnabled() { return false; }
// Cerulia does not deliver POSIX signals; no alternate signal stack exists.
void OS::EnsureAlternativeSignalStackIsAvailableForCurrentThread() {}
void OS::AdjustSchedulingParams() {}  // Keep Cerulia's scheduler defaults.
std::vector<OS::SharedLibraryAddress> OS::GetSharedLibraryAddresses() {
    return {};  // The static CRT never loads shared libraries.
}
void OS::SignalCodeMovingGC() {}  // No external sampling profiler.
void OS::SetDataReadOnly(void* address, size_t size) {
    if (cerulia_pages_protect(address, size, RUNTIME_VM_READ_ONLY)) abort();
}
TimezoneCache* OS::CreateTimezoneCache() {
    // Until there is a user-selectable zone database, native JS dates use UTC.
    struct UTC final : TimezoneCache {
        const char* LocalTimezone(double) override { return "UTC"; }
        double DaylightSavingsOffset(double) override { return 0; }
        double LocalTimeOffset(double, bool) override { return 0; }
        void Clear(TimeZoneDetection) override {}
    };
    return new UTC;
}
int OS::ActivationFrameAlignment() { return 16; }
int OS::GetCurrentProcessId() { return cerulia_call3(45u /* SYS_GETPID */, 0, 0, 0); }
int OS::GetUserTime(uint32_t*, uint32_t*) { return -1; }
int OS::GetPeakMemoryUsageKb() { return -1; }

double OS::TimeCurrentMillis() {
    uint64_t ms;
    if (cerulia_call3(SYS_REALTIME_MS, reinterpret_cast<uintptr_t>(&ms), 0, 0))
        return __builtin_nan("");
    return static_cast<double>(ms);
}

void OS::Sleep(TimeDelta interval) {
    const auto us = interval.InMicroseconds();
    if (us <= 0) return;
    uint64_t ms = static_cast<uint64_t>(us) / 1000u + (us % 1000u != 0);
    uint32_t never_signaled = 0;
    while (ms) {
        const uint32_t chunk = ms > 0x7fffffffu ? 0x7fffffffu : static_cast<uint32_t>(ms);
        if (cerulia_wait32(&never_signaled, 0, chunk) != CERULIA_TIMED_OUT) abort();
        ms -= chunk;
    }
}

OS::MemoryMappedFile* OS::MemoryMappedFile::open(const char* name, FileMode mode,
                                                 std::optional<void*> hint) {
    if (!name || mode != FileMode::kReadOnly || (hint && *hint)) return nullptr;
    // Keep this scoped to immutable startup assets. STAT and MAP are separate
    // syscalls; the caller must not install or replace the asset concurrently.
    struct { uint32_t size; uint8_t dir, padding[3]; } st{};
    if (cerulia_call3(47u /* SYS_STAT */, reinterpret_cast<uintptr_t>(name),
                      reinterpret_cast<uintptr_t>(&st), 0) || st.dir) return nullptr;
    const void* base = st.size ? cerulia_file_map_ro(name, 0, st.size) : nullptr;
    if (st.size && !base) return nullptr;
    return new ReadOnlyAsset(base, st.size);
}

OS::MemoryMappedFile* OS::MemoryMappedFile::create(const char*, size_t, void*) { return nullptr; }
char OS::DirectorySeparator() { return '/'; }
bool OS::isDirectorySeparator(char ch) { return ch == '/'; }

int OS::GetLastError() { return errno; }
FILE* OS::FOpen(const char* path, const char* mode) { return fopen(path, mode); }
const char* const OS::LogFileOpenMode = "w+";
bool OS::Remove(const char*) { errno = ENOTSUP; return false; }
FILE* OS::OpenTemporaryFile() { errno = ENOTSUP; return nullptr; }

int OS::VSNPrintF(char* dst, size_t capacity, const char* fmt, va_list ap) {
    if (!capacity) return -1;
    const int n = vsnprintf(dst, capacity, fmt, ap);
    if (n < 0 || static_cast<size_t>(n) >= capacity) {
        dst[capacity-1] = '\0';
        return -1;
    }
    return n;
}
int OS::SNPrintF(char* dst, size_t capacity, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = VSNPrintF(dst, capacity, fmt, ap);
    va_end(ap);
    return n;
}
void OS::StrNCpy(char* dst, size_t capacity, const char* src, size_t n) {
    if (!capacity) return;
    size_t i = 0;
    while (i < capacity - 1 && i < n && src[i]) { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}
void OS::VFPrint(FILE* f, const char* fmt, va_list ap) { vfprintf(f, fmt, ap); }
void OS::VPrint(const char* fmt, va_list ap) { VFPrint(stdout, fmt, ap); }
void OS::VPrintError(const char* fmt, va_list ap) { VFPrint(stderr, fmt, ap); }
void OS::Print(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VPrint(fmt, ap);
    va_end(ap);
}
void OS::PrintError(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VPrintError(fmt, ap);
    va_end(ap);
}
void OS::FPrint(FILE* f, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    VFPrint(f, fmt, ap);
    va_end(ap);
}
void OS::ExitProcess(int code) { _Exit(code); }
void OS::Abort() {
    if (g_abort_mode == AbortMode::kExitWithSuccessAndIgnoreDcheckFailures) _Exit(0);
    if (g_abort_mode == AbortMode::kExitWithFailureAndIgnoreDcheckFailures) _Exit(-1);
    if (g_abort_mode == AbortMode::kImmediateCrash) __builtin_trap();
    abort();
}
void OS::DebugBreak() { __asm__ volatile("int3"); }
}  // namespace v8::base
