#!/usr/bin/env python3
"""Generate a Cerulia software-output patch against pinned Chromium headless files."""

import argparse
import difflib
import hashlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PIN = "82bd795da61f0e080e53c38503a3a74e0857fc86"
SUBDIR = "ui/ozone/platform/headless"
INPUTS = {
    "BUILD.gn": "6bff1d9da6632946813bf26a7622b3120d14549fb447a404b322e9ca415d102c",
    "headless_screen.cc": "a47f6d76c0a61e7a606166b83a65e03a34a4f7f7629befa37e34f546c089b481",
    "headless_window.cc": "0e8ded6c8b465cbb0beb2a5a997b4724b5070b09fa731e6100dab70773ff4e9b",
    "headless_window.h": "c466edf677d98bf26f8e4eb76528f7ab19c9edd31f47e622491a9085b95bc6a2",
    "headless_surface_factory.cc": "576a24fb16204e8c39feee93e2912109be9b3d0a030240350f3ee8713e12dc77",
    "ozone_platform_headless.cc": "254040186a4f4efbc5743ea77fb6ba3404df7782639459c41cf112d2ac2ac5de",
}
NEW_FILES = {
    "cerulia_software_canvas.cc": "ozone_port/cerulia_software_canvas.cc",
    "cerulia_software_canvas.h": "ozone_port/cerulia_software_canvas.h",
    "cerulia_runtime/pack_bgra.h": "ozone_port/pack_bgra.h",
    "cerulia_runtime/input_values.h": "ozone_port/input_values.h",
    "cerulia_runtime/desktop_surface.h": "desktop_surface.h",
    "cerulia_runtime/runtime_abi.h": "runtime_abi.h",
    "cerulia_runtime/runtime_threads.h": "runtime_threads.h",
}
FLAG = "CERULIA_OZONE_SOFTWARE_OUTPUT"


def replace_once(source: str, anchor: str, change: str) -> str:
    if source.count(anchor) != 1:
        raise ValueError("expected unique patch anchor: " + anchor)
    return source.replace(anchor, change, 1)


def read_inputs(path: Path) -> dict[str, str]:
    original = {}
    for name, expected in INPUTS.items():
        # Permit a Windows autocrlf checkout; Git blob hashes are for LF.
        data = (path / name).read_bytes().replace(b"\r\n", b"\n")
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"{path / name}: does not match Chromium {PIN}")
        original[name] = data.decode("utf-8")
    return original


