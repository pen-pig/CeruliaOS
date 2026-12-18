/* Included by gfxwin.c; the compositor alone creates and destroys windows.
 * Syscalls run on the UP syscall gate, never exposing either buffer to user space. */
#include "syscall.h"
#include "pmm.h"
#include "mem.h"
#define CERULIA_DESKTOP_KERNEL
#include "../user/desktop_surface.h"
#undef CERULIA_DESKTOP_KERNEL

#define NATIVE_EVENTS 32u
typedef struct {
    pmm_frames_t *front, *back;
    uint32_t width, height, bytes;
    unsigned ready, painted;
} gw_native_frames_t;

static struct {
    gw_window_t *window;
    gw_native_frames_t display, pending;
    unsigned closing;
    unsigned head, count;
    int moved, mouse_x, mouse_y;
    cerulia_desktop_event_t events[NATIVE_EVENTS];
} gw_native;
static wait_queue_t gw_native_wait = {-1};

static void gw_native_free_frames(gw_native_frames_t *frames)
{
    pmm_frames_release(frames->front);
    pmm_frames_release(frames->back);
    memset(frames, 0, sizeof(*frames));
}

static void gw_native_closed(gw_window_t *w)
{
    if (gw_native.window != w) return;
    uint32_t irq = irq_save_disable();
    gw_native.window = NULL;
    gw_native.closing = 1;
    task_wake_all(&gw_native_wait);
    irq_restore(irq);
}

static void gw_native_drop(void)
{
    uint32_t irq = irq_save_disable();
    if (gw_native.window) gw_close(gw_native.window);
    gw_native_free_frames(&gw_native.display);
    gw_native_free_frames(&gw_native.pending);
    memset(&gw_native, 0, sizeof(gw_native));
    task_wake_all(&gw_native_wait);
    irq_restore(irq);
}

static void gw_native_draw(gw_window_t *w)
{
    const gw_native_frames_t *frames = &gw_native.display;
    if (!frames->painted) return;
    uint32_t row[128];
    for (uint32_t y = 0; y < frames->height; ++y) {
        for (uint32_t x = 0; x < frames->width;) {
            uint32_t n = frames->width - x;
            if (n > 128u) n = 128u;
            uint32_t offset = (y * frames->width + x) * 4u;
            if (pmm_frames_read(frames->front, offset, row, n * 4u) != 0) return;
            gfx_xrgb_span(gw_ox(w) + (int)x, gw_oy(w) + (int)y, row, (int)n);
            x += n;
        }
    }
}

static void gw_native_event(unsigned kind, int x, int y, int value)
{
    uint32_t irq = irq_save_disable();
    if (kind == CERULIA_DESK_MOVE && gw_native.count) {
        unsigned i = (gw_native.head + gw_native.count - 1u) % NATIVE_EVENTS;
        if (gw_native.events[i].kind == CERULIA_DESK_MOVE) {
            gw_native.events[i] = (cerulia_desktop_event_t){kind, x, y, value};
            irq_restore(irq);
            return;
        }
    }
    if (gw_native.count < NATIVE_EVENTS) {
        unsigned i = (gw_native.head + gw_native.count++) % NATIVE_EVENTS;
        gw_native.events[i] = (cerulia_desktop_event_t){kind, x, y, value};
        task_wake_all(&gw_native_wait);
    }
    irq_restore(irq);
}

static void gw_native_key(gw_window_t *w, int key)
{
    (void)w;
    gw_native_event(CERULIA_DESK_KEY, 0, 0, key);
}

static void gw_native_pointer(gw_window_t *w, unsigned kind, int x, int y)
{
    if (w->focused && x >= 0 && y >= 0 && (uint32_t)x < gw_native.display.width &&
        (uint32_t)y < gw_native.display.height)
        gw_native_event(kind, x, y, 0);
}

static void gw_native_click(gw_window_t *w, int x, int y) {
    gw_native_pointer(w, CERULIA_DESK_CLICK, x, y);
}

static void gw_native_move(gw_window_t *w, int x, int y) {
    if (gw_native.moved && x == gw_native.mouse_x && y == gw_native.mouse_y) return;
    gw_native.moved = 1;
    gw_native.mouse_x = x;
    gw_native.mouse_y = y;
    gw_native_pointer(w, CERULIA_DESK_MOVE, x, y);
}

