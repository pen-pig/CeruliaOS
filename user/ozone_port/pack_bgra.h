#ifndef CERULIA_OZONE_PACK_BGRA_H
#define CERULIA_OZONE_PACK_BGRA_H

#include <stddef.h>
#include <stdint.h>

namespace cerulia_ozone {

// On little-endian IA32 the desktop's 0x00RRGGBB layout can take Skia
// BGRA8888 unchanged; the alpha byte is ignored by the compositor.
inline bool FrameBytes(size_t width, size_t height, size_t* bytes) {
    if (!bytes || !width || !height || width > SIZE_MAX / 4u / height) return false;
    *bytes = width * height * 4u;
    return true;
}

// Source and destination must not overlap. Source need not include padding
// after its last row (which is also true for a SkPixmap).
inline bool PackBgra(const void* src, size_t src_bytes, size_t stride,
                     size_t width, size_t height, void* dst, size_t dst_bytes) {
    size_t packed;
    if (!src || !dst || !FrameBytes(width, height, &packed) || packed > dst_bytes)
        return false;
    const size_t row = width * 4u;
    if (stride < row || src_bytes < row || height - 1u > (src_bytes - row) / stride)
        return false;
    const auto* in = static_cast<const unsigned char*>(src);
    auto* out = static_cast<unsigned char*>(dst);
    for (size_t y = 0; y < height; ++y) {
        __builtin_memcpy(out + y * row, in + y * stride, row);
    }
    return true;
}
}  // namespace cerulia_ozone
#endif
