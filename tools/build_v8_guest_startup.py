"""Build Chromium-pinned V8's Cerulia startup adapter and engine object subset."""
import argparse
import ast
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess

from build_chromium_port import zig_tool
from build_chromium_skcms import verify_native
from build_native_cxx import ROOT, build, run
from build_v8_native_sync import HASHES, REV, replace, stage


PORT = ROOT / "user/v8_platform"
BAZEL_SHA = "e05e28e2126f321e7d45d9ed4696f037b6982dca2d063d750a79b722573c2c1b"
# This must match the flags used to produce the prepared IA32 Torque files.
# No ICU, Wasm, JIT execution, or Linux V8 backends in this first configuration.
ENGINE_FLAGS = (
    "V8_TARGET_ARCH_IA32", "V8_JITLESS", "V8_USE_METAGEN=0",
    "V8_EMBEDDER_DATA_ARRAY_SIZE=5", "V8_ADVANCED_BIGINT_ALGORITHMS",
    "V8_ALLOCATION_SITE_TRACKING", "V8_ENABLE_EXTENSIBLE_RO_SNAPSHOT",
    "V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA",
    "V8_USE_EXTERNAL_STARTUP_DATA", "LIBC_NAMESPACE=__llvm_libc_cr",
)


def write_changed(path, body):
    data = body.encode("utf-8")
    if not path.is_file() or path.read_bytes() != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


def config_overlay(v8, work):
    source = (v8 / "include/v8config.h").read_bytes()
    if hashlib.sha256(source).hexdigest() != HASHES["include/v8config.h"]:
        raise ValueError(f"v8config.h does not match V8 {REV}")
    cfg = replace(source.decode("utf-8"), "//  V8_OS_POSIX         -",
                  "//  V8_OS_CERULIA       - CeruliaOS\n//  V8_OS_POSIX         -")
    cfg = replace(cfg, "#if defined(__ANDROID__)\n# define V8_OS_ANDROID",
                  '#if defined(__cerulia__)\n# define V8_OS_CERULIA 1\n'
                  '# define V8_OS_POSIX 1  // shared declarations, not a hosted POSIX runtime\n'
                  '# define V8_OS_STRING "cerulia"\n# define V8_NO_FAST_TLS\n'
                  '#elif defined(__ANDROID__)\n# define V8_OS_ANDROID')
    cfg = replace(cfg, "# if !defined(V8_TARGET_OS_ANDROID)",
                  "# if !defined(V8_TARGET_OS_CERULIA) \\\n  && !defined(V8_TARGET_OS_ANDROID)")
    cfg = replace(cfg, "# if defined(V8_TARGET_OS_ANDROID)",
                  "# if defined(V8_TARGET_OS_CERULIA) \\\n  || defined(V8_TARGET_OS_ANDROID)")
    cfg = replace(cfg, "// Fall back to the detected host OS.\n",
                  "// Fall back to the detected host OS.\n#ifdef V8_OS_CERULIA\n"
                  "# define V8_TARGET_OS_CERULIA\n#endif\n")
    cfg = replace(cfg, "#if defined(V8_TARGET_OS_ANDROID)\n# define V8_TARGET_OS_STRING",
                  '#if defined(V8_TARGET_OS_CERULIA)\n# define V8_TARGET_OS_STRING "cerulia"\n'
                  '#elif defined(V8_TARGET_OS_ANDROID)\n# define V8_TARGET_OS_STRING')
    path = work / "cerulia-v8config.h"
    write_changed(path, cfg)
    return path