def make_changes(original: dict[str, str]) -> dict[str, str]:
    modified = dict(original)
    marker = 'visibility = [ "//ui/ozone/*" ]'
    modified["BUILD.gn"] = replace_once(
        modified["BUILD.gn"], marker,
        marker + '\n\ndeclare_args() {\n  cerulia_ozone_software_output = current_os == "cerulia"\n}',
    )
    marker = '  defines = [ "OZONE_IMPLEMENTATION" ]'
    sources = "".join(f'      "{name}",\n' for name in sorted(NEW_FILES))
    modified["BUILD.gn"] = replace_once(
        modified["BUILD.gn"], marker,
        marker + '\n\n  if (cerulia_ozone_software_output && current_os == "cerulia") {\n'
        '    assert(current_cpu == "x86",\n'
        '           "Cerulia Ozone output requires the native x86 toolchain")\n'
        f'    defines += [ "{FLAG}=1" ]\n'
        f"    sources += [\n{sources}    ]\n  }}",
    )
    for name in ("headless_screen.cc", "headless_surface_factory.cc",
                 "headless_window.cc", "ozone_platform_headless.cc"):
        marker = f'#include "{SUBDIR}/{name[:-3]}.h"'
        modified[name] = replace_once(
            modified[name], marker, marker + f"\n\n#if defined({FLAG})\n"
            f'#include "{SUBDIR}/cerulia_software_canvas.h"\n#endif',
        )
    name = "headless_screen.cc"
    marker = "// By default headless screen has 1x1 size and 1.0 scale factor."
    modified[name] = replace_once(
        modified[name], marker, f"#if !defined({FLAG})\n" + marker,
    )
    marker = "std::vector<HeadlessScreenInfo> GetScreenInfo() {"
    modified[name] = replace_once(
        modified[name], marker, "#endif\n\n" + marker + f"\n#if defined({FLAG})\n"
        "  const gfx::Size work_area = GetCeruliaWorkAreaSize();\n"
        "  CHECK(!work_area.IsEmpty());\n"
        "  return {HeadlessScreenInfo({.bounds = gfx::Rect(work_area),\n"
        "                              .device_pixel_ratio = 1.0f})};\n#else",
    )
    marker = "  return screen_info;\n}"
    modified[name] = replace_once(
        modified[name], marker, "  return screen_info;\n#endif\n}",
    )
    marker = '#include "base/check_deref.h"'
    modified[name] = replace_once(
        modified[name], marker, f'#if defined({FLAG})\n#include "base/check.h"\n#endif\n' + marker,
    )
    name = "headless_surface_factory.cc"
    marker = "  return std::make_unique<FileSurface>(GetPathForWidget(base_path_, widget));"
    modified[name] = replace_once(
        modified[name], marker, f"#if defined({FLAG})\n"
        "  return CreateCeruliaSoftwareCanvas(widget);\n#else\n" + marker + "\n#endif",
    )
    name = "headless_window.h"
    marker = "  gfx::AcceleratedWidget widget() const { return widget_; }"
    modified[name] = replace_once(
        modified[name], marker, marker + "\n\n"
        "  base::WeakPtr<HeadlessWindow> GetCeruliaWeakPtr() { return GetWeakPtr(); }\n"
        "  PlatformWindowDelegate* GetCeruliaDelegate() { return delegate(); }",
    )
    name = "headless_window.cc"
    marker = "  widget_ = manager_->AddWindow(this);"
    modified[name] = replace_once(
        modified[name], marker, marker + f"\n#if defined({FLAG})\n"
        "  RegisterCeruliaWindow(widget_, GetCeruliaWeakPtr());\n#endif",
    )
    marker = "  manager_->RemoveWindow(widget_, this);"
    modified[name] = replace_once(
        modified[name], marker, f"#if defined({FLAG})\n"
        "  ForgetCeruliaWindow(widget_);\n#endif\n" + marker,
    )
    name = "ozone_platform_headless.cc"
    marker = "  bool InitializeUI(const InitParams& params) override {"
    modified[name] = replace_once(
        modified[name], marker, marker + f"\n#if defined({FLAG})\n"
        "    if (!HasCeruliaSoftwareOutput())\n      return false;\n#endif",
    )
    marker = "      PlatformWindowInitProperties properties) override {"
    modified[name] = replace_once(
        modified[name], marker, marker + f"\n#if defined({FLAG})\n"
        "    CHECK(BindCeruliaSoftwareOutputToUI());\n#endif",
    )
    marker = '#include "base/files/file_path.h"'
    modified[name] = replace_once(
        modified[name], marker, f'#if defined({FLAG})\n#include "base/check.h"\n#endif\n' + marker,
    )
    for name, path in NEW_FILES.items():
        modified[name] = (ROOT / "user" / path).read_text(encoding="utf-8")
    return modified


def make_diff(original: dict[str, str], modified: dict[str, str]) -> str:
    output = [
        f"Cerulia software output bring-up for Chromium {PIN}\n",
        f"Upstream context is BSD-licensed: https://github.com/chromium/chromium/blob/{PIN}/LICENSE\n\n",
    ]
    for name in sorted(modified):
        path = f"{SUBDIR}/{name}"
        output.extend(difflib.unified_diff(
            original.get(name, "").splitlines(keepends=True),
            modified[name].splitlines(keepends=True),
            f"a/{path}" if name in original else "/dev/null",
            f"b/{path}",
        ))
    return "".join(output)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--headless-src", required=True, type=Path,
                        help=f"pristine Chromium {SUBDIR} directory")
    parser.add_argument("--out", required=True, type=Path, help="new output patch file")
    args = parser.parse_args()
    try:
        original = read_inputs(args.headless_src)
        patch = make_diff(original, make_changes(original))
        with args.out.open("x", encoding="utf-8", newline="\n") as stream:
            stream.write(patch)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
