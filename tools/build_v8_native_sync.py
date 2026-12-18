"""Build the pinned V8 libbase synchronization code for native Cerulia/i686."""
import argparse
import hashlib
import os
from pathlib import Path
import tempfile

from build_chromium_port import zig_tool
from build_chromium_skcms import verify_native
from build_native_cxx import ROOT, build
from build_v8_base_memory import REV, unpack

PLATFORM = "src/base/platform/"
HASHES = {
    PLATFORM + "mutex.h": "c0e7b645ff904049e6d9c6e37ee8a1aebfbe9d09780ebdc62eede8f95b8438c8",
    PLATFORM + "mutex.cc": "ea689d9f3a8ffc6aa23a225433edd21cf5478e0d5692ae57bf5378a465a0d2cf",
    PLATFORM + "condition-variable.h": "668b69ed3a73914601939831445c51ec060a034a625759021fc30981ccd34ff6",
    PLATFORM + "condition-variable.cc": "c960c048308e661367b1e5df420ca136f4d6e34ac411c47855a08944e22402e0",
    PLATFORM + "time.cc": "f6273ee921bb880a03571b78c26d87d4077b51fff8c1f9bc4f47f7570868aebd",
    PLATFORM + "time.h": "3f83fb287405f8f884ff550b8575d268560eea45306228092544ff4a91e17f92",
    "src/base/once.cc": "10ca64fffb257aadb05e8cb5b2d9b86890773986c73cf1a21d9b939f586d4bd1",
    "include/v8config.h": "574d21bbe0e8f2c67071d41e7889630a350aff345abcb8783eea2c7093f98f40",
}
THREAD_HASHES = {
    PLATFORM + "platform.h": "ededddce44b82284243afd8f8dec407ec7d59e6164ccc9eb4b00a99f7b47604c",
    PLATFORM + "platform.cc": "f6da7f4c121c56cb71973ea856aa24524755c84238c13d9893020afde9e44066",
    PLATFORM + "semaphore.h": "6aaab37e3ba74c5ecaa867b3403e2ad676457f5731bf0de4c2e41bd9d9ad49ba",
}


def replace(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"V8 {REV}: unique patch anchor required: {old!r}")
    return text.replace(old, new, 1)


