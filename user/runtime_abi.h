#ifndef CERULIA_RUNTIME_ABI_H
#define CERULIA_RUNTIME_ABI_H

/* Cerulia i686 native ABI (int 0x80, number in EAX, result in EAX).
 * No arguments. These bits describe what the OS actually supports, not
 * just what CPUID advertises. Unknown bits must be ignored. */
#define SYS_RUNTIME_CAPS 48u
#define RUNTIME_CAP_X87  0x01u
#define RUNTIME_CAP_SSE  0x02u
#define RUNTIME_CAP_SSE2 0x04u
#define RUNTIME_CAP_ANON_VM 0x08u
#define RUNTIME_CAP_SHARED_VM 0x10u
#define RUNTIME_CAP_GS_TLS    0x20u
#define RUNTIME_CAP_WAIT_WORD 0x40u
#define RUNTIME_CAP_THREADS   0x80u /* native compute threads, not pthreads */
#define RUNTIME_CAP_ELF_TLS   0x100u /* automatic static i386 local-exec TLS */
#define RUNTIME_CAP_ATOMIC_WAIT 0x200u /* native sync and monotonic ticks */
#define RUNTIME_CAP_WIDE_ELF    0x400u /* static ELF in a multi-PDE user image window */
#define RUNTIME_CAP_SCATTER_ELF 0x800u /* PT_LOAD and fork need not use runs of physical pages */
#define RUNTIME_CAP_THREADED_VM_ALLOC 0x1000u /* leader and workers may add mappings */
#define RUNTIME_CAP_VM_RESERVATION 0x2000u /* sparse private VM and subrange permissions */
#define RUNTIME_CAP_VM_PAGE_ALLOCATOR 0x4000u /* materialize/park mixed ranges and trim tails */
#define RUNTIME_CAP_REALTIME_MS 0x8000u /* RTC + monotonic UTC estimate */

/* Native anonymous VM, not Linux mmap ABI. A new region is zeroed; fork
 * makes a private copy unless allocated with RUNTIME_VM_SHARED.
 * Only complete regions can be released or protected.
 * Conventional 32-bit paging does not provide execute-disable. */
#define SYS_VM_ALLOC   49u  /* EBX=bytes, ECX=flags; returns base or -1. */
#define SYS_VM_RELEASE 50u  /* EBX=region base; returns 0 or -1. */
#define SYS_VM_PROTECT 51u  /* EBX=region base, ECX=flags; returns 0 or -1. */
#define RUNTIME_VM_READ_ONLY 1u /* otherwise readable and writable */
#define RUNTIME_VM_SHARED    2u /* allocation-only; inherited through fork */

/* EBX=base, ECX=bytes. The negative-return convention is unchanged.
 * Success returns the selector to load into GS. (0,0) clears the window
 * and returns the standard user-data selector instead. This is a native
 * forward TLS window, not Linux set_thread_area. It cannot replace the
 * automatic GS descriptor of a program with nonempty PT_TLS. */
#define SYS_TLS_SET 52u
#define RUNTIME_TLS_MAX_BYTES 0x100000u

/* Wait on an aligned word in an inherited shared or same-process anonymous
 * mapping, matched by backing page. EBX=address, ECX=expected, EDX=timeout ms (0 forever).
 * Result: 0 wake, 1 value changed before waiting, 2 timeout, -1 invalid.
 * The caller must recheck its condition after any wake. WAKE takes only EBX
 * and wakes all current waiters; its return value is 0 or -1. */
#define SYS_WAIT_WORD 53u
#define SYS_WAKE_WORD 54u

/* Only the process leader may create/join workers. EBX=entry, ECX=base of
 * a writable private anonymous region reserved as stack, EDX=opaque arg.
 * Entry uses i386 cdecl alignment/argument; it must call THREAD_EXIT, not
 * return. New workers start with a fresh FPU context and a fresh ELF TLS
 * block if needed; workers in a non-TLS image start with a flat GS.
 * CREATE returns a positive TID or -1. No fd/network syscalls on workers.
 * VM release/protect and fork are disabled while any worker runs. */
#define SYS_THREAD_CREATE 55u
#define RUNTIME_THREAD_MIN_STACK 0x4000u
/* EBX=TID, ECX=optional uint32_t exit code pointer. Returns TID or -1. */
#define SYS_THREAD_JOIN 56u
/* EBX=exit code, low 8 bits. Does not return. Worker faults report 128+vector. */
#define SYS_THREAD_EXIT 57u
/* No args; unlike SYS_GETPID, returns the individual scheduler task ID. */
#define SYS_GETTID 58u
/* No args. Includes the minimum usable stack plus any static TLS overhead. */
#define SYS_THREAD_STACK_BYTES 59u

/* Like WAIT_WORD, also accepts naturally aligned words in the caller's
 * ordinary ELF/static/stack memory and private mappings. These keys use
 * the backing frame; only inherited shared mappings work across processes. */
#define SYS_ATOMIC_WAIT32 60u
/* EBX=address, ECX=max sleepers to wake (nonzero). Returns number woken
 * or -1 for invalid input. Does not change the word. */
#define SYS_ATOMIC_WAKE32 61u
/* EBX=pointer to uint64_t, milliseconds since boot at nominal PIT rate.
 * Returns 0 or -1. This is monotonic time, not the wall-clock time. */
#define SYS_MONOTONIC_MS 62u

/* Private anonymous reservations, separate from SYS_VM_ALLOC. All lengths
 * and addresses are page-aligned. No physical pages consumed on reserve.
 * EBX=bytes, ECX=power-of-two alignment >= 4096, EDX=exact base or zero.
 * Returns base or -1; never replaces an existing mapping. */
#define SYS_VM_RESERVE 63u
/* EBX=address, ECX=bytes, EDX=0 (RW) or RUNTIME_VM_READ_ONLY.
 * Commit only previously uncommitted pages, zero-filled; return 0/-1.
 * Protect only committed pages and preserve contents; return 0/-1. */
#define SYS_VM_COMMIT 64u
#define SYS_VM_PROTECT_RANGE 65u
/* EBX=address, ECX=bytes, EDX=0. Removes backing but keeps the reservation;
 * repeat on uncommitted pages succeeds. SYS_VM_RELEASE frees the reservation.
 * Like whole-region protect/release, protect/decommit require no live workers. */
#define SYS_VM_DECOMMIT 66u

/* EBX=base, ECX=bytes, EDX=flags. Set access on a private reservation:
 * 0 / READ_ONLY restores backed pages and zero-fills missing pages;
 * NO_ACCESS hides the backing without discarding it. All-or-nothing. */
#define SYS_VM_SET_ACCESS 67u
#define RUNTIME_VM_NO_ACCESS 4u
/* EBX=reservation base, ECX=current size, EDX=new size (0 frees it).
 * A backed range cannot be trimmed by a worker or while workers run. */
#define SYS_VM_TRIM 68u
/* EBX=pointer to uint64_t. Returns 0 or -1 (including missing RTC).
 * UTC Unix milliseconds when the CMOS offset is configured correctly. */
#define SYS_REALTIME_MS 69u
#define RUNTIME_VM_BASE 0x40000000u
#define RUNTIME_VM_END  0x48000000u

#endif
