"""Inspect the pinned V8 non-zlib IA32 snapshot envelope; never deserialize it."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

PIN = "9172040972f8859c52faca4cad2c0eb54fb673c9"
FIRST_CONTEXT_SLOT = 88


def checksum(data) -> int:
    """Pinned snapshot-utils.cc non-zlib byte-wise Fletcher-32."""
    a = b = 0
    for byte in data:
        a = (a + byte) % 65535
        b = (b + a) % 65535
    return (b << 16) | a


def describe(data: bytes) -> dict:
    view = memoryview(data)
    if not 92 <= len(data) <= 0x7fff_ffff:
        raise ValueError("truncated or oversized IA32 snapshot")
    contexts, rehash, all_sum, ro_sum = struct.unpack_from("<4I", data)
    if not 1 <= contexts <= (len(data) - FIRST_CONTEXT_SLOT) // 4 or rehash not in (0, 1):
        raise ValueError("invalid context count or rehash flag")
    head = FIRST_CONTEXT_SLOT + contexts * 4  # pointer alignment is four on IA32
    version_bytes = data[16:80]
    version, nul, padding = version_bytes.partition(b"\0")
    if not version or not nul or any(padding) or not all(0x20 <= c <= 0x7e for c in version):
        raise ValueError("malformed V8 version field")
    startup, shared = struct.unpack_from("<2I", data, 80)
    sections = [head, startup, shared]
    sections.extend(x[0] for x in struct.iter_unpack("<I", view[FIRST_CONTEXT_SLOT:head]))
    sections.append(len(data))
    if any(end - start < 12 for start, end in zip(sections, sections[1:])):
        raise ValueError("out-of-order, truncated or empty snapshot section")
    if checksum(view[12:]) != all_sum or checksum(view[head:startup]) != ro_sum:
        raise ValueError("snapshot checksum mismatch (this port expects non-zlib Fletcher-32)")
    return {
        "layout_reference_revision": PIN, "format": "ia32-fletcher32", "version": version.decode("ascii"),
        "contexts": contexts, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(),
        "section_bytes": [end - start for start, end in zip(sections, sections[1:])],
    }


def write_policy(info: dict, out: Path) -> None:
    digest = bytes.fromhex(info["sha256"])
    if len(digest) != 32:
        raise ValueError("expected a SHA-256 digest")
    text = ", ".join(f"0x{byte:02x}" for byte in digest)
    out.write_text(
        "// Trusted snapshot selected by the native build, NOT a guest-side whitelist.\n"
        "#define CERULIA_V8_SNAPSHOT_POLICY 1\n"
        f"static const unsigned kCeruliaSnapshotSize = {info['bytes']}u;\n"
        f"static const unsigned char kCeruliaSnapshotSha256[32] = {{{text}}};\n",
        encoding="ascii", newline="\n",
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("blob", type=Path)
    p.add_argument("--embedded-src", type=Path, help="record its separate hash, not proof of a matching engine")
    a = p.parse_args()
    try:
        info = describe(a.blob.read_bytes())
        if a.embedded_src:
            with a.embedded_src.open("rb") as src:
                info["embedded_src_sha256"] = hashlib.file_digest(src, "sha256").hexdigest()
        print(json.dumps(info, indent=2))
    except (OSError, ValueError) as exc:
        p.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
