#ifndef CERULIA_RUNTIME_FILEMAP_H
#define CERULIA_RUNTIME_FILEMAP_H
#include "runtime_threads.h"

/* Returned bytes are immutable. Keep the base until every consumer is done. */
static inline const void *cerulia_file_map_ro(const char *path, uint32_t offset, uint32_t size) {
    int base = cerulia_call3(SYS_VM_MAP_FILE_RO, (uint32_t)(uintptr_t)path, offset, size);
    return base < 0 ? 0 : (const void *)(uintptr_t)(uint32_t)base;
}

static inline int cerulia_file_unmap(const void *base) {
    return cerulia_call3(SYS_VM_RELEASE, (uint32_t)(uintptr_t)base, 0, 0);
}

/* For immutable, trusted startup assets. The lookup and map are separate;
 * do not modify or replace the asset between these calls. */
static inline const void *cerulia_file_map_whole_ro(const char *path, uint32_t *size) {
    struct { uint32_t size; uint8_t dir, padding[3]; } st;
    *size = 0;
    if (cerulia_call3(47u /* SYS_STAT */, (uint32_t)(uintptr_t)path,
                      (uint32_t)(uintptr_t)&st, 0) || st.dir) return 0;
    const void *base = cerulia_file_map_ro(path, 0, st.size);
    if (base) *size = st.size;
    return base;
}
#endif