def staged_flags(v8, work):
    config = config_overlay(v8, work)
    overlay = work / "overlay"
    staged = stage(v8, overlay, thread_platform=True)
    def pinned(name, digest):
        raw = (v8 / name).read_bytes()
        if hashlib.sha256(raw).hexdigest() != digest:
            raise ValueError(f"{name}: unexpected V8 revision")
        return raw.decode("utf-8")
    name = "src/libsampler/sampler.h"
    header = pinned(name, "2507b032d22e9db55a32140cd75f6fc036fcb0d503a84e6a4916135c0625354a")
    write_changed(overlay / name, replace(header, "#if V8_OS_POSIX && !V8_OS_CYGWIN",
                                          "#if V8_OS_POSIX && !V8_OS_CERULIA && !V8_OS_CYGWIN"))
    name = "src/base/virtual-address-space.cc"
    vas = pinned(name, "f937da2eb97d5af1edbd70a221c5f8cda914b13147aecdc4e273ac2a65d0b628")
    signature = "    std::optional<SharedMemoryHandle> handle) {\n"
    if vas.count(signature) != 2:
        raise ValueError("expected both root and nested subspace entry points")
    write_changed(overlay / name, vas.replace(signature, signature +
                  "  if (key.has_value() || handle.has_value()) return nullptr;\n"))
    shim = work / "headers/third_party/googletest/src/googletest/include/gtest/gtest_prod.h"
    if not (v8 / shim.relative_to(work / "headers")).is_file():
        write_changed(shim, "#pragma once\n#define FRIEND_TEST(suite, name) friend class suite##_##name##_Test\n")
    return ("-DNDEBUG", "-D__cerulia__", "-U__linux__", "-U__linux", "-Ulinux",
            "-fno-sanitize=all", "-DCERULIA_USE_STDLIB_DECLS", "-D_LIBCPP_HAS_THREAD_API_EXTERNAL=1",
            "-include", config, "-I", ROOT / "user/libcxx_port", "-I", overlay,
            "-I", work / "headers", "-I", v8, "-I", v8 / "include"), staged


def build_probe(v8, zig, libraries, work, out, snapshot=None, simd=None, absl=None):
    flags, _ = staged_flags(v8, work)
    # Match the engine and support archives. SwissTable's inline probe group
    # is 16 bytes on SSE2 and 8 on scalar IA32; mixing them can loop forever.
    flags += ("-msse2", "-mfpmath=sse")
    extra = []
    if simd:
        flags += ("-DCERULIA_V8_TEST_SUPPORT", "-I", simd, "-I", absl)
    if snapshot:
        from v8_startup_asset import describe, write_policy
        policy = work / "snapshot-policy.h"
        write_policy(describe(snapshot.read_bytes()), policy)
        flags += ("-include", policy, *("-D" + x for x in ENGINE_FLAGS))
        extra += [PORT / "startup_asset.c", PORT / "base_os_memory.cpp", PORT / "page_allocator.cpp",
                  ROOT / "user/libcxx_port/native_abort.cpp"]
    build([work / "overlay/src/base/platform/time.cc",
           PORT / "base_os_startup.cpp", PORT / "base_os_thread_id.cpp",
           *extra, ROOT / "tests/v8_guest_startup_probe.cpp"], out, work / "probe",
          zig=zig, cxx_flags=flags, archives=libraries)
    verify_native(out)


def guest_sources(v8, gen, work):
    """Read the pinned filegroups, not host compile commands or host objects."""
    manifest = (v8 / "BUILD.bazel").read_bytes()
    if hashlib.sha256(manifest).hexdigest() != BAZEL_SHA:
        raise ValueError("unexpected V8 BUILD.bazel revision")
    active = {"@v8//bazel/config:v8_target_ia32", "@v8//bazel/config:is_inline_asm_ia32",
              "@v8//bazel/config:v8_target_is_32_bits", ":is_v8_jitless",
              ":is_not_v8_enable_turbofan", ":is_not_v8_use_metagen"}
    groups = {}
    for group in re.findall(r"(?ms)^filegroup\((.*?)^\)", manifest.decode()):
        call = ast.parse("filegroup(" + group + ")").body[0].value
        fields = {k.arg: k.value for k in call.keywords}
        groups[ast.literal_eval(fields["name"])] = fields["srcs"]

    def choose(node):
        if isinstance(node, ast.List):
            return ast.literal_eval(node)
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
            return choose(node.left) + choose(node.right)
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "select":
            branches = ast.literal_eval(node.args[0])
            matches = [value for key, value in branches.items() if key in active]
            if len(matches) > 1:
                raise ValueError("ambiguous V8 source selection")
            return matches[0] if matches else branches.get("//conditions:default", [])
        raise ValueError(f"unsupported pinned filegroup: {ast.dump(node)}")

    def expand(name):
        for src in choose(groups[name]):
            if src.startswith(":") and src[1:] in groups:
                yield from expand(src[1:])
            elif src.endswith(".cc"):
                yield src

    names = set()
    for name in ("v8_libbase_files", "v8_base_without_compiler_files", "v8_common_libshared_files"):
        names.update(expand(name))
    names.discard("src/base/platform/semaphore.cc")  # native semaphore instead of sem_t
    names.update(("src/init/setup-isolate-deserialize.cc", "src/snapshot/snapshot-external.cc",
                  "src/compiler/turbofan-disabled.cc"))
    # Never reuse mksnapshot's empty snapshot or hosted platform implementation.
    forbidden = {"src/init/setup-isolate-full.cc", "src/snapshot/snapshot-empty.cc",
                 "src/snapshot/mksnapshot.cc", "src/snapshot/embedded/embedded-empty.cc"}
    if names & forbidden or any(n.startswith("src/base/platform/platform-") for n in names):
        raise ValueError("host-only V8 sources selected")
    for name in sorted(names):
        if name == "src/libsampler/sampler.cc":
            yield name, PORT / "base_sampler.cpp"
            continue
        overlay = work / "overlay" / name
        yield name, overlay if overlay.exists() else v8 / name
    for name in choose(groups["noicu/torque_files"]):
        path = "torque-generated/" + name.removesuffix(".tq") + "-tq.cc"
        yield path, gen / path
    for name in ("bit-field-asserts.cc", "enum-verifiers.cc"):
        yield name, gen / "torque-generated" / name
    for name in ("base_os_memory.cpp", "base_os_startup.cpp", "base_native_thread.cpp",
                 "base_native_semaphore.cpp"):
        yield "cerulia/" + name, PORT / name


