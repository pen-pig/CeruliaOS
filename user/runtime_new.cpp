/* Optional no-exceptions C++ allocation operators. On OOM, throwing new
 * cannot recover without an exception runtime, so terminate instead of
 * returning a null pointer that callers assume is non-null. */
#include "runtime_crt.h"

namespace std { enum class align_val_t : size_t; }

static void *new_bytes(size_t size, size_t align) {
    if (!size) size = 1;
    void *result = nullptr;
    if (!align) {
        result = malloc(size);
    } else {
        size_t rounded;
        if (!__builtin_add_overflow(size, align - 1u, &rounded))
            result = aligned_alloc(align, rounded & ~(align - 1u));
    }
    if (!result) abort();
    return result;
}

void *operator new(size_t size) { return new_bytes(size, 0); }
void *operator new[](size_t size) { return new_bytes(size, 0); }
void *operator new(size_t size, std::align_val_t a) { return new_bytes(size, (size_t)a); }
void *operator new[](size_t size, std::align_val_t a) { return new_bytes(size, (size_t)a); }
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }
void operator delete(void *p, std::align_val_t) noexcept { free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { free(p); }
void operator delete(void *p, size_t, std::align_val_t) noexcept { free(p); }
void operator delete[](void *p, size_t, std::align_val_t) noexcept { free(p); }
