#ifndef CERULIA_RUNTIME_ABI_H
#define CERULIA_RUNTIME_ABI_H

/* Cerulia i686 native ABI (int 0x80, number in EAX, result in EAX).
 * No arguments. These bits describe what the OS actually supports, not
 * just what CPUID advertises. Unknown bits must be ignored. */
#define SYS_RUNTIME_CAPS 48u
#define RUNTIME_CAP_VM_ALIAS 0x800000u /* same-process shared mapping views */
#define RUNTIME_CAP_VM_EDIT 0x400000u /* pinned, thread-safe sparse range edits */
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
#define RUNTIME_CAP_VM_FILE_RO 0x10000u /* immutable private file slices */
#define RUNTIME_CAP_VM_RELEASE_TAIL 0x20000u /* release sparse reservation suffix by address */
#define RUNTIME_CAP_DESKTOP_SURFACE 0x40000u /* desktop-launched software window */
#define RUNTIME_CAP_STACK_BOUNDS 0x80000u /* current ELF thread's usable stack */
#define RUNTIME_CAP_MEMORY_INFO 0x100000u /* system-wide physical page counts */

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

#define RUNTIME_CAP_THREAD_GROUP 0x200000u /* nested create/join and nonblocking join */
/* With THREAD_GROUP workers can create/join peers under the same process
 * leader. Older kernels allow only the leader. EBX=entry, ECX=base of
 * a writable private anonymous region reserved as stack, EDX=opaque arg.
 * Entry uses i386 cdecl alignment/argument; it must call THREAD_EXIT, not
 * return. New workers start with a fresh FPU context and a fresh ELF TLS
 * block if needed; workers in a non-TLS image start with a flat GS.
 * CREATE returns a positive TID or -1. Workers may stat/map immutable
 * files but cannot manipulate the kernel fd table or network sockets.
 * VM release/protect and fork are disabled while any worker runs. */
#define SYS_THREAD_CREATE 55u
#define RUNTIME_THREAD_MIN_STACK 0x4000u
/* EBX=TID, ECX=optional uint32_t exit code pointer. EDX=0 blocks;
 * NONBLOCK returns 0 for a live worker. TID on collection, -1 on error. */
#define RUNTIME_JOIN_NONBLOCK 1u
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
/* EBX=NUL-terminated path, ECX=4 KiB-aligned byte offset, EDX=length.
 * Requires a nonempty range wholly inside the file. Returns base or -1.
 * Eager, private snapshot; rounded tail is zero. Release by base with VM_RELEASE. */
#define SYS_VM_MAP_FILE_RO 70u
/* EBX=start of suffix, ECX=bytes, EDX=0. Like VM_TRIM, but callers need
 * not keep the base and prior size. Must end at a single reservation's end. */
#define SYS_VM_RELEASE_TAIL 71u
#define SYS_DESKTOP_SURFACE 72u /* see desktop_surface.h for operations */
/* EBX=writable runtime_stack_bounds_t*, ECX=EDX=0. Bounds are [low, high),
 * excluding ELF TLS and its alignment padding. Supports leaders and workers. */
#define SYS_STACK_BOUNDS 73u
typedef struct {
    unsigned int low, high;
} runtime_stack_bounds_t;
/* EBX=writable runtime_memory_info_t*, ECX=EDX=0. Physical memory only;
 * reservations that have not been backed do not reduce free_pages. */
#define SYS_MEMORY_INFO 74u
typedef struct {
    unsigned int total_pages, free_pages, page_bytes;
} runtime_memory_info_t;
/* EBX=base, ECX=bytes, EDX=operation. A single private reservation,
 * whole pages only. No stack or ELF mappings. Returns -2
 * if a sleeping syscall still needs the range; other failures return -1.
 * Access 0 / READ_ONLY / NO_ACCESS uses SYS_VM_SET_ACCESS semantics.
 * RESET removes backing, DISCARD zeroes it preserving accessibility,
 * UNMAP releases the range, splitting the reservation if necessary,
 * or frees a complete immutable file or shared mapping. */
#define SYS_VM_EDIT 75u
#define RUNTIME_VM_RESET 8u
#define RUNTIME_VM_DISCARD 16u
#define RUNTIME_VM_UNMAP 32u
/* EBX=buffer of IPv4 addresses in network byte order, ECX=capacity
 * (1..16 addresses), EDX=0. Number copied, zero if unconfigured, -1 on error. */
#define SYS_DNS_SERVERS 76u
/* Create another mapping of a page-aligned subrange of a shared mapping.
 * EBX=source address, ECX=size (whole pages), EDX=0 or READ_ONLY. A read-only
 * source cannot yield a writable view. Returns its independent base or -1. */
#define SYS_VM_ALIAS 77u
/* EBX=ECX=EDX=0. Give up the remainder of the caller's time slice. */
#define SYS_THREAD_YIELD 78u
/* EBX=writable runtime_account_t*, ECX=EDX=0. Only the signed-in
 * account's public identity; never exposes the backing account database. */
#define SYS_ACCOUNT_INFO 79u
typedef struct {
    unsigned int uid, gid;
    char name[17], home[23];
} runtime_account_t;
/* EBX=output buffer, ECX=capacity in bytes, EDX=0. Returns path length
 * excluding NUL, -2 if the buffer is too small, or -1 on other errors. */
#define SYS_CURRENT_DIR 80u
/* EBX=absolute path, ECX=EDX=0. Uses volume and user access rules.
 * -2 permission denied, -3 already exists, -1 other failure. */
#define SYS_CREATE_DIR 81u
#define RUNTIME_VM_BASE 0x40000000u
#define RUNTIME_VM_END  0x80000000u /* exclusive; successful addresses fit signed EAX */

#endif