def ninja_graph(work, command, sources):
    """Linux/WSL incremental object archive. No hosted link or embedded code."""
    def escape(value):
        value = str(value)
        if any(c in value for c in "\r\n|"):
            raise ValueError("unsupported Ninja path")
        return value.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")

    driver = shlex.join(list(map(str, command))).replace("$", "$$")
    lines = ["rule cxx", f"  command = {driver} -MMD -MF $out.d -c $in -o $out",
             "  depfile = $out.d", "  deps = gcc", "  description = CERULIA $out",
             "rule archive", "  command = rm -f $out.tmp && ar rcsD $out.tmp @$out.rsp && mv $out.tmp $out",
             "  rspfile = $out.rsp", "  rspfile_content = $in"]
    objects = []
    for key, path in sources:
        if not path.is_file():
            raise ValueError(f"missing V8 source: {path}")
        obj = "objects/" + key.replace("/", "__") + ".o"
        lines.append(f"build {escape(obj)}: cxx {escape(path)} | {escape(command[0])}")
        objects.append(obj)
    if len(set(objects)) != len(objects):
        raise ValueError("duplicate V8 archive member")
    api = ["objects/src__" + name + ".cc.o" for name in
           ("api__api", "snapshot__snapshot", "utils__version", "base__strings",
            "base__logging", "base__abort-mode", "base__virtual-address-space",
            "base__region-allocator", "base__utils__random-number-generator", "base__platform__mutex",
            "base__platform__time", "base__once", "libsampler__sampler")]
    if not set(api).issubset(objects):
        raise ValueError("missing startup API source")
    lines.append("build libv8-startup-api.a: archive " + " ".join(api))
    lines += ["build libv8-guest-core.a: archive " + " ".join(map(escape, objects)),
              "default libv8-guest-core.a"]
    write_changed(work / "guest.ninja", "\n".join(lines) + "\n")
    print(f"Configured {len(objects)} guest translation units. No host objects imported.", flush=True)