/* Called once by the compositor after dispatching desktop events. */
static void gw_native_service(void)
{
    uint32_t irq = irq_save_disable();
    gw_native_frames_t *frames = &gw_native.display;
    if (!frames->front) { irq_restore(irq); return; }
    const task_t *owner = gw_chromium_pid > 0 ? task_find(gw_chromium_pid) : NULL;
    if (gw_native.closing || !owner || owner->state == TASK_ZOMBIE) {
        gw_native_drop();
        irq_restore(irq);
        return;
    }
    int resized = gw_native.pending.ready;
    if (resized) {
        gw_native_free_frames(frames);
        *frames = gw_native.pending;
        memset(&gw_native.pending, 0, sizeof(gw_native.pending));
    }
    if (!gw_native.window) {
        int w = (int)frames->width + 2, h = (int)frames->height + GW_TITLE_H + 1;
        int x = (gw_desktop_left() + gw_desktop_right() - w) / 2;
        int y = (gw_desktop_top() + gw_desktop_bottom() - h) / 2;
        gw_window_t *win = gw_create("Chromium", x, y, w, h, GW_F_MOVABLE | GW_F_FIXED_SIZE);
        if (!win) { gw_native_drop(); irq_restore(irq); return; }
        gw_native.window = win;
        win->draw = gw_native_draw;
        win->key = gw_native_key;
        win->click = gw_native_click;
        win->mousemove = gw_native_move;
        win->user = &gw_native;
        gw_dirty = 1;
    }
    gw_window_t *win = gw_native.window;
    if (resized) {
        win->w = (int)frames->width + 2;
        win->h = (int)frames->height + GW_TITLE_H + 1;
        if (win->w < gw_scale_x(120)) win->w = gw_scale_x(120);
        if (win->h < gw_scale_y(90)) win->h = gw_scale_y(90);
        win->inner_w = win->w - 2;
        win->inner_h = win->h - GW_TITLE_H - 1;
        int max_x = gw_desktop_right() - win->w - 4;
        int max_y = gw_desktop_bottom() - win->h - 4;
        if (win->x > max_x) win->x = max_x;
        if (win->y > max_y) win->y = max_y;
        if (win->x < gw_desktop_left()) win->x = gw_desktop_left();
        if (win->y < gw_desktop_top()) win->y = gw_desktop_top();
        gw_native.moved = 0;
        gw_dirty = 1; /* repaint any region uncovered by the old rectangle */
    }
    int refresh = frames->ready;
    if (refresh) {
        pmm_frames_t *old = frames->front;
        frames->front = frames->back;
        frames->back = old;
        frames->ready = 0;
        frames->painted = 1;
    }
    irq_restore(irq);
    if (refresh && !gw_dirty && !win->hidden)
        gw_redraw_region(win->x, win->y, win->w, win->h);
}

int gw_native_call(uint32_t pid, uint32_t op, uint32_t a, uint32_t b)
{
    if (!gw_gui_active || !pid || pid != (uint32_t)gw_chromium_pid) return -1;
    gw_native_frames_t *display = &gw_native.display, *pending = &gw_native.pending;
    if (op == CERULIA_DESK_LIMITS || op == CERULIA_DESK_OPEN || op == CERULIA_DESK_RESIZE) {
        int avail_w = gw_desktop_right() - gw_desktop_left() - 6;
        int avail_h = gw_desktop_bottom() - gw_desktop_top() - GW_TITLE_H - 5;
        if (avail_w <= 0 || avail_h <= 0 || gw_native.closing) return -1;
        if (op == CERULIA_DESK_LIMITS) {
            cerulia_desktop_limits_t limits = {(unsigned)avail_w, (unsigned)avail_h};
            if (b != sizeof(limits) || !syscall_user_range_rw(a, b)) return -1;
            memcpy((void *)a, &limits, b);
            return 0;
        }
        if ((op == CERULIA_DESK_OPEN ? display->front != NULL : display->front == NULL) ||
            !a || !b || a > (uint32_t)avail_w || b > (uint32_t)avail_h ||
            a > 0xffffffffu / 4u / b) return -1;
        if (op == CERULIA_DESK_RESIZE) {
            if (display->width == a && display->height == b) {
                gw_native_free_frames(pending);
                return 0;
            }
            if (pending->width == a && pending->height == b) return 0;
        }
        uint32_t bytes = a * b * 4u, pages = (bytes - 1u) / PMM_PAGE_SIZE + 1u;
        pmm_frames_t *front = pmm_frames_alloc(pages, NULL);
        if (!front) return -1;
        pmm_frames_t *back = pmm_frames_alloc(pages, NULL);
        if (!back) { pmm_frames_release(front); return -1; }
        gw_native_frames_t *target = op == CERULIA_DESK_OPEN ? display : pending;
        gw_native_free_frames(target);
        *target = (gw_native_frames_t){front, back, a, b, bytes, 0, 0};
        return 0;
    }
    if (!display->front || gw_native.closing) return -1;
    if (op == CERULIA_DESK_PRESENT) {
        gw_native_frames_t *target = pending->front ? pending : display;
        if (b != target->bytes || !syscall_user_range_ok(a, b)) return -1;
        if (pmm_frames_write(target->back, 0, (const void *)a, b) != 0) return -1;
        target->ready = 1;
        return 0;
    }
    if (op == CERULIA_DESK_EVENT) {
        if (b > 0x7fffffffu || !syscall_user_range_rw(a, sizeof(cerulia_desktop_event_t)))
            return -1;
        if (!gw_native.count && b) {
            task_sleep(&gw_native_wait, b);
            asm volatile("cli" ::: "memory");
        }
        if (!gw_gui_active || !display->front || gw_native.closing ||
            pid != (uint32_t)gw_chromium_pid) return -1;
        if (!gw_native.count) return 0;
        memcpy((void *)a, &gw_native.events[gw_native.head], sizeof(cerulia_desktop_event_t));
        gw_native.head = (gw_native.head + 1u) % NATIVE_EVENTS;
        --gw_native.count;
        return 1;
    }
    if (op == CERULIA_DESK_CLOSE && !a && !b) {
        gw_native.closing = 1;
        return 0;
    }
    return -1;
}
