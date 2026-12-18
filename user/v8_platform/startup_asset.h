#ifndef CERULIA_V8_STARTUP_ASSET_H
#define CERULIA_V8_STARTUP_ASSET_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Digest generated from a trusted startup artifact at build time, not read
 * from the data volume. A serialized V8 heap is not a network resource. */
void cerulia_startup_sha256(const void *data, size_t size, uint8_t digest[32]);
int cerulia_startup_matches(const void *data, size_t size, size_t expected_size,
                           const uint8_t expected_digest[32]);

#ifdef __cplusplus
}
#endif
#endif
