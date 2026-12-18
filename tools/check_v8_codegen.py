"""Check the pinned IA32 no-ICU/no-Wasm Torque output before compiling V8."""
import argparse
import ast
import gzip
import hashlib
from pathlib import Path, PurePosixPath
import re
import tarfile

from build_v8_base_memory import REV, SHA256

FEATURE_BUILTIN = "GetContinuationPreservedEmbedderData"
TORQUE_SPOT_CHECKS = (
    "torque-generated/builtin-definitions.h",
    "torque-generated/instance-types.h",
    "torque-generated/interface-descriptors.inc",
    "builtins-generated/bytecodes-builtins-list.h",
)


def source_files(archive):
    with archive.open("rb") as inp:
        if hashlib.file_digest(inp, "sha256").hexdigest() != SHA256:
            raise ValueError(f"V8 source does not match the pinned archive: {archive}")
    with tarfile.open(archive, "r:gz") as tar:
        with tar.extractfile(f"v8-{REV}/BUILD.bazel") as inp:
            text = inp.read().decode("utf-8")
    group = text.split('name = "noicu/torque_files",', 1)[1]
    # Select the unconditional list. The other arms are Wasm/DrumBrake.
    return ast.literal_eval(group.split("srcs = ", 1)[1].split(" + select(", 1)[0].strip())


def check_generated(files, output, *, continuation):
    needed = set(TORQUE_SPOT_CHECKS)
    for f in files:
        stem = PurePosixPath(f).with_suffix("")
        needed.update(f"torque-generated/{stem}{suffix}"
                      for suffix in ("-tq.cc", "-tq-csa.cc", "-tq-csa.h"))
    found = set()
    feature = False
    with gzip.open(output, "rb") as raw, tarfile.open(fileobj=raw, mode="r|") as tar:
        for item in tar:
            name = item.name.removeprefix("./")
            if name not in needed:
                continue
            if name in found or not item.isfile() or item.size <= 0:
                raise ValueError(f"duplicate or invalid generated file: {name}")
            found.add(name)
            if name == TORQUE_SPOT_CHECKS[0]:
                with tar.extractfile(item) as inp:
                    feature = bool(re.search(rb"\bTFJ\(" + FEATURE_BUILTIN.encode() + rb"\b", inp.read()))
    missing = sorted(needed - found)
    if missing:
        raise ValueError(f"{len(missing)} generated files missing; first: {missing[0]}")
    if feature != continuation:
        raise ValueError("V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA differs between Torque and C++")
    return len(found)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--v8-source", required=True, type=Path)
    p.add_argument("--generated", required=True, type=Path, help="tar.gz with the generated subdirectories")
    p.add_argument("--continuation", required=True, choices=("on", "off"),
                   help="the C++ configuration of V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA")
    a = p.parse_args()
    try:
        files = source_files(a.v8_source)
        n = check_generated(files, a.generated, continuation=a.continuation == "on")
    except (OSError, tarfile.TarError, ValueError) as exc:
        p.exit(1, f"{exc}\n")
    print(f"PASS: {n} required outputs for {len(files)} Torque inputs; continuation={a.continuation}")


if __name__ == "__main__":
    main()
