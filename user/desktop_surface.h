#ifndef CERULIA_DESKTOP_SURFACE_H
#define CERULIA_DESKTOP_SURFACE_H

/* ABI of the software surface granted to the program launched by the
 * Chromium desktop icon. One window, owned by the process leader.
 * Layout: tightly packed rows of little-endian 0x00RRGGBB pixels. Alpha ignored. */
#define CERULIA_DESK_OPEN     0u  /* ECX=width, EDX=height; 0 queued, -1 error */
#define CERULIA_DESK_PRESENT  1u  /* ECX=pixels, EDX=exact bytes; 0 accepted, -1 error */
#define CERULIA_DESK_EVENT    2u  /* ECX=event*, EDX=timeout ms (0 nonblocking) */
#define CERULIA_DESK_CLOSE    3u  /* ECX=EDX=0; 0 queued, -1 error */
#define CERULIA_DESK_LIMITS   4u  /* ECX=limits*, EDX=sizeof(limits); 0 success, -1 error */
#define CERULIA_DESK_RESIZE   5u  /* ECX=width, EDX=height; 0 staged, -1 unchanged */
#define CERULIA_DESK_KEY      1u
#define CERULIA_DESK_MOVE     2u
#define CERULIA_DESK_CLICK    3u
#define CERULIA_DESK_WHEEL    4u
typedef struct {
    unsigned int kind;
    int x, y, value; /* local coordinates; value is key code or wheel delta */
} cerulia_desktop_event_t;

typedef struct {
    unsigned int width, height; /* maximum client dimensions, in pixels */
} cerulia_desktop_limits_t;

#ifndef CERULIA_DESKTOP_KERNEL
#include "runtime_threads.h"

static inline int cerulia_desktop_open(uint32_t width, uint32_t height) {
    return cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_OPEN, width, height);
}
static inline int cerulia_desktop_present(const uint32_t *pixels, uint32_t bytes) {
    return cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_PRESENT, (uintptr_t)pixels, bytes);
}
/* 1: event copied, 0: timeout, -1: invalid, closed or desktop unavailable. */
static inline int cerulia_desktop_event(cerulia_desktop_event_t *event, uint32_t timeout_ms) {
    return cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_EVENT, (uintptr_t)event, timeout_ms);
}
static inline int cerulia_desktop_close(void) {
    return cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_CLOSE, 0, 0);
}
/* Also valid before OPEN; returns -1 outside the authorized desktop process. */
static inline int cerulia_desktop_limits(cerulia_desktop_limits_t *limits) {
    return cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_LIMITS,
                         (uintptr_t)limits, sizeof(*limits));
}
/* After success PRESENT takes the new size. Keep displaying the old image and
 * geometry until the first complete, valid new frame reaches the compositor. */
static inline int cerulia_desktop_resize(uint32_t width, uint32_t height) {
    return cerulia_call3(SYS_DESKTOP_SURFACE, CERULIA_DESK_RESIZE, width, height);
}
#endif
#endif
