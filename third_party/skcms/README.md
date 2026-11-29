# Chromium-pinned Skia skcms

- Chromium revision: `82bd795da61f0e080e53c38503a3a74e0857fc86`
  ([DEPS](https://chromium.googlesource.com/chromium/src/+/82bd795da61f0e080e53c38503a3a74e0857fc86/DEPS)).
- Its Skia revision: `61778decce68b2ffe1da862f16b0c535a6526e3f`
  ([modules/skcms](https://skia.googlesource.com/skia/+/61778decce68b2ffe1da862f16b0c535a6526e3f/modules/skcms/)).
- `upstream/` contains the unmodified baseline sources used for the portable
  scalar build. `LICENSE` is the upstream Skia BSD license. `SHA256SUMS`
  covers the original license and every upstream file compiled or included here.

No network access, system libc, SIMD-specific backends, or host display is
needed to build or run this target. The guest integration and limited C
header shim are outside the vendor directory, in `user/skcms_port/`.
This is the color-management component only, not an HTML renderer.