def stage(v8, out, thread_platform=False):
    originals = {}
    for rel, expected in (HASHES | (THREAD_HASHES if thread_platform else {})).items():
        data = (v8 / rel).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"{rel}: not pinned V8 {REV}")
        originals[rel] = data.decode("utf-8")
    files = {}
    absl = '#include "absl/synchronization/mutex.h"'
    name = PLATFORM + "mutex.h"
    files[name] = replace(replace(originals[name], absl, "#include <mutex>"),
                          "absl::Mutex native_handle_;", "std::mutex native_handle_;")
    name = PLATFORM + "mutex.cc"
    if originals[name].count(" ABSL_NO_THREAD_SAFETY_ANALYSIS") != 3:
        raise ValueError("unexpected V8 mutex function declarations")
    files[name] = originals[name].replace(" ABSL_NO_THREAD_SAFETY_ANALYSIS", "")
    name = PLATFORM + "condition-variable.h"
    files[name] = replace(replace(originals[name], absl, '#include "runtime_sync.h"'),
                          "absl::CondVar native_handle_;",
                          "cerulia_cond_t native_handle_ = CERULIA_COND_INIT;")
    name = PLATFORM + "condition-variable.cc"
    s = replace(originals[name], '#include "absl/time/time.h"', '#include "runtime_crt.h"')
    s = replace(s, "native_handle_.Signal();", "if (cerulia_cond_notify_one(&native_handle_)) abort();")
    s = replace(s, "native_handle_.SignalAll();", "if (cerulia_cond_notify_all(&native_handle_)) abort();")
    s = replace(s, "  native_handle_.Wait(&mutex->native_handle_);",
                "  if (cerulia_cond_wait(&native_handle_, mutex->native_handle_.native_handle())) abort();")
    s = replace(s, """  uint64_t time = rel_time.InNanoseconds();
  absl::Duration duration = absl::Nanoseconds(time);

  mutex->AssertHeldAndUnmark();
  bool timed_out =
      native_handle_.WaitWithTimeout(&mutex->native_handle_, duration);

  mutex->AssertUnheldAndMark();

  return !timed_out;""", """  const int64_t us = rel_time.InMicroseconds();
  if (us <= 0) return false;
  const uint64_t delay = (uint64_t)us / 1000u + (us % 1000 != 0);
  uint64_t now, deadline;
  if (cerulia_monotonic_ms(&now)) abort();
  if (__builtin_add_overflow(now, delay, &deadline)) deadline = UINT64_MAX;
  mutex->AssertHeldAndUnmark();
  const int result = cerulia_cond_wait_until(&native_handle_,
      mutex->native_handle_.native_handle(), deadline);
  mutex->AssertUnheldAndMark();
  if (result < 0) abort();
  return result != CERULIA_TIMED_OUT;""")
    files[name] = s
    name = "src/base/once.cc"
    s = replace(originals[name], "#include <sched.h>", "#include <thread>")
    files[name] = replace(s, "      sched_yield();", "      std::this_thread::yield();")
    name = PLATFORM + "time.cc"
    s = replace(originals[name], '#include "src/base/platform/time.h"',
                '#include "src/base/platform/time.h"\n#include "runtime_crt.h"')
    s = replace(s, """  struct timeval tv;
  int result = gettimeofday(&tv, nullptr);
  DCHECK_EQ(0, result);
  USE(result);
  return FromTimeval(tv);""", """  uint64_t ms;
  if (cerulia_call3(SYS_REALTIME_MS, (uintptr_t)&ms, 0, 0) ||
      ms > INT64_MAX / 1000u) return Time();
  return Time(static_cast<int64_t>(ms * 1000u));""")
    s = replace(s, "  ticks = ClockNow(CLOCK_MONOTONIC);",
                """  uint64_t ms;
  if (cerulia_monotonic_ms(&ms) || ms > (INT64_MAX - 1) / 1000u) abort();
  ticks = static_cast<int64_t>(ms * 1000u);""")
    s = replace(s, """  static const bool is_high_resolution = IsHighResolutionTimer(CLOCK_MONOTONIC);
  return is_high_resolution;""", "  return false; // The native PIT clock has millisecond granularity.")
    # Worker CPU-usage accounting is not implemented in the Cerulia ABI.
    s = replace(s, "bool ThreadTicks::IsSupported() {\n#if V8_OS_STARBOARD",
                "bool ThreadTicks::IsSupported() {\n#if defined(__cerulia__)\n  return false;\n#elif V8_OS_STARBOARD")
    s = replace(s, "ThreadTicks ThreadTicks::Now() {\n#if V8_OS_STARBOARD",
                "ThreadTicks ThreadTicks::Now() {\n#if defined(__cerulia__)\n  return ThreadTicks();\n#elif V8_OS_STARBOARD")
    files[name] = s
    if thread_platform:
        name = PLATFORM + "semaphore.h"
        s = replace(originals[name], "#include <semaphore.h>", "#include <stdint.h>")
        files[name] = replace(s, "  using NativeHandle = sem_t;",
                              "  using NativeHandle = uint32_t;")
    for rel, data in files.items():
        dest = out / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        encoded = data.encode("utf-8")
        if not dest.exists() or dest.read_bytes() != encoded:
            dest.write_bytes(encoded)
    return [out / rel for rel in files if rel.endswith(".cc")]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    v8 = p.add_mutually_exclusive_group(required=True)
    v8.add_argument("--v8-dir", type=Path, help="source tree at the pinned V8 revision")
    v8.add_argument("--v8-source", type=Path, help="pinned source tar.gz, verified before extraction")
    p.add_argument("--zig")
    p.add_argument("--libcxx-archive", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--overlay", type=Path, required=True, help="new directory for staged V8 source")
    p.add_argument("--thread-platform", action="store_true",
                   help="also link V8's native Thread, Semaphore, TLS and stack bounds")
    a = p.parse_args()
    if os.name != "nt":
        os.environ.setdefault("EZOS_NASM", "nasm")
        os.environ.setdefault("EZOS_LD", "ld")
    output = a.out.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    overlay = a.overlay.resolve()
    overlay.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="v8-sync-", dir=output.parent) as temp:
        work = Path(temp)
        upstream = a.v8_dir.resolve() if a.v8_dir else unpack(a.v8_source, work)
        sources = stage(upstream, overlay, a.thread_platform)
        if not (upstream / "third_party/googletest/src/googletest/include/gtest/gtest_prod.h").is_file():
            # The standalone tarball lacks Chromium's googletest checkout.
            # platform.h only uses the FRIEND_TEST access declaration.
            friend = work / "third_party/googletest/src/googletest/include/gtest/gtest_prod.h"
            friend.parent.mkdir(parents=True)
            friend.write_text(
                "#pragma once\n#define FRIEND_TEST(suite, name) friend class suite##_##name##_Test\n",
                encoding="utf-8",
            )
        flags = ("-D__cerulia__", "-DNDEBUG", "-DV8_OS_POSIX=1", "-D_GNU_SOURCE",
                 "-DCERULIA_USE_STDLIB_DECLS", "-D_LIBCPP_HAS_THREAD_API_EXTERNAL=1",
                 "-I", str(ROOT / "user/libcxx_port"), "-I", str(overlay),
                 "-I", str(upstream), "-I", str(upstream / "include"), "-I", str(work),
                 "-include", "stdio.h")
        sources.append(ROOT / "user/libcxx_port/native_abort.cpp")
        if a.thread_platform:
            flags += ("-DV8_NO_FAST_TLS",)
            sources += [upstream / (PLATFORM + "platform.cc"),
                        ROOT / "user/v8_platform/base_native_thread.cpp",
                        ROOT / "user/v8_platform/base_native_semaphore.cpp",
                        ROOT / "tests/v8_native_thread_probe.cpp"]
        else:
            sources += [ROOT / "user/v8_platform/base_os_thread_id.cpp",
                        ROOT / "tests/v8_native_sync_probe.cpp"]
        elf = build(sources, work / output.name, work, zig=zig_tool(a.zig),
                    cxx_flags=flags, archives=[a.libcxx_archive])
        verify_native(elf)
        elf.replace(output)
    print(f"Linked pinned V8 libbase native sync/timing probe: {output}", flush=True)


if __name__ == "__main__":
    main()
