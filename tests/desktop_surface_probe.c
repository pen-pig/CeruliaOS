/* This is a desktop ABI fixture, not Chromium. */
#include "desktop_surface.h"
#include "runtime_crt.h"

#define W 256u
#define H 128u
static uint32_t pixels[W * H];

static int paint(uint32_t color) {
    for (unsigned i = 0; i < W * H; ++i) pixels[i] = color;
    return cerulia_desktop_present(pixels, sizeof(pixels));
}

int main(int argc, char **argv, char **env) {
    (void)argc; (void)argv; (void)env;
    int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_DESKTOP_SURFACE)) return 77;
    if (cerulia_desktop_open(W, H) != 0) return 5;
    if (cerulia_desktop_open(W, H) != -1) return 6;
    if (cerulia_desktop_present(pixels, sizeof(pixels) - 4) != -1 ||
        cerulia_desktop_present(0, sizeof(pixels)) != -1 ||
        cerulia_desktop_event(0, 0) != -1) return 7;
    if (paint(0x00ff0000u)) return 8;
    unsigned handled = 0;
    for (;;) {
        cerulia_desktop_event_t e;
        int rc = cerulia_desktop_event(&e, 250);
        if (rc < 0) break;
        if (rc == 0) continue;
        if (e.kind == CERULIA_DESK_KEY && e.value == 'g') {
            handled |= 1;
            if (paint(0x0000ff00u)) return 9;
        }
        if (e.kind == CERULIA_DESK_CLICK && e.x == 40 && e.y == 32) {
            handled |= 2;
            if (paint(0x000000ffu)) return 10;
        }
    }
    if (handled != 3) return 11;
    static const char name[] = "SURFACE.OK", marker[] = "focused keyboard and pointer\n";
    int fd = cerulia_call3(5, (uintptr_t)name, 0x241, 0); /* O_WRONLY|O_CREAT|O_TRUNC */
    if (fd < 0) return 12;
    if (cerulia_call3(1, fd, (uintptr_t)marker, sizeof(marker) - 1) != sizeof(marker) - 1) return 13;
    return cerulia_call3(6, fd, 0, 0) != 0;
}
