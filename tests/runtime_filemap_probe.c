#include "runtime_crt.h"
#include "runtime_filemap.h"

#define P 4096u
#define SIZE (64u * P + 333u)
#define PTR(x) ((uint32_t)(uintptr_t)(x))
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define PRINT(s) cerulia_call3(1, 1, PTR(s), sizeof(s) - 1u)

static uint8_t pattern(uint32_t i) { return (uint8_t)((i >> 12) ^ i ^ 0x5a); }

int main(int argc, char **argv, char **env) {
    (void)env;
    if (!(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_VM_FILE_RO)) {
        PRINT("FILEMAP unavailable\n"); return 77;
    }
    const uint8_t *sys = cerulia_file_map_ro("/bin/hello.elf", 0, 4);
    CHECK(sys && sys[0] == 127 && sys[1] == 'E' && sys[2] == 'L' && sys[3] == 'F');
    CHECK(sys[4] == 0 && cerulia_file_unmap(sys) == 0);
    if (argc > 1 && argv[1][0] == 'u') {
        CHECK(!cerulia_file_map_ro("/PACK.BIN", 0, 1));
        PRINT("FILEMAP confined PASS\n"); return 0;
    }
    uint32_t size;
    const uint8_t *pack = cerulia_file_map_whole_ro("/PACK.BIN", &size);
    CHECK(pack && size == SIZE);
    if (argc > 1 && argv[1][0] == 'r') {
        PRINT("FILEMAP write check\n");
        *(volatile uint8_t *)pack = 42;
        return 125;
    }
    for (uint32_t i = 0; i < size; ++i) CHECK(pack[i] == pattern(i));
    CHECK(!cerulia_file_map_ro("/bin", 0, 1));
    CHECK(!cerulia_file_map_ro("/PACK.BIN", 1, 1));
    CHECK(!cerulia_file_map_ro("/PACK.BIN", 0, 0));
    CHECK(!cerulia_file_map_ro("/PACK.BIN", 64 * P, 334));
    CHECK(!cerulia_file_map_ro("/PACK.BIN", 0xfffff000u, 2 * P));
    CHECK(!cerulia_file_map_ro("/SHORT.BIN", 0, 4096)); /* premature end of chain */
    CHECK(cerulia_call3(SYS_VM_PROTECT, PTR(pack), RUNTIME_VM_READ_ONLY, 0) == 0);
    CHECK(cerulia_call3(SYS_VM_PROTECT, PTR(pack), 0, 0) == -1);
    const uint8_t *end = cerulia_file_map_ro("/PACK.BIN", 64 * P, 333);
    CHECK(end && end != pack);
    for (uint32_t i = 0; i < P; ++i) CHECK(end[i] == (i < 333 ? pattern(64 * P + i) : 0));
    int child = cerulia_call3(43, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) {
        CHECK(end[332] == pattern(64 * P + 332));
        CHECK(cerulia_call3(SYS_VM_PROTECT, PTR(pack), 0, 0) == -1);
        CHECK(cerulia_file_unmap(pack) == 0);
        return 0;
    }
    uint32_t status = 255;
    CHECK(cerulia_call3(44, child, PTR(&status), 0) == child && !status);
    CHECK(pack[0] == pattern(0));
    CHECK(cerulia_file_unmap(pack) == 0 && cerulia_file_unmap(end) == 0);
    if (!(argc > 1 && argv[1][0] == 'f')) {
        const uint8_t *tail = cerulia_file_map_ro("/TAIL.BIN", P, 2 * P);
        CHECK(tail);
        for (uint32_t i = 0; i < 2 * P; ++i) CHECK(tail[i] == (i < 23 ? 0x79 : 0));
        CHECK(cerulia_file_unmap(tail) == 0);
    }
    PRINT("FILEMAP resource PASS\n");
    return 0;
}
