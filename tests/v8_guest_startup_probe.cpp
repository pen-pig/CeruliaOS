// This calls the pinned V8 libbase interfaces, not v8::Isolate or the browser.
#include "include/v8-platform.h"
#include "src/base/platform/platform.h"
#include "src/base/platform/time.h"
#include "runtime_crt.h"
#include "runtime_sync.h"
#ifdef CERULIA_V8_SNAPSHOT_POLICY
#include "include/v8.h"
#include "src/base/virtual-address-space.h"
#include "v8_platform/startup_asset.h"
#include <cstdio>
#include <cstring>
#endif
#ifdef CERULIA_V8_TEST_SUPPORT
#include "simdutf.h"
#include "absl/container/flat_hash_map.h"
static_assert(absl::container_internal::Group::kWidth == 16,
              "must match the SSE2 SwissTable archive");
#include "src/libsampler/sampler.h"
#include "include/v8-unwinder.h"
#include <malloc.h>
#include <cmath>
#include <cfenv>
#include <cerrno>
#include <new>
#include <string>
#include <unordered_map>
#endif

#if !V8_OS_CERULIA || !defined(V8_TARGET_OS_CERULIA) || defined(V8_OS_LINUX) || \
    defined(V8_TARGET_OS_LINUX) || defined(V8_FAST_TLS_SUPPORTED)
#error "Native V8 must select the Cerulia OS and TLS even via upstream public headers"
#endif

using v8::base::OS;
using v8::base::TimeDelta;
using File = OS::MemoryMappedFile;
using Mode = File::FileMode;

int main(int, char**, char**) {
    const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_VM_FILE_RO) || !(caps & RUNTIME_CAP_REALTIME_MS))
        return 77;
    OS::Initialize(nullptr);
    if (OS::GetGCFakeMMapFile() != nullptr) return 1;
    static constexpr char marker[] = "/tmp/__v8_gc__";
    OS::Initialize(marker);
    if (OS::GetGCFakeMMapFile() != marker) return 1;
    const auto now = OS::TimeCurrentMillis();
    if (!(now >= 1767225600000.0 && now < 1798761600000.0) ||  // guest fixture: 2026 UTC
        OS::GetCurrentProcessId() <= 0 || OS::GetCurrentProcessId() != OS::GetCurrentThreadId() ||
        OS::IsHardwareEnforcedShadowStacksEnabled() || OS::ActivationFrameAlignment() != 16 ||
        OS::GetPeakMemoryUsageKb() != -1 || OS::GetUserTime(nullptr, nullptr) != -1)
        return 1;
    OS::EnsureAlternativeSignalStackIsAvailableForCurrentThread();
    uint64_t before, after;
    if (cerulia_monotonic_ms(&before)) return 2;
    OS::Sleep(TimeDelta::FromMilliseconds(40));
    if (cerulia_monotonic_ms(&after) || after < before || after - before < 30)
        return 2;
    if (File::open("/MISSING.BIN", Mode::kReadOnly) || File::open("/", Mode::kReadOnly) ||
        File::open("/locales/zh-CN.pak", Mode::kReadWrite) ||
        File::open("/locales/zh-CN.pak", Mode::kReadOnly, reinterpret_cast<void*>(0x40000000u)) ||
        File::create("/NEWFILE.BIN", 1, nullptr))
        return 3;
    File* empty = File::open("/EMPTY.BIN", Mode::kReadOnly);
    if (!empty || empty->memory() || empty->size()) return 4;
    delete empty;
    File* file = File::open("/locales/zh-CN.pak", Mode::kReadOnly, nullptr);
    if (!file || file->size() != 8193 || !file->memory()) return 5;
    const auto* bytes = static_cast<const uint8_t*>(file->memory());
    for (size_t i = 0; i < file->size(); ++i)
        if (bytes[i] != static_cast<uint8_t>(i ^ (i >> 8) ^ 0x56)) return 6;
    delete file;
    if (OS::DirectorySeparator() != '/' || !OS::isDirectorySeparator('/') || OS::isDirectorySeparator('\\'))
        return 7;
