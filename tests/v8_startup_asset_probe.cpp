#include "runtime_crt.h"
#include "runtime_filemap.h"
#include "v8_platform/startup_asset.h"
#include "sha_vectors.h"

extern "C" int main(int argc, char **argv, char **) {
    if (argc == 1) {
        uint8_t input[129], digest[32];
        for (unsigned i=0; i<sizeof(input); ++i) input[i]=(uint8_t)(i*19+7);
        for (const auto& v : kVectors) {
            cerulia_startup_sha256(input, v.size, digest);
            for (unsigned i=0; i<32; ++i)
                if (digest[i] != v.digest[i]) return 10;
        }
        constexpr char message[] = "NATIVE SHA256 VECTORS PASS\n";
        return cerulia_call3(1, 1, (uintptr_t)message, sizeof(message)-1) != sizeof(message)-1;
    }
    if (argc != 2) return 2;
    uint32_t size;
    const void *map = cerulia_file_map_whole_ro(argv[1], &size);
    if (!map) return 5;
    const int ok = cerulia_startup_matches(map, size, kCeruliaSnapshotSize, kCeruliaSnapshotSha256);
    if (cerulia_file_unmap(map)) return 7;
    return ok ? 0 : 6;
}
