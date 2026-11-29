/* Symbols that a freestanding C/C++ compiler may emit for aggregate ops. */
#include <stddef.h>
#include <stdint.h>

void *memset(void *dst, int value, size_t bytes) {
    unsigned char *d = dst;
    for (size_t i = 0; i < bytes; ++i) d[i] = (unsigned char)value;
    return dst;
}

void *memcpy(void *restrict dst, const void *restrict src, size_t bytes) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    for (size_t i = 0; i < bytes; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t bytes) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if ((uintptr_t)d <= (uintptr_t)s) {
        for (size_t i = 0; i < bytes; ++i) d[i] = s[i];
    } else {
        while (bytes) { --bytes; d[bytes] = s[bytes]; }
    }
    return dst;
}

int memcmp(const void *lhs, const void *rhs, size_t bytes) {
    const unsigned char *a = lhs, *b = rhs;
    for (size_t i = 0; i < bytes; ++i)
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    return 0;
}