#ifdef CERULIA_V8_SNAPSHOT_POLICY
    {
        using P = v8::PagePermissions;
        v8::base::VirtualAddressSpace root;
        if (!root.CanAllocateSubspaces() || root.AllocateSubspace(0, 16384, 4096, P::kReadExecute))
            return 15;
        auto parent = root.AllocateSubspace(0, 65536, 16384, P::kReadWrite);
        if (!parent || (parent->base() & 16383)) return 16;
        auto child = parent->AllocateSubspace(parent->base(), 16384, 4096, P::kReadWrite);
        if (!child) return 17;
        if (root.AllocateSubspace(0, 16384, 4096, P::kReadWrite, 1) ||
            parent->AllocateSubspace(0, 4096, 4096, P::kReadWrite, 1) ||
            parent->AllocateSubspace(0, 4096, 4096, P::kReadWrite, std::nullopt,
                                     v8::SharedMemoryHandle::FromPlatformHandle(0)))
            return 25;
        auto page = child->AllocatePages(child->base(), 4096, 4096, P::kReadWrite);
        if (page != child->base() || !page) return 18;
        auto* data = reinterpret_cast<volatile unsigned*>(page);
        *data = 0x43455255;
        if (!child->SetPagePermissions(page, 4096, P::kRead) || *data != 0x43455255 ||
            !child->DecommitPages(page, 4096) || !child->RecommitPages(page, 4096, P::kReadWrite) ||
            *data != 0) return 19;
        child->FreePages(page, 4096);
        auto old_child = child->base();
        child.reset();
        auto reused = parent->AllocatePages(old_child, 16384, 4096, P::kReadWrite);
        if (reused != old_child || *reinterpret_cast<volatile unsigned*>(reused)) return 20;
        parent->FreePages(reused, 16384);
    }
    File* blob = File::open("/V8DATA.BIN", Mode::kReadOnly);
    if (!blob || !cerulia_startup_matches(blob->memory(), blob->size(),
                   kCeruliaSnapshotSize, kCeruliaSnapshotSha256)) return 8;
    v8::StartupData asset{static_cast<const char*>(blob->memory()), static_cast<int>(blob->size())};
    // Upstream IsValid checks version only, not payload compatibility.
    if (!asset.IsValid() || strcmp(v8::V8::GetVersion(), asset.data + 16)) return 9;
    char mismatch[92];
    memcpy(mismatch, asset.data, sizeof(mismatch));
    mismatch[16] ^= 1;
    if ((v8::StartupData{mismatch, sizeof(mismatch)}).IsValid()) return 10;
    delete blob;
    char text[32];
    if (OS::SNPrintF(text, 3, "%d", 123) != -1 || strcmp(text, "12")) return 11;
    if (OS::SNPrintF(text, sizeof(text), "%.2f %lc", 12.375, 0x4e2d) != 9 ||
        strcmp(text, "12.38 \xe4\xb8\xad")) return 12;
    FILE* f = OS::FOpen("/RESULT.TXT", "w+b");
    if (!f || fprintf(f, "%s", text) != 9 || ftell(f) != 9 || fseek(f, 0, SEEK_SET))
        return 13;
    char readback[10]{};
    if (fread(readback, 1, 9, f) != 9 || strcmp(readback, text) ||
        fgetc(f) != EOF || !feof(f) || fclose(f)) return 14;
    OS::Print("V8 %s VERSION CHECK PASS\n", v8::V8::GetVersion());
