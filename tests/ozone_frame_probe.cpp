// Exercises the packed frame transport. Not a Chromium executable.
#include "desktop_surface.h"
#include "ozone_port/input_values.h"
#include "ozone_port/pack_bgra.h"
#include "runtime_crt.h"
#include "../kernel/keyboard.h"

namespace {
constexpr size_t kWidth = 256, kHeight = 128;
constexpr size_t kLargeWidth = 352, kLargeHeight = 192, kPad = 12;
constexpr size_t kSpan = (kLargeWidth * 4 + kPad) * kLargeHeight - kPad;
uint8_t source[kSpan];
uint32_t pixels[kLargeWidth * kLargeHeight];

bool check_input_values() {
    using cerulia_ozone::DecodeKey;
    using cerulia_ozone::WheelOffset;
    for (int c = ' '; c <= '~'; ++c) {
        const auto key = DecodeKey(c);
        if (!key.vkey || key.character != static_cast<unsigned>(c)) return false;
    }
    return DecodeKey('g').vkey == 'G' && !DecodeKey('g').shift &&
           DecodeKey('G').shift && DecodeKey('@').vkey == '2' && DecodeKey('@').shift &&
           DecodeKey('?').vkey == 0xbf && DecodeKey('?').shift &&
           DecodeKey(KEY_UP).vkey == 0x26 && DecodeKey(KEY_END).vkey == 0x23 &&
           DecodeKey(KEY_F12).vkey == 0x7b && DecodeKey(KEY_ALT_TAB).vkey == 0 &&
           DecodeKey(0xe4b8ad).vkey == 0 && DecodeKey(0).vkey == 0 &&
           WheelOffset(1, 120) == 120 && WheelOffset(-1, 120) == -120 &&
           WheelOffset(-2147483647 - 1, 120) == -960 && WheelOffset(2147483647, 120) == 960;
}

bool check_packing() {
    const uint8_t input[] = {
        0x19, 0x42, 0x83, 0xff, 0xda, 0xca, 0xba, 0xaa,
        0x11, 0x22, 0x33, 0xf0,
    };
    uint32_t packed[] = {0, 0};
    size_t bytes = 0;
    using cerulia_ozone::FrameBytes;
    using cerulia_ozone::PackBgra;
    return FrameBytes(1, 2, &bytes) && bytes == 8 &&
           !FrameBytes(0, 2, &bytes) && !FrameBytes(2, 0, &bytes) &&
           !FrameBytes(SIZE_MAX, 2, &bytes) && !FrameBytes(1, 2, nullptr) &&
           !PackBgra(input, sizeof(input), 3, 1, 2, packed, sizeof(packed)) &&
           !PackBgra(input, sizeof(input) - 1, 8, 1, 2, packed, sizeof(packed)) &&
           !PackBgra(input, sizeof(input), 8, 1, 2, packed, sizeof(packed) - 1) &&
           packed[0] == 0 && packed[1] == 0 &&
           PackBgra(input, sizeof(input), 8, 1, 2, packed, sizeof(packed)) &&
           packed[0] == 0xff834219u && packed[1] == 0xf0332211u;
}

int paint(uint32_t color, size_t width = kWidth, size_t height = kHeight) {
    const size_t stride = width * 4 + kPad;
    const size_t bytes = width * height * 4;
    for (size_t y = 0; y < height; ++y) {
        uint8_t* row = source + y * stride;
        for (size_t x = 0; x < width * 4; x += 4) {
            row[x] = color;
            row[x + 1] = color >> 8;
            row[x + 2] = color >> 16;
            row[x + 3] = 0xff;
        }
        if (y + 1 < height)
            for (size_t x = width * 4; x < stride; ++x) row[x] = 0xff;
    }
    if (!cerulia_ozone::PackBgra(source, stride * height - kPad, stride, width,
                               height, pixels, bytes))
        return -1;
    for (size_t i = 0; i < width * height; ++i)
        if (pixels[i] != (color | 0xff000000u)) return -1;
    return cerulia_desktop_present(pixels, bytes);
}
}  // namespace

extern "C" int main(int, char**, char**) {
    if (!check_packing() || !check_input_values()) return 4;
    const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_DESKTOP_SURFACE)) return 77;
    cerulia_desktop_limits_t limits{};
    const int limit_status = cerulia_desktop_limits(&limits);
    if (limit_status != 0) {
        // In a shell neither operation may succeed. Distinguish a kernel
        // that wrongly accepts OPEN without a working LIMITS request.
        return cerulia_desktop_open(kWidth, kHeight) == -1 ? 5 : 20;
    }
    if (limits.width < kLargeWidth || limits.height < kLargeHeight ||
        cerulia_desktop_limits(nullptr) != -1 ||
        cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_LIMITS,
                      reinterpret_cast<uintptr_t>(&limits), sizeof(limits) - 1) != -1 ||
        cerulia_desktop_resize(kWidth, kHeight) != -1)
        return 21;
    if (cerulia_desktop_open(kWidth, kHeight) != 0) return 5;
    if (paint(0x00ff0000u)) return 8;
    unsigned handled = 0;
    for (;;) {
        cerulia_desktop_event_t event{};
        const int rc = cerulia_desktop_event(&event, 250);
        if (rc < 0) break;
        if (rc == 0) continue;
        if (event.kind == CERULIA_DESK_KEY &&
            cerulia_ozone::DecodeKey(event.value).character == 'g') {
            handled |= 1;
            if (paint(0x0000ff00u)) return 9;
        }
        if (event.kind == CERULIA_DESK_CLICK && event.x == 40 && event.y == 32) {
            handled |= 2;
            if (paint(0x000000ffu)) return 10;
        }
        if (event.kind != CERULIA_DESK_KEY) continue;
        switch (event.value) {
            case 'r':
                if (handled != 3 ||
                    cerulia_desktop_resize(kLargeWidth, kLargeHeight) ||
                    cerulia_desktop_present(pixels, kWidth * kHeight * 4) != -1 ||
                    cerulia_desktop_resize(limits.width + 1, kLargeHeight) != -1)
                    return 22;
                handled |= 4;
                break;
            case 't':
                if (!(handled & 4) || paint(0x00ffff00u, kLargeWidth, kLargeHeight))
                    return 23;
                handled |= 8;
                break;
            case 's':
                if (!(handled & 8) || cerulia_desktop_resize(kWidth, kHeight) ||
                    paint(0x00ff0000u))
                    return 24;
                handled |= 16;
                break;
            case 'p':
                if (!(handled & 16) || cerulia_desktop_resize(kLargeWidth, kLargeHeight))
                    return 25;
                // Close with unpainted resize frames outstanding.
                handled |= 32;
                break;
        }
    }
    if (handled != 3 && handled != 63) return 11;
    const char name[] = "SURFACE.OK", marker[] = "focused keyboard and pointer\n";
    const int fd = cerulia_call3(5, reinterpret_cast<uintptr_t>(name), 0x241, 0);
    if (fd < 0) return 12;
    if (cerulia_call3(1, fd, reinterpret_cast<uintptr_t>(marker), sizeof(marker) - 1) !=
        sizeof(marker) - 1)
        return 13;
    return cerulia_call3(6, fd, 0, 0) != 0;
}
