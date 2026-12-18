#include <__verbose_abort>
#include "runtime_crt.h"

_LIBCPP_BEGIN_NAMESPACE_STD
[[noreturn]] void __libcpp_verbose_abort(const char* format, ...) _LIBCPP_VERBOSE_ABORT_NOEXCEPT {
    // No printf runtime. Preserve the diagnostic template verbatim and fail
    // closed. A compute worker may not write to stderr; it still terminates.
    constexpr char prefix[] = "Cerulia libc++ fatal diagnostic (unformatted): ";
    cerulia_call3(1, 2, (uintptr_t)prefix, sizeof(prefix) - 1);
    if (format != nullptr) {
        size_t len = 0;
        while (len < 512 && format[len]) ++len;
        cerulia_call3(1, 2, (uintptr_t)format, len);
    }
    abort();
}
_LIBCPP_END_NAMESPACE_STD

// This CRT is exception-free (including every linked C++ archive).
#ifdef __cpp_exceptions
#error "Use libc++abi, not this adapter, when exceptions are enabled"
#endif
namespace std {
int uncaught_exceptions() noexcept { return 0; }
[[noreturn]] void __throw_bad_alloc() { abort(); }
}
_LIBCPP_BEGIN_NAMESPACE_STD
[[noreturn]] void __throw_runtime_error(const char* msg) {
    std::__libcpp_verbose_abort(msg);
}
_LIBCPP_END_NAMESPACE_STD
