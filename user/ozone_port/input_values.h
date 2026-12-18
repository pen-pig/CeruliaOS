#ifndef CERULIA_OZONE_INPUT_VALUES_H
#define CERULIA_OZONE_INPUT_VALUES_H

namespace cerulia_ozone {

// This ABI supplies a translated US-ASCII character or a Cerulia special
// key, not a physical key or a modifier snapshot. vkey uses Chromium's
// Windows-compatible KeyboardCode values.
struct KeyValue {
    int vkey;
    unsigned character;
    bool shift;
};

inline KeyValue DecodeKey(int key) {
    if (key >= 'a' && key <= 'z') return {key - 'a' + 'A', static_cast<unsigned>(key), false};
    if (key >= 'A' && key <= 'Z') return {key, static_cast<unsigned>(key), true};
    if (key >= '0' && key <= '9') return {key, static_cast<unsigned>(key), false};
    if (key >= -18 && key <= -7) return {0x70 + (-7 - key), 0, false};
    switch (key) {
        case -1: return {0x26, 0, false};  // Up
        case -2: return {0x28, 0, false};  // Down
        case -3: return {0x25, 0, false};  // Left
        case -4: return {0x27, 0, false};  // Right
        case -5: return {0x21, 0, false};  // Page Up
        case -6: return {0x22, 0, false};  // Page Down
        case -20: return {0x24, 0, false}; // Home
        case -21: return {0x23, 0, false}; // End
        case '\n': case '\r': return {0x0d, 0, false};
        case '\t': return {0x09, 0, false};
        case '\b': return {0x08, 0, false};
        case 0x1b: return {0x1b, 0, false};
        case 0x7f: return {0x2e, 0, false};
        case ' ': return {0x20, ' ', false};
    }
    constexpr char plain[] = "`-=[]\\;',./";
    constexpr char shifted[] = "~_+{}|:\"<>?";
    constexpr int vkeys[] = {0xc0, 0xbd, 0xbb, 0xdb, 0xdd, 0xdc,
                             0xba, 0xde, 0xbc, 0xbe, 0xbf};
    static_assert(sizeof(plain) == sizeof(shifted) &&
                  sizeof(plain) == sizeof(vkeys) / sizeof(vkeys[0]) + 1);
    for (unsigned i = 0; i + 1 < sizeof(plain); ++i) {
        if (key == plain[i] || key == shifted[i])
            return {vkeys[i], static_cast<unsigned>(key), key == shifted[i]};
    }
    constexpr char digit_shifted[] = ")!@#$%^&*(";
    for (int i = 0; i < 10; ++i) {
        if (key == digit_shifted[i]) return {'0' + i, static_cast<unsigned>(key), true};
    }
    return {};
}

// Avoid signed overflow on a bad event and cap scroll bursts.
inline int WheelOffset(int steps, int positive_units_per_step) {
    if (steps < -8) steps = -8;
    if (steps > 8) steps = 8;
    return steps * positive_units_per_step;
}
}  // namespace cerulia_ozone

#endif