def build_engine_objects(args, zig):
    v8, work, gen = args.v8_dir, args.work, args.generated_dir.resolve()
    flags, _ = staged_flags(v8, work)
    # Keep the pre-existing generator/compile configuration guard in place even
    # though nothing from the hosted C++ object directory is imported here.
    if b"GetContinuationPreservedEmbedderData" not in (
            gen / "torque-generated/builtin-definitions.h").read_bytes():
        raise ValueError("Torque output is missing continuation-preserved embedder data")
    includes = (gen, args.abseil_dir.resolve(), args.simdutf_dir.resolve(),
                v8 / "third_party/highway/src", v8 / "third_party/fp16/src/include")
    if not all(p.is_dir() for p in includes):
        raise ValueError("missing generated source or one of the pinned V8 dependency trees")
    sources = (
        "src/init/setup-isolate-deserialize.cc",
        "src/init/v8.cc",
        "src/snapshot/snapshot-external.cc",
        "src/snapshot/snapshot.cc",
        "src/interpreter/bytecode-operands.cc",
        "src/interpreter/bytecodes.cc",
        "src/interpreter/interpreter.cc",
    )
    driver = [zig, "c++", "-target", "x86-linux-musl", "-m32", "-march=i686", "-msse2", "-mfpmath=sse",
             "-ffreestanding", "-fno-emulated-tls", "-fno-pic", "-fno-pie", "-fno-exceptions",
             "-fno-rtti", "-fno-stack-protector", "-ftls-model=local-exec", "-ffunction-sections",
             "-fdata-sections", "-std=c++20", "-O1", "-g0", "-Wno-invalid-offsetof",
             *flags, *("-D" + x for x in ENGINE_FLAGS), "-I", ROOT / "user",
             *(x for p in includes for x in ("-I", p))]
    if args.configure_core:
        if os.name == "nt":
            raise ValueError("--configure-core needs Linux/WSL and GNU ar")
        # Bind these calls to the native libm at final link, not hosted LLVM
        # libc. This fallback does not promise LLVM's exact rounding.
        names = sorted(set(re.findall(r"LIBC_NAMESPACE::shared::(\w+)\(",
                                      (v8 / "src/base/ieee754.cc").read_text())))
        write_changed(work / "headers/third_party/llvm-libc/src/shared/math.h",
                      "#pragma once\n#include <cmath>\nnamespace LIBC_NAMESPACE::shared {\n" +
                      "".join(f"using std::{name};\n" for name in names) + "}\n")
        ninja_graph(work, driver, guest_sources(v8, gen, work))
        return
    for name in sources:
        source, obj = v8 / name, work / "obj" / (name + ".o")
        obj.parent.mkdir(parents=True, exist_ok=True)
        run([*driver, "-c", source, "-o", obj])
        with obj.open("rb") as stream:
            hdr = stream.read(52)
        if (len(hdr) != 52 or hdr[:7] != b"\x7fELF\x01\x01\x01" or
                struct.unpack_from("<HH", hdr, 16) != (1, 3)):
            raise ValueError(f"not a relocatable ELF32/i386 object: {obj}")
    print(f"Built {len(sources)} Cerulia V8 object files; engine not linked.", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--v8-dir", type=Path, required=True)
    p.add_argument("--work", type=Path, required=True)
    p.add_argument("--zig")
    targets = p.add_mutually_exclusive_group(required=True)
    targets.add_argument("--probe", type=Path, help="output ELF for the freestanding startup adapter test")
    targets.add_argument("--engine-objects", action="store_true", help="compile actual engine startup objects")
    targets.add_argument("--configure-core", action="store_true", help="write guest.ninja for a static V8 core archive")
    p.add_argument("--libcxx-archive", type=Path, help="built by tools/build_libcxx_threads.py")
    p.add_argument("--libc-archive", type=Path, help="built by tools/build_guest_libc.py")
    p.add_argument("--api-archive", type=Path, help="guest.ninja's libv8-startup-api.a")
    p.add_argument("--support-archive", type=Path, help="test the native simdutf/libc++ dependencies too")
    p.add_argument("--snapshot-check", type=Path, help="check a blob with the real V8 API; never deserialize")
    p.add_argument("--generated-dir", type=Path)
    p.add_argument("--abseil-dir", type=Path)
    p.add_argument("--simdutf-dir", type=Path)
    a = p.parse_args()
    if a.support_archive and not (a.probe and a.snapshot_check and a.simdutf_dir and a.abseil_dir):
        p.error("--support-archive requires --probe, --snapshot-check, --simdutf-dir and --abseil-dir")
    if (a.snapshot_check or a.api_archive) and not (a.probe and a.snapshot_check and
                                                     a.api_archive and a.libc_archive):
        p.error("snapshot check needs --probe, --snapshot-check, --api-archive and --libc-archive")
    a.v8_dir, a.work = a.v8_dir.resolve(), a.work.resolve()
    try:
        zig = zig_tool(a.zig)
        if os.name != "nt":
            os.environ.setdefault("EZOS_NASM", "nasm")
            os.environ.setdefault("EZOS_LD", "ld")
        if a.engine_objects or a.configure_core:
            if not all((a.generated_dir, a.abseil_dir, a.simdutf_dir)):
                p.error("--engine-objects requires --generated-dir, --abseil-dir and --simdutf-dir")
            build_engine_objects(a, zig)
        else:
            if a.libcxx_archive is None or not a.libcxx_archive.is_file():
                p.error("--probe requires the native --libcxx-archive")
            out = a.probe.resolve()
            out.parent.mkdir(parents=True, exist_ok=True)
            libraries = [p.resolve() for p in (a.api_archive, a.support_archive, a.libc_archive, a.libcxx_archive) if p]
            build_probe(a.v8_dir, zig, libraries, a.work, out, a.snapshot_check,
                        a.simdutf_dir.resolve() if a.support_archive else None,
                        a.abseil_dir.resolve() if a.support_archive else None)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"[V8 Cerulia startup] {exc}\n")


if __name__ == "__main__":
    main()
