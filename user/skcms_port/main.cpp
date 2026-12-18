/* Native command-line integration of the pinned Skia skcms sources.
 * Takes raw RGBA8 (row major, straight alpha; alpha is discarded in PPM).
 * The guest performs all parsing, color conversion and file output. */
#include "runtime_crt.h"
#include "runtime_filemap.h"
#include <skcms.h>

namespace {

constexpr unsigned sys_read = 0, sys_write = 1, sys_open = 5, sys_close = 6, sys_lseek = 19;
constexpr unsigned create_new = 1u | 0x40u | 0x80u;  // O_WRONLY | O_CREAT | O_EXCL
constexpr unsigned fd_max_file = 65536u;            // Existing Cerulia fd buffer.

uint32_t addr(const void *p) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p)); }

unsigned length(const char *p) {
    unsigned n = 0;
    while (p[n]) ++n;
    return n;
}

bool is(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

int fail(int code, const char *s) {
    cerulia_call3(sys_write, 2, addr(s), length(s));
    return code;
}

uint32_t dimension(const char *s) {
    uint32_t n = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return 0;
        unsigned digit = static_cast<unsigned>(*s - '0');
        if (n > (UINT32_MAX - digit) / 10u) return 0;
        n = n * 10u + digit;
    }
    return n;
}

char *decimal(char *out, uint32_t n) {
    char digits[10];
    unsigned i = 0;
    do { digits[i++] = static_cast<char>('0' + n % 10u); } while ((n /= 10u) != 0);
    while (i) *out++ = digits[--i];
    return out;
}

bool transfer(unsigned call, int fd, unsigned char *data, unsigned size) {
    while (size) {
        int n = cerulia_call3(call, fd, addr(data), size);
        if (n <= 0 || static_cast<unsigned>(n) > size) return false;
        data += n;
        size -= static_cast<unsigned>(n);
    }
    return true;
}

struct Bytes {
    unsigned char *data = nullptr;
    unsigned size = 0;
    ~Bytes() { free(data); }
};

bool read_file(const char *path, Bytes &file, unsigned expected = 0) {
    int fd = cerulia_call3(sys_open, addr(path), 0, 0);
    if (fd < 0) return false;
    int n = cerulia_call3(sys_lseek, fd, 0, 2);
    bool ok = n > 0 && static_cast<unsigned>(n) <= fd_max_file &&
              (!expected || static_cast<unsigned>(n) == expected);
    if (ok) {
        file.size = static_cast<unsigned>(n);
        file.data = static_cast<unsigned char *>(malloc(file.size));
        ok = file.data && cerulia_call3(sys_lseek, fd, 0, 0) == 0 &&
             transfer(sys_read, fd, file.data, file.size);
    }
    return cerulia_call3(sys_close, fd, 0, 0) == 0 && ok;
}

struct ProfileBytes {
    const void *mapping = nullptr;
    Bytes fallback;
    ~ProfileBytes() { if (mapping) cerulia_file_unmap(mapping); }

    bool parse(const char *path, unsigned caps, skcms_ICCProfile *out) {
        uint32_t size;
        if (caps & RUNTIME_CAP_VM_FILE_RO) {
            mapping = cerulia_file_map_whole_ro(path, &size);
            if (mapping) return skcms_Parse(mapping, size, out);
        }
        // Legacy kernel or a filesystem without a range reader.
        return read_file(path, fallback) && skcms_Parse(fallback.data, fallback.size, out);
    }
};
}  // namespace

extern "C" int main(int argc, char **argv, char **) {
    if (argc != 6)
        return fail(2, "Usage: exec /SKCMS.ELF <rgba> <new.ppm> <width> <height> <srgb|linear|profile.icc>\n");
    uint32_t w = dimension(argv[3]), h = dimension(argv[4]);
    if (!w || !h || w > (fd_max_file / 4u) / h)
        return fail(2, "SKCMS: dimensions exceed native file capacity\n");
    int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(static_cast<unsigned>(caps) & RUNTIME_CAP_X87))
        return fail(2, "SKCMS: x87 unavailable\n");
    const uint32_t pixels = w * h;
    Bytes rgba, ppm;
    ProfileBytes icc;
    skcms_ICCProfile input = *skcms_sRGB_profile();
    if (is(argv[5], "linear")) {
        skcms_SetTransferFunction(&input, skcms_Identity_TransferFunction());
    } else if (!is(argv[5], "srgb")) {
        // Keep the ICC bytes alive: a parsed profile can reference table data.
        if (!icc.parse(argv[5], static_cast<unsigned>(caps), &input) ||
            input.data_color_space != skcms_Signature_RGB)
            return fail(3, "SKCMS: unsupported or invalid RGB ICC profile\n");
    }
    if (!read_file(argv[1], rgba, pixels * 4u))
        return fail(4, "SKCMS: RGBA input size does not match dimensions\n");

    char header[40] = {'P', '6', '\n'};
    char *p = decimal(header + 3, w);
    *p++ = ' ';
    p = decimal(p, h);
    memcpy(p, "\n255\n", 5);
    const unsigned header_size = static_cast<unsigned>(p + 5 - header);
    ppm.size = header_size + pixels * 3u;
    ppm.data = static_cast<unsigned char *>(malloc(ppm.size));
    if (!ppm.data) return fail(5, "SKCMS: cannot allocate output\n");
    memcpy(ppm.data, header, header_size);
    if (!skcms_Transform(rgba.data, skcms_PixelFormat_RGBA_8888, skcms_AlphaFormat_Unpremul,
                         &input, ppm.data + header_size, skcms_PixelFormat_RGB_888,
                         skcms_AlphaFormat_Opaque, skcms_sRGB_profile(), pixels))
        return fail(5, "SKCMS: color conversion failed\n");

    int fd = cerulia_call3(sys_open, addr(argv[2]), create_new, 0);
    if (fd < 0) return fail(6, "SKCMS: cannot create new output file\n");
    bool written = transfer(sys_write, fd, ppm.data, ppm.size);
    if (cerulia_call3(sys_close, fd, 0, 0) != 0 || !written)
        return fail(6, "SKCMS: output write failed\n");
    static constexpr char ok[] = "SKCMS: wrote sRGB PPM\n";
    cerulia_call3(sys_write, 1, addr(ok), sizeof(ok) - 1u);
    return 0;
}