#endif
#ifdef CERULIA_V8_TEST_SUPPORT
    {
        struct Sample final : v8::sampler::Sampler {
            Sample() : Sampler(nullptr) {}
            unsigned samples = 0;
            void SampleStack(const v8::RegisterState& state) override {
                if (state.pc && state.sp && !state.lr && ShouldRecordSample()) ++samples;
            }
        } sampler;
        sampler.DoSample();
        sampler.Start();
        sampler.DoSample();
        sampler.Stop();
        sampler.DoSample();
        if (sampler.samples != 1 || sampler.ShouldRecordSample()) return 26;
        volatile long long num = -8589934599LL, den = 4294967297LL;
        if (num % den != -5 || num % -den != -5) return 31;
        unsigned saved;
        asm volatile("stmxcsr %0" : "=m"(saved));
        unsigned flagged = saved | FE_INEXACT | FE_DIVBYZERO;
        asm volatile("ldmxcsr %0" :: "m"(flagged));
        if (feclearexcept(FE_INEXACT) || fetestexcept(FE_INEXACT | FE_DIVBYZERO) != FE_DIVBYZERO)
            return 32;
        asm volatile("ldmxcsr %0" :: "m"(saved));
        volatile float negative = -3.25f;
        if (std::fabs(negative) != 3.25f || std::lrint(negative) != -3) return 33;
        void* aligned = nullptr;
        if (posix_memalign(&aligned, 3, 33) != EINVAL || aligned ||
            posix_memalign(&aligned, 256, 33) || !aligned ||
            (reinterpret_cast<uintptr_t>(aligned) & 255) || malloc_usable_size(aligned) < 33)
            return 27;
        free(aligned);
        char* end;
        if (strtol(" -0x2a!", &end, 0) != -42 || *end != '!' ||
            strtod("  -1.25e+1!", &end) != -12.5 || *end != '!') return 28;
        errno = 0;
        if (strtoll("9223372036854775808?", &end, 10) != INT64_MAX ||
            errno != ERANGE || *end != '?') return 29;
        constexpr char16_t good[] = u"A\u6d1b\U0001f680";
        constexpr char16_t bad[] = {0xd800, 'A'};
        char utf8[8];
        if (!simdutf::validate_utf16(good, 4) || simdutf::validate_utf16(bad, 2) ||
            simdutf::utf8_length_from_latin1("\xe9", 1) != 2 ||
            simdutf::utf8_length_from_utf16(good, 4) != sizeof(utf8) ||
            simdutf::convert_utf16_to_utf8(good, 4, utf8) != sizeof(utf8) ||
            memcmp(utf8, "A\xe6\xb4\x9b\xf0\x9f\x9a\x80", sizeof(utf8))) return 21;
        std::string s(utf8, 8);
        for (int i = 0; i < 8; ++i) s.append(utf8, 8);
        std::unordered_map<std::string, unsigned> table;
        table.rehash(67);
        table.emplace(s, 42);
        if (s.size() != 72 || table.at(s) != 42) return 22;
        absl::flat_hash_map<unsigned, unsigned> swiss;
        for (unsigned i = 0; i < 256; ++i) swiss.emplace(i, i * i);
        for (unsigned i = 0; i < 256; i += 2) swiss.erase(i);
        swiss.rehash(512);
        for (unsigned i = 0; i < 256; ++i) {
            auto found = swiss.find(i);
            if (i % 2 ? (found == swiss.end() || found->second != i * i)
                      : found != swiss.end()) return 30;
        }
        auto p = ::operator new[](33, std::align_val_t(256), std::nothrow);
        if (!p || (reinterpret_cast<uintptr_t>(p) & 255)) return 23;
        ::operator delete[](p, std::align_val_t(256), std::nothrow);
        volatile size_t too_big = SIZE_MAX;
        if (::operator new(too_big, std::align_val_t(256), std::nothrow)) return 24;
    }
    OS::Print("V8 UNICODE AND LIBCXX SUPPORT PASS\n");
#endif
    static const char pass[] = "NATIVE V8 STARTUP PLATFORM PASS\n";
    cerulia_call3(1u, 1, reinterpret_cast<uintptr_t>(pass), sizeof(pass) - 1);
    return 0;
}
