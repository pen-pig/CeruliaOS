#ifndef USERVM_H
#define USERVM_H

#include "types.h"
#include "pmm.h"
#include "../user/runtime_abi.h"

/* Anonymous address window; a PDE populated by firmware device setup
 * before any user directory exists is a hole, not available to user VM. */
#define USERVM_BASE RUNTIME_VM_BASE
#define USERVM_END  RUNTIME_VM_END
#define USERVM_PDI  (USERVM_BASE >> 22)
#define USERVM_TABLES ((USERVM_END - USERVM_BASE) >> 22)
#define USERVM_REGIONS 256u

typedef struct uservm_region {
    uint32_t base, pages, flags;
    pmm_frames_t *frames; /* kernel-only list of backing pages */
    uint32_t shared; /* private kernel object index plus one, or zero */
    uint32_t first_page; /* offset in the shared frame list */
} uservm_region_t;

typedef struct {
    uint32_t pt[USERVM_TABLES];
    uservm_region_t regions[USERVM_REGIONS];
} uservm_t;

int uservm_alias(uservm_t *vm, uint32_t pd, uint32_t src, uint32_t bytes, uint32_t flags);
int uservm_export_share(uservm_t *vm, uint32_t src, uint32_t bytes, uint32_t flags,
                        uservm_region_t *cap);
int uservm_map_share(uservm_t *vm, uint32_t pd, const uservm_region_t *cap,
                     uint32_t flags);
void uservm_share_hold(const uservm_region_t *cap);
void uservm_share_drop(const uservm_region_t *cap);
uint32_t uservm_count_resident_pages(const uservm_t *vm);
int uservm_alloc(uservm_t *vm, uint32_t pd, uint32_t bytes, uint32_t flags);
int uservm_map_file_ro(uservm_t *vm, uint32_t pd, const char *path, uint32_t offset, uint32_t bytes);
int uservm_release(uservm_t *vm, uint32_t pd, uint32_t base);
int uservm_protect(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t flags);
int uservm_reserve(uservm_t *vm, uint32_t pd, uint32_t bytes, uint32_t align, uint32_t exact);
int uservm_commit(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t flags);
int uservm_decommit(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes);
int uservm_protect_range(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t flags);
int uservm_set_access(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t flags);
int uservm_edit(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t op);
int uservm_trim(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t old_bytes, uint32_t new_bytes,
                int require_unbacked);
int uservm_release_tail(uservm_t *vm, uint32_t pd, uint32_t tail, uint32_t bytes,
                        int require_unbacked);
int uservm_clone(const uservm_t *src, uservm_t *dst, uint32_t child_pd);
void uservm_destroy(uservm_t *vm, uint32_t pd); /* PD is no longer active */
uint32_t uservm_wait_word(const uservm_t *vm, uint32_t address, int allow_private);
uint32_t uservm_thread_stack_top(uservm_t *vm, uint32_t base);

#endif
