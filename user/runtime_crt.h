#ifndef CERULIA_RUNTIME_CRT_H
#define CERULIA_RUNTIME_CRT_H

#include <stddef.h>
#include "runtime_threads.h"
#ifdef CERULIA_USE_STDLIB_DECLS
#include <stdlib.h> /* declarations only; symbols still come from the Cerulia CRT */
#endif

#ifdef __cplusplus
extern "C" {
#define CERULIA_NOEXCEPT noexcept
#else
#define CERULIA_NOEXCEPT
#endif

/* Native static runtime; link runtime_start.o instead of legacy crt0.o.
 * The application supplies main with C linkage, even in freestanding C++. */
int main(int argc, char **argv, char **envp);
extern char **environ;
/* Absolute name supplied by the native launcher; NULL for relative argv[0]. */
const char *cerulia_executable_path(void);
#ifndef CERULIA_USE_STDLIB_DECLS
void *malloc(size_t bytes) CERULIA_NOEXCEPT;
void *aligned_alloc(size_t alignment, size_t bytes) CERULIA_NOEXCEPT;
void *calloc(size_t count, size_t bytes) CERULIA_NOEXCEPT;
void *realloc(void *old, size_t bytes) CERULIA_NOEXCEPT;
void free(void *ptr) CERULIA_NOEXCEPT;
int atexit(void (*fn)(void)) CERULIA_NOEXCEPT;
__attribute__((noreturn)) void exit(int code) CERULIA_NOEXCEPT;
__attribute__((noreturn)) void _Exit(int code) CERULIA_NOEXCEPT;
__attribute__((noreturn)) void abort(void) CERULIA_NOEXCEPT;
#endif

/* Like cerulia_thread_start, but drains this thread's C++ TLS destructors
 * on a normal return. The start packet already passed to the kernel is
 * still owned by the caller and must outlive the worker. */
int cerulia_cxx_thread_start(void *stack, const cerulia_thread_start_t *start);
__attribute__((noreturn)) void cerulia_cxx_thread_exit(uint32_t code);

#ifdef __cplusplus
}
#endif
#undef CERULIA_NOEXCEPT
#endif
