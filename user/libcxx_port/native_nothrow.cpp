// The normal Cerulia allocation operators terminate on failure. The nonthrowing
// overloads must use the underlying heap directly and return a null pointer.
#include <cstdlib>
#include <new>

namespace std { const nothrow_t nothrow{}; }

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    return std::malloc(n ? n : 1);
}
void* operator new[](std::size_t n, const std::nothrow_t& tag) noexcept {
    return ::operator new(n, tag);
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    const auto alignment = static_cast<std::size_t>(a);
    std::size_t rounded;
    if (!alignment || (alignment & (alignment - 1)) ||
        __builtin_add_overflow(n ? n : 1, alignment - 1, &rounded))
        return nullptr;
    return std::aligned_alloc(alignment, rounded & ~(alignment - 1));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t& tag) noexcept {
    return ::operator new(n, a, tag);
}
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
