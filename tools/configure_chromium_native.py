"""Prepare a dedicated pinned Chromium checkout, then generate //chrome:chrome."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

import make_ozone_cerulia_overlay as ozone


PORT = ozone.ROOT / "user/chromium_port"
REVISIONS = {
    ".": ozone.PIN,
    "v8": "9172040972f8859c52faca4cad2c0eb54fb673c9",
    "third_party/angle": "b81797b082d5a001f84654a5294aeaa396773b02",
    "third_party/webrtc": "b2b37fe09462f47423ae1d9270dd9e8789a171f6",
    "third_party/dawn": "b876168cefc71e92cdb3c032647f0dcf51c4b12e",
    "third_party/ffmpeg": "878e4c23c639a9ad862bf57852fbc6bb34f40c50",
    "third_party/perfetto": "6ff067a989b7609a5887e26e966217db0f2d689a",
}
# Bind archive builds to the same DEPS and pristine patch inputs as Git builds.
# This checks the files we change, not the provenance of an entire archive.
DEPS_HASH = "593bf741b30af2e69e294bc47b8e773b97c273bf1f9f841a72a1908659244f41"
BROWSER_INPUTS = "78ae7e02021706dd27a15faf449ac3fd03ede4e18d86dc85a03c7c5d30f5bd83"
RUST_INPUTS = "a45dc9581ef2228e0b551a232a95131988a7aba5777888470259ff909788bdf3"
DEPENDENCY_INPUTS = {
    "v8/src/wasm/wasm-objects.cc":
        "1a9fc688b88399b5543578f25b779288257da7a7139023e7a8f06caa400ecd77",
    "v8/src/libsampler/sampler.cc":
        "db7b22613ff48155747efe4f0f1f345d16dda217049119780d343b22d5810e1f",
    "v8/src/wasm/std-object-sizes.h":
        "99ec7966e448ee48bb56c1a1b69629f4c4ba13f02cdd51bb3f92986eadab0b08",
    "v8/src/base/debug/stack_trace.cc":
        "1a3cce7f1bac5223b7c3e2990742282363c0f657622185a8867d685ff23b0d0b",
    "v8/tools/metagen/metagen.py":
        "2befd4fe372782afeed339e9feeb52f33ccaca98adb6e4030d0ecbba0508b537",
    "v8/tools/metagen/compile_flags.py":
        "c195e82163525fa43ec4a485d003f9539ae1042a20bf4ffe2c1a8c29647cf8c5",
    "v8/src/base/platform/platform-posix.cc":
        "8ac1514de02808fc82ca77f2a4230a556f5bf538d51f725998cf28ac4c9b7383",
    "v8/include/v8config.h":
        "574d21bbe0e8f2c67071d41e7889630a350aff345abcb8783eea2c7093f98f40",
    "third_party/ffmpeg/ffmpeg_generated.gni":
        "90ba196f95af782403d3ef8224df781021e52b5e57da5fb06bfb2c24e24c66e2",
    "third_party/ffmpeg/ffmpeg_options.gni":
        "5e4192356f0efac34f8ebfa0e789bc5a862ddf631acf22e57e3455de9876a736",
    "third_party/dawn/src/dawn/common/SystemUtils.cpp":
        "74d1e9cae999c92e11f18d7afff018de74d4f04d99e5c2936f2ac67c04890626",
    "third_party/dawn/src/utils/platform.h":
        "28c73c24cc45e33b52aedba8deb9be6743be61237feedfdcdffe97fea664f28c",
    "third_party/angle/src/common/platform.h":
        "6c839dfbe39dfb6453b4cd8a0f5151d9c8d50be9530151f6562a6a9b3de57d88",
    "third_party/webrtc/rtc_base/platform_thread_types.cc":
        "c3f57298b272df5a1e130f0f7e29efe1df8109c50eab642f4066b2639f77b784",
    "third_party/rust-toolchain/VERSION":
        "e65ce536f6d7292cec0188ce1047b89570929c2c9ad0011bb421b9fa1802017a",
    "third_party/dawn/src/dawn/common/BUILD.gn":
        "2bf8637592ac29f2cfe7ce8b494158fbcc1dac3a6bf4d52a488699e0ac9b64ad",
    "third_party/ffmpeg/BUILD.gn":
        "a3c3202c1d3f9ba2e1f874d9c69962ec7205001a0b16f32660fa9f38b9e2ed83",
    "third_party/perfetto/include/perfetto/base/build_config.h":
        "01c8b46ffc3aeb50287c3821249ba6c3ce662f0fe1a2f17958e28cac33bfc62c",
    "third_party/perfetto/include/perfetto/base/thread_utils.h":
        "a2a30174d7abacbb8c2a8fc179982b6af2e66609ddbff7ebf550a587f72fced7",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def check_revision(src):
    if digest((src / "DEPS").read_bytes()) != DEPS_HASH:
        raise ValueError(f"Expected DEPS for Chromium {ozone.PIN} (LF checkout)")
    for subdir, revision in REVISIONS.items():
        root = src / subdir
        if (root / ".git").exists():
            head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True)
            if head.strip() != revision:
                raise ValueError(f"{root} must be at {revision}")


def patch_paths(patch):
    return [line.split(" b/", 1)[1] for line in patch.decode().splitlines()
            if line.startswith("diff --git ")]


def input_digest(src, patch):
    src = src.resolve()
    result = {}
    for name in patch_paths(patch):
        path = src / name
        if not path.resolve().is_relative_to(src) or path.is_symlink():
            raise ValueError(f"Invalid Chromium patch path: {name}")
        result[name] = digest(path.read_bytes()) if path.exists() else None
    return digest(json.dumps(result, sort_keys=True).encode())


def inputs(src, browser, rust):
    if input_digest(src, browser) != BROWSER_INPUTS:
        raise ValueError("Not a pristine pinned tree: browser patch input mismatch")
    if input_digest(src / "third_party/rust-toolchain", rust) != RUST_INPUTS:
        raise ValueError("Rust standard library source mismatch")
    for name, expected in DEPENDENCY_INPUTS.items():
        if digest((src / name).read_bytes()) != expected:
            raise ValueError(f"Dependency mismatch: {name}")


def git_apply(root, patch, reverse, check=False):
    args = ["git", "apply"]
    if reverse:
        args.append("--reverse")
    if check:
        args.append("--check")
    subprocess.run(args, cwd=root, input=patch, check=True)


def prepare(src, action):
    check_revision(src)
    out = src / "out/Cerulia"
    saved = out / "cerulia-ozone.patch"
    browser = (PORT / "browser.gn.patch").read_bytes()
    rust = (PORT / "rust-toolchain.gn.patch").read_bytes()
    pristine = action == "apply" or (action == "check" and not saved.exists())
    if pristine:
        if saved.exists():
            raise ValueError(f"Already prepared: {saved}; use gen or restore")
        inputs(src, browser, rust)
        original = ozone.read_inputs(src / ozone.SUBDIR)
        overlay = ozone.make_diff(original, ozone.make_changes(original)).encode()
    else:
        overlay = saved.read_bytes()
    patches = [(src, browser), (src / "third_party/rust-toolchain", rust)]
    for subdir in REVISIONS:
        if subdir != ".":
            patch = PORT / (Path(subdir).name + ".gn.patch")
            patches.append((src / subdir, patch.read_bytes()))
    patches.append((src, overlay))
    reverse = not pristine
    for root, patch in patches:
        git_apply(root, patch, reverse, check=True)
    if action == "check":
        print("pristine" if pristine else "prepared")
        return
    if action == "gen":
        generate(src, out)
        return
    # All patches are disjoint. Undo only patches applied by this call.
    changed = []
    try:
        for root, patch in patches:
            git_apply(root, patch, reverse)
            changed.append((root, patch))
        if reverse:
            inputs(src, browser, rust)
            ozone.read_inputs(src / ozone.SUBDIR)
            saved.unlink()
        else:
            out.mkdir(parents=True, exist_ok=True)
            with saved.open("xb") as stream:
                stream.write(overlay)
    except BaseException:
        for root, patch in reversed(changed):
            git_apply(root, patch, not reverse)
        raise


def validate_sdk(src, sdk):
    sdk = sdk.resolve(strict=True)
    if not (sdk / "bin/llvm-path").is_file() or not (sdk / "lib/crt.a").is_file():
        raise ValueError("Build the Chromium SDK, not the standalone Zig SDK")
    llvm = Path((sdk / "bin/llvm-path").read_text().strip())
    if not llvm.samefile(src / "third_party/llvm-build/Release+Asserts/bin"):
        raise ValueError("SDK compiler does not match this Chromium checkout")
    return sdk


def graph_sdk(src):
    """Recover the SDK from the generated commands, never execute their contents."""
    graph = src / "out/Cerulia/toolchain.ninja"
    # GN emits direct cc/c++ commands and invokes the linker via a wrapper.
    commands = graph.read_text(encoding="utf-8")
    tools = re.findall(r'(?m)^  command =[ \t]*(?:[^\n]*? -- )?"(/[^"\n]+)/bin/(cc|c\+\+|link)"[ \t]',
                       commands)
    roots = {root for root, _ in tools}
    if len(roots) != 1 or {tool for _, tool in tools} != {"cc", "c++", "link"}:
        raise ValueError("Cannot identify one Cerulia SDK in the graph; use prepare-build")
    sdk = validate_sdk(src, Path(roots.pop()))
    for name in ("bin/header-path", "include/runtime_abi.h", "include/__external_threading",
                 "lib/start.o", "lib/c.a", "lib/compiler_rt.a", "lib/user.ld"):
        if not (sdk / name).is_file():
            raise ValueError(f"Missing {sdk / name}; use prepare-build")
    llvm = src / "third_party/llvm-build/Release+Asserts/bin"
    for directory, names in ((sdk / "bin", ("cc", "c++", "link")),
                             (llvm, ("clang", "clang++", "ld.lld"))):
        for name in names:
            if not (directory / name).is_file() or not os.access(directory / name, os.X_OK):
                raise ValueError(f"Missing or non-executable: {directory / name}")
    headers = Path((sdk / "bin/header-path").read_text().strip())
    for name in ("x86-linux-musl", "generic-musl", "x86-linux-any", "any-linux-any"):
        if not headers.is_absolute() or not (headers / name).is_dir():
            raise ValueError(f"Missing Zig SDK headers: {headers / name}; use prepare-build")
    override = os.environ.get("CERULIA_SDK")
    if override and Path(override).resolve() != sdk:
        raise ValueError(f"Graph uses {sdk}, not {override}; unset CERULIA_SDK or use prepare-build")
    return sdk


def generate(src, out):
    sdk = validate_sdk(src, Path(os.environ["CERULIA_SDK"]))
    args = out / "args.gn"
    expected = (PORT / "args.gn").read_bytes()
    if args.exists() and args.read_bytes() != expected:
        raise ValueError(f"Refusing to overwrite local settings: {args}")
    if not args.exists():
        args.write_bytes(expected)
    cmd = ["nice", "-n", "15", "ionice", "-c", "3", "gn", "gen", "out/Cerulia",
           "--root-target=//chrome:chrome", "--threads=1", "--fail-on-unused-args"]
    subprocess.run(cmd, cwd=src, env=dict(os.environ, CERULIA_SDK=str(sdk)), check=True)
    # Reject an accidentally hosted graph even before compiling it.
    graph = (out / "obj/chrome/chrome_initial.ninja").read_text()
    for marker in ("--target=i686-unknown-none-elf", "-ffreestanding", "-mstack-alignment=16",
                   "chrome_main.o", "chrome_main_delegate.o", "chromium_abi_note.o"):
        if marker not in graph:
            raise ValueError(f"Missing native Chrome build input: {marker}")
    if "linux-gnu" in graph or " -lasound" in graph:
        raise ValueError("Unexpected Linux dependency in the target browser")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("check", "apply", "gen", "restore", "graph-sdk"))
    parser.add_argument("src", type=Path, help="dedicated Chromium src directory")
    args = parser.parse_args()
    try:
        checkout = args.src.resolve(strict=True)
        if args.action == "graph-sdk":
            print(graph_sdk(checkout))
        else:
            prepare(checkout, args.action)
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"{exc}\n")
