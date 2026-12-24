/* Native anonymous memory. Page tables are private even for a shared
 * allocation. Sharing is inherited or granted through a kernel descriptor,
 * never through a user-visible object ID. */
#include "uservm.h"
#include "fs.h"
#include "paging.h"
#include "pmm.h"
#include "mem.h"
#include "irqflags.h"
#include "../user/runtime_abi.h"

#define TABLE_PAGES 1024u
#define REGION_SPARSE 0x80000000u
#define REGION_FILE   0x40000000u
#define REGION_FIXED_RO 0x20000000u
/* x86 ignores the whole entry when P=0. These bits distinguish a truly
 * uncommitted page (entry zero) from backing hidden or staged by us. */
#define VM_HIDDEN  0x400u
#define VM_PENDING 0x800u
#define VM_BACKED  (PTE_P | VM_HIDDEN | VM_PENDING)
_Static_assert(USERVM_END <= 0x80000000u && !(USERVM_END & 0x3fffffu),
               "user addresses must fit signed syscall results and whole PDEs");

#define SHARED_OBJECTS 128u
static uint32_t shared_refs[SHARED_OBJECTS];

static uint32_t shared_create(void) {
    uint32_t irq = irq_save_disable();
    uint32_t handle = 0;
    for (uint32_t i = 0; i < SHARED_OBJECTS; ++i) {
        if (shared_refs[i]) continue;
        shared_refs[i] = 1;
        handle = i + 1;
        break;
    }
    irq_restore(irq);
    return handle;
}

static void shared_hold(uint32_t handle) {
    uint32_t irq = irq_save_disable();
    ++shared_refs[handle - 1];  /* a live region owns at least one reference */
    irq_restore(irq);
}

static void release_pages(const uservm_region_t *r) {
    if (r->shared) {
        uint32_t irq = irq_save_disable();
        int last = --shared_refs[r->shared - 1] == 0;
        irq_restore(irq);
        if (!last) return;
    }
    pmm_frames_release(r->frames);
}

static int prepare_tables(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t pages) {
    uint32_t *dir = (uint32_t *)pd;
    uint32_t first = (base - USERVM_BASE) / PAGE_SIZE;
    uint32_t last = first + pages - 1;
    uint8_t added[USERVM_TABLES] = {0};
    for (uint32_t i = first / TABLE_PAGES; i <= last / TABLE_PAGES; ++i) {
        if (vm->pt[i]) continue;
        if (dir[USERVM_PDI + i] & PTE_P) goto fail;
        uint32_t pt = pmm_alloc_page();
        if (!pt) goto fail;
        memset((void *)pt, 0, PAGE_SIZE);
        vm->pt[i] = pt;
        added[i] = 1;
    }
    /* Publish only after every required table has been allocated. */
    for (uint32_t i = first / TABLE_PAGES; i <= last / TABLE_PAGES; ++i)
        if (added[i])
            dir[USERVM_PDI + i] = vm->pt[i] | PTE_P | PTE_US | PTE_RW;
    return 0;
fail:
    for (uint32_t i = 0; i < USERVM_TABLES; ++i) {
        if (!added[i]) continue;
        pmm_free_page(vm->pt[i]);
        vm->pt[i] = 0;
    }
    return -1;
}

static uint32_t *pte(uservm_t *vm, uint32_t page) {
    uint32_t *pt = (uint32_t *)vm->pt[page / TABLE_PAGES];
    return pt ? &pt[page % TABLE_PAGES] : 0;
}

static void set_pages(uservm_t *vm, const uservm_region_t *r, int present) {
    uint32_t first = (r->base - USERVM_BASE) / PAGE_SIZE;
    uint32_t flags = PTE_P | PTE_US |
                     ((r->flags & RUNTIME_VM_READ_ONLY) ? 0u : PTE_RW);
    uint32_t skip = r->first_page, remaining = r->pages;
    for (const pmm_frames_t *node = r->frames; node && remaining; node = node->next) {
        if (skip >= node->count) { skip -= node->count; continue; }
        for (uint32_t i = skip; i < node->count && remaining; ++i, --remaining)
            *pte(vm, first++) = present ? node->phys[i] | flags : 0;
        skip = 0;
    }
}

static uservm_region_t *region(uservm_t *vm, uint32_t base) {
    for (unsigned i = 0; i < USERVM_REGIONS; ++i)
        if (vm->regions[i].pages && vm->regions[i].base == base)
            return &vm->regions[i];
    return 0;
}

static uservm_region_t *empty_region(uservm_t *vm) {
    for (unsigned i = 0; i < USERVM_REGIONS; ++i)
        if (!vm->regions[i].pages) return &vm->regions[i];
    return 0;
}

/* PTEs alone do not describe ownership: reservations may have no PTEs.
 * Skip overlapping reservations and supervisor PDEs copied from the kernel. */
static uint32_t find_gap(const uservm_t *vm, uint32_t pd, uint32_t bytes,
                         uint32_t align, uint32_t exact) {
    const uint32_t *dir = (const uint32_t *)pd;
    uint32_t here = exact ? exact : USERVM_BASE;
    if (here < USERVM_BASE || here > USERVM_END || (exact && (exact & (align - 1u))))
        return 0;
    here = (here + align - 1u) & ~(align - 1u);
    while (here <= USERVM_END - bytes) {
        uint32_t end = here + bytes, skip = here;
        for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
            const uservm_region_t *r = &vm->regions[i];
            uint32_t top = r->base + r->pages * PAGE_SIZE;
            if (r->pages && r->base < end && top > skip) skip = top;
        }
        for (uint32_t j = here >> 22; j <= ((end - 1u) >> 22); ++j) {
            uint32_t top = (j + 1u) << 22;
            if (!vm->pt[j - USERVM_PDI] && (dir[j] & PTE_P) && top > skip) skip = top;
        }
        if (skip == here) return here;
        if (exact) break;
        here = (skip + align - 1u) & ~(align - 1u);
    }
    return 0;
}

int uservm_alloc(uservm_t *vm, uint32_t pd, uint32_t bytes, uint32_t flags) {
    if (!bytes || bytes > USERVM_END - USERVM_BASE ||
        (flags & ~(RUNTIME_VM_READ_ONLY | RUNTIME_VM_SHARED)))
        return -1;
    uservm_region_t *r = empty_region(vm);
    if (!r) return -1;

    uint32_t pages = (bytes - 1u) / PAGE_SIZE + 1u;
    uint32_t base = find_gap(vm, pd, pages * PAGE_SIZE, PAGE_SIZE, 0);
    if (!base) return -1;
    pmm_frames_t *frames = pmm_frames_alloc(pages, 0);
    if (!frames) return -1;
    uservm_region_t entry = {base, pages, flags & RUNTIME_VM_READ_ONLY, frames, 0, 0};
    if (flags & RUNTIME_VM_SHARED) {
        entry.shared = shared_create();
        if (!entry.shared) { pmm_frames_release(frames); return -1; }
    }
    if (prepare_tables(vm, pd, base, pages) != 0) {
        release_pages(&entry);
        return -1;
    }
    *r = entry;
    set_pages(vm, r, 1);
    paging_switch_cr3(pd);
    return (int)r->base;
}

int uservm_alias(uservm_t *vm, uint32_t pd, uint32_t src, uint32_t bytes, uint32_t flags) {
    if (!bytes || ((src | bytes) & (PAGE_SIZE - 1u)) || (flags & ~RUNTIME_VM_READ_ONLY))
        return -1;
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        const uservm_region_t *r = &vm->regions[i];
        if (!r->shared || src < r->base) continue;
        uint32_t off = src - r->base, size = r->pages * PAGE_SIZE;
        if (off >= size) continue;
        if (bytes > size - off || ((r->flags & RUNTIME_VM_READ_ONLY) && !flags)) return -1;
        uservm_region_t *view = empty_region(vm);
        uint32_t base = view ? find_gap(vm, pd, bytes, PAGE_SIZE, 0) : 0;
        if (!base || prepare_tables(vm, pd, base, bytes / PAGE_SIZE)) return -1;
        shared_hold(r->shared);
        *view = (uservm_region_t){base, bytes / PAGE_SIZE,
            flags ? REGION_FIXED_RO | RUNTIME_VM_READ_ONLY : 0,
            r->frames, r->shared, r->first_page + off / PAGE_SIZE};
        set_pages(vm, view, 1);
        paging_switch_cr3(pd);
        return (int)base;
    }
    return -1;
}

int uservm_export_share(uservm_t *vm, uint32_t src, uint32_t bytes, uint32_t flags,
                        uservm_region_t *cap) {
    if (!bytes || ((src | bytes) & (PAGE_SIZE - 1u)) || (flags & ~RUNTIME_VM_READ_ONLY))
        return -1;
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        const uservm_region_t *r = &vm->regions[i];
        if (!r->shared || src < r->base) continue;
        uint32_t offset = src - r->base, size = r->pages * PAGE_SIZE;
        if (offset >= size) continue;
        if (bytes > size - offset ||
            ((r->flags & RUNTIME_VM_READ_ONLY) && !(flags & RUNTIME_VM_READ_ONLY))) return -1;
        shared_hold(r->shared);
        *cap = (uservm_region_t){0, bytes / PAGE_SIZE, flags, r->frames,
                                 r->shared, r->first_page + offset / PAGE_SIZE};
        return 0;
    }
    return -1;
}

int uservm_map_share(uservm_t *vm, uint32_t pd, const uservm_region_t *cap,
                     uint32_t flags) {
    if (!cap->shared || !cap->pages || (flags & ~RUNTIME_VM_READ_ONLY) ||
        ((cap->flags & RUNTIME_VM_READ_ONLY) && !(flags & RUNTIME_VM_READ_ONLY))) return -1;
    uservm_region_t *view = empty_region(vm);
    uint32_t base = view ? find_gap(vm, pd, cap->pages * PAGE_SIZE, PAGE_SIZE, 0) : 0;
    if (!base || prepare_tables(vm, pd, base, cap->pages)) return -1;
    shared_hold(cap->shared);
    *view = *cap;
    view->base = base;
    view->flags = flags ? RUNTIME_VM_READ_ONLY | REGION_FIXED_RO : 0;
    set_pages(vm, view, 1);
    paging_switch_cr3(pd);
    return (int)base;
}

void uservm_share_hold(const uservm_region_t *cap) { shared_hold(cap->shared); }
void uservm_share_drop(const uservm_region_t *cap) { release_pages(cap); }

uint32_t uservm_count_resident_pages(const uservm_t *vm) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < USERVM_TABLES; ++i) {
        const uint32_t *table = (const uint32_t *)vm->pt[i];
        if (!table) continue;
        for (uint32_t j = 0; j < TABLE_PAGES; ++j) {
            uint32_t entry = table[j];
            if ((entry & VM_HIDDEN) ||
                (entry & (PTE_P | PTE_US)) == (PTE_P | PTE_US)) ++count;
        }
    }
    return count;
}

static int file_sink(void *ctx, uint32_t offset, const uint8_t *src, uint32_t size) {
    return pmm_frames_write(ctx, offset, src, size);
}

int uservm_map_file_ro(uservm_t *vm, uint32_t pd, const char *path, uint32_t offset, uint32_t bytes) {
    if (!bytes || bytes > USERVM_END - USERVM_BASE || (offset & (PAGE_SIZE - 1u))) return -1;
    uint32_t pages = (bytes - 1u) / PAGE_SIZE + 1u, size;
    uint8_t is_dir;
    pmm_frames_t *frames = 0;
    fs_operation_lock();
    if (fs_stat(path, &size, &is_dir) == 0 && !is_dir && offset < size &&
        bytes <= size - offset && fs_check_read(path) == 0) {
        frames = pmm_frames_alloc(pages, 0);
        if (frames && fs_read_range_into(path, offset, bytes, file_sink, frames) != (int)bytes) {
            pmm_frames_release(frames);
            frames = 0;
        }
    }
    fs_operation_unlock();
    if (!frames) return -1;

    /* FS acquisition/IO can sleep; do not reserve a stale VM slot across it.
     * No sleeping calls between selecting the address and publishing the PTEs. */
    uservm_region_t *r = empty_region(vm);
    uint32_t base = r ? find_gap(vm, pd, pages * PAGE_SIZE, PAGE_SIZE, 0) : 0;
    if (!base || prepare_tables(vm, pd, base, pages) != 0) {
        pmm_frames_release(frames);
        return -1;
    }
    *r = (uservm_region_t){base, pages, REGION_FILE | RUNTIME_VM_READ_ONLY, frames, 0, 0};
    set_pages(vm, r, 1);
    paging_switch_cr3(pd);
    return (int)base;
}

int uservm_reserve(uservm_t *vm, uint32_t pd, uint32_t bytes, uint32_t align, uint32_t exact) {
    const uint32_t span = USERVM_END - USERVM_BASE;
    if (!bytes || bytes > span || (bytes & (PAGE_SIZE - 1u)) ||
        align < PAGE_SIZE || align > span || (align & (align - 1u))) return -1;
    uservm_region_t *r = empty_region(vm);
    if (!r) return -1;
    uint32_t base = find_gap(vm, pd, bytes, align, exact);
    if (!base) return -1;
    *r = (uservm_region_t){base, bytes / PAGE_SIZE, REGION_SPARSE, 0, 0, 0};
    return (int)base;
}

static int sparse_range(const uservm_t *vm, uint32_t base, uint32_t bytes) {
    if (!bytes || ((base | bytes) & (PAGE_SIZE - 1u))) return 0;
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        const uservm_region_t *r = &vm->regions[i];
        if (!(r->flags & REGION_SPARSE) || base < r->base) continue;
        uint32_t off = base - r->base, size = r->pages * PAGE_SIZE;
        if (off < size && bytes <= size - off) return 1;
    }
    return 0;
}

static void drop_sparse(uservm_t *vm, uint32_t base, uint32_t pages, int active) {
    uint32_t first = (base - USERVM_BASE) / PAGE_SIZE;
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t *p = pte(vm, first + i);
        if (!p || !(*p & VM_BACKED)) continue;
        int mapped = (*p & PTE_P) != 0;
        uint32_t phys = *p & ~(PAGE_SIZE - 1u);
        *p = 0;
        if (active && mapped) {
            uint32_t va = base + i * PAGE_SIZE;
            asm volatile("invlpg (%0)" :: "r"(va) : "memory");
        }
        pmm_free_page(phys);
    }
}

static void prune_tables(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t pages) {
    uint32_t first = (base - USERVM_BASE) / PAGE_SIZE;
    for (uint32_t t = first / TABLE_PAGES; t <= (first + pages - 1u) / TABLE_PAGES; ++t) {
        uint32_t phys = vm->pt[t];
        if (!phys) continue;
        const uint32_t *table = (const uint32_t *)phys;
        uint32_t i = 0;
        while (i < TABLE_PAGES && !table[i]) ++i;
        if (i != TABLE_PAGES) continue;
        vm->pt[t] = 0;
        ((uint32_t *)pd)[USERVM_PDI + t] = 0;
        paging_switch_cr3(pd);
        pmm_free_page(phys);
    }
}

static int materialize(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes,
                       uint32_t flags, int fresh_only) {
    if ((flags & ~RUNTIME_VM_READ_ONLY) || !sparse_range(vm, base, bytes)) return -1;
    uint32_t first = (base - USERVM_BASE) / PAGE_SIZE, pages = bytes / PAGE_SIZE;
    uint32_t need = 0;
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t *p = pte(vm, first + i);
        if (!p || !*p) ++need;
        else if (fresh_only) return -1;
    }
    if (need && (need > pmm_free_count() || prepare_tables(vm, pd, base, pages) != 0)) return -1;
    if (need > pmm_free_count()) goto rollback; /* include newly allocated page tables */
    uint32_t cursor = 0, batch[64];
    uint32_t perm = PTE_P | PTE_US | ((flags & RUNTIME_VM_READ_ONLY) ? 0u : PTE_RW);
    /* Stage new frames before modifying permissions of any old page.
     * The syscall gate is serialized on the UP kernel. */
    while (need) {
        uint32_t count = need > 64u ? 64u : need;
        if (pmm_alloc_scatter(batch, count) != 0) goto rollback;
        for (uint32_t i = 0; i < count; ++i) {
            memset(pmm_pointer(batch[i]), 0, PAGE_SIZE);
            while (*pte(vm, first + cursor)) ++cursor;
            *pte(vm, first + cursor++) = batch[i] | VM_PENDING;
        }
        need -= count;
    }
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t *p = pte(vm, first + i);
        *p = (*p & ~(PAGE_SIZE - 1u)) | perm;
    }
    paging_switch_cr3(pd);
    return 0;
rollback:
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t *p = pte(vm, first + i);
        if (!p || !(*p & VM_PENDING)) continue;
        uint32_t phys = *p & ~(PAGE_SIZE - 1u);
        *p = 0;
        pmm_free_page(phys);
    }
    prune_tables(vm, pd, base, pages);
    return -1;
}

int uservm_commit(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t flags) {
    return materialize(vm, pd, base, bytes, flags, 1);
}

int uservm_set_access(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t flags) {
    if (flags != RUNTIME_VM_NO_ACCESS) return materialize(vm, pd, base, bytes, flags, 0);
    if (!sparse_range(vm, base, bytes)) return -1;
    uint32_t first = (base - USERVM_BASE) / PAGE_SIZE;
    for (uint32_t i = 0; i < bytes / PAGE_SIZE; ++i) {
        uint32_t *p = pte(vm, first + i);
        if (p && (*p & PTE_P)) *p = (*p & ~(PAGE_SIZE - 1u)) | VM_HIDDEN;
    }
    paging_switch_cr3(pd);
    return 0;
}

int uservm_trim(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t old_bytes, uint32_t new_bytes,
                int require_unbacked) {
    uservm_region_t *r = region(vm, base);
    if (!r || !(r->flags & REGION_SPARSE) || old_bytes != r->pages * PAGE_SIZE ||
        new_bytes >= old_bytes || (new_bytes & (PAGE_SIZE - 1u))) return -1;
    uint32_t tail = base + new_bytes;
    uint32_t pages = (old_bytes - new_bytes) / PAGE_SIZE;
    if (require_unbacked) {
        uint32_t first = (tail - USERVM_BASE) / PAGE_SIZE;
        for (uint32_t i = 0; i < pages; ++i) {
            uint32_t *p = pte(vm, first + i);
            if (p && *p) return -1;
        }
    }
    drop_sparse(vm, tail, pages, 1);
    prune_tables(vm, pd, tail, pages);
    if (new_bytes) r->pages = new_bytes / PAGE_SIZE;
    else *r = (uservm_region_t){0};
    return 0;
}

int uservm_release_tail(uservm_t *vm, uint32_t pd, uint32_t tail, uint32_t bytes,
                        int require_unbacked) {
    if (!bytes || ((tail | bytes) & (PAGE_SIZE - 1u)) ||
        tail < USERVM_BASE || tail >= USERVM_END || bytes > USERVM_END - tail) return -1;
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        const uservm_region_t *r = &vm->regions[i];
        uint32_t span = r->pages * PAGE_SIZE;
        if (!(r->flags & REGION_SPARSE) || tail < r->base || tail + bytes != r->base + span)
            continue;
        return uservm_trim(vm, pd, r->base, span, tail - r->base, require_unbacked);
    }
    return -1;
}

int uservm_decommit(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes) {
    if (!sparse_range(vm, base, bytes)) return -1;
    uint32_t pages = bytes / PAGE_SIZE;
    drop_sparse(vm, base, pages, 1);
    prune_tables(vm, pd, base, pages);
    return 0;
}

int uservm_edit(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t op) {
    if (op == 0 || op == RUNTIME_VM_READ_ONLY || op == RUNTIME_VM_NO_ACCESS)
        return uservm_set_access(vm, pd, base, bytes, op);
    if (op == RUNTIME_VM_RESET) return uservm_decommit(vm, pd, base, bytes);
    if (op == RUNTIME_VM_UNMAP) {
        uservm_region_t *r = region(vm, base);
        if (r && (r->shared || (r->flags & REGION_FILE)) && bytes == r->pages * PAGE_SIZE)
            return uservm_release(vm, pd, base);
    }
    if (!sparse_range(vm, base, bytes)) return -1;
    if (op == RUNTIME_VM_DISCARD) {
        /* No demand paging yet: keep the existing permissions and zero
         * backed frames through the kernel alias, including hidden pages. */
        uint32_t first = (base - USERVM_BASE) / PAGE_SIZE;
        for (uint32_t i = 0; i < bytes / PAGE_SIZE; ++i) {
            uint32_t *p = pte(vm, first + i);
            if (p && (*p & VM_BACKED)) memset(pmm_pointer(*p & ~(PAGE_SIZE - 1u)), 0, PAGE_SIZE);
        }
        return 0;
    }
    if (op != RUNTIME_VM_UNMAP) return -1;
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        uservm_region_t *r = &vm->regions[i];
        uint32_t end = r->base + r->pages * PAGE_SIZE;
        if (!(r->flags & REGION_SPARSE) || base < r->base || base + bytes > end) continue;
        uint32_t left = (base - r->base) / PAGE_SIZE, right = (end - base - bytes) / PAGE_SIZE;
        /* Claim any required descriptor before touching page tables. */
        uservm_region_t *suffix = left && right ? empty_region(vm) : r;
        if (!suffix) return -1;
        drop_sparse(vm, base, bytes / PAGE_SIZE, 1);
        prune_tables(vm, pd, base, bytes / PAGE_SIZE);
        if (left) r->pages = left;
        else *r = (uservm_region_t){0};
        if (right) *suffix = (uservm_region_t){base + bytes, right, REGION_SPARSE, 0, 0, 0};
        return 0;
    }
    return -1;
}

int uservm_protect_range(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t bytes, uint32_t flags) {
    if ((flags & ~RUNTIME_VM_READ_ONLY) || !sparse_range(vm, base, bytes)) return -1;
    uint32_t first = (base - USERVM_BASE) / PAGE_SIZE, pages = bytes / PAGE_SIZE;
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t *p = pte(vm, first + i);
        if (!p || !(*p & PTE_P)) return -1; /* no partial update on failure */
    }
    for (uint32_t i = 0; i < pages; ++i) {
        uint32_t *p = pte(vm, first + i);
        if (flags & RUNTIME_VM_READ_ONLY) *p &= ~PTE_RW;
        else *p |= PTE_RW;
    }
    paging_switch_cr3(pd);
    return 0;
}

int uservm_release(uservm_t *vm, uint32_t pd, uint32_t base) {
    uservm_region_t *r = region(vm, base);
    if (!r) return -1;
    if (r->flags & REGION_SPARSE) uservm_decommit(vm, pd, r->base, r->pages * PAGE_SIZE);
    else {
        set_pages(vm, r, 0);
        paging_switch_cr3(pd);  /* remove stale user access before reusing physical pages */
        release_pages(r);
        prune_tables(vm, pd, base, r->pages);
    }
    *r = (uservm_region_t){0};
    return 0;
}

int uservm_protect(uservm_t *vm, uint32_t pd, uint32_t base, uint32_t flags) {
    if (flags & ~RUNTIME_VM_READ_ONLY) return -1;
    uservm_region_t *r = region(vm, base);
    if (!r || (r->flags & REGION_SPARSE)) return -1;
    if (r->flags & (REGION_FILE | REGION_FIXED_RO)) return flags == RUNTIME_VM_READ_ONLY ? 0 : -1;
    r->flags = flags;
    set_pages(vm, r, 1);
    paging_switch_cr3(pd);
    return 0;
}

void uservm_destroy(uservm_t *vm, uint32_t pd) {
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        uservm_region_t *r = &vm->regions[i];
        if (r->flags & REGION_SPARSE) drop_sparse(vm, r->base, r->pages, 0);
        else if (r->pages) release_pages(r);
    }
    for (uint32_t i = 0; i < USERVM_TABLES; ++i) {
        if (!vm->pt[i]) continue;
        ((uint32_t *)pd)[USERVM_PDI + i] = 0;
        pmm_free_page(vm->pt[i]);
    }
    memset(vm, 0, sizeof(*vm));
}

int uservm_clone(const uservm_t *src, uservm_t *dst, uint32_t child_pd) {
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        const uservm_region_t *r = &src->regions[i];
        if (!r->pages) continue;
        if (r->flags & REGION_SPARSE) {
            dst->regions[i] = *r;
            uint32_t first = (r->base - USERVM_BASE) / PAGE_SIZE;
            for (uint32_t j = 0; j < r->pages; ++j) {
                const uint32_t *src_table = (const uint32_t *)src->pt[(first + j) / TABLE_PAGES];
                if (!src_table) continue;
                uint32_t entry = src_table[(first + j) % TABLE_PAGES];
                if (!(entry & (PTE_P | VM_HIDDEN))) continue;
                if (!dst->pt[(first + j) / TABLE_PAGES] &&
                    prepare_tables(dst, child_pd, r->base + j * PAGE_SIZE, 1) != 0) goto fail;
                uint32_t phys;
                if (pmm_alloc_scatter(&phys, 1) != 0) goto fail;
                memcpy(pmm_pointer(phys), pmm_pointer(entry & ~(PAGE_SIZE - 1u)), PAGE_SIZE);
                *pte(dst, first + j) = phys | (entry & (PTE_P | PTE_US | PTE_RW | VM_HIDDEN));
            }
            continue;
        }
        pmm_frames_t *frames = r->shared ? r->frames : pmm_frames_alloc(r->pages, r->frames);
        if (!frames) goto fail;
        if (prepare_tables(dst, child_pd, r->base, r->pages) != 0) {
            if (!r->shared) pmm_frames_release(frames);
            goto fail;
        }
        if (r->shared) shared_hold(r->shared);
        dst->regions[i] = *r;
        dst->regions[i].frames = frames;
        set_pages(dst, &dst->regions[i], 1);
    }
    return 0;
fail:
    uservm_destroy(dst, child_pd);
    return -1;
}

uint32_t uservm_wait_word(const uservm_t *vm, uint32_t address, int allow_private) {
    if (address & 3u) return 0;
    for (unsigned i = 0; i < USERVM_REGIONS; ++i) {
        const uservm_region_t *r = &vm->regions[i];
        if (!r->pages || (!r->shared && !allow_private) || address < r->base) continue;
        uint32_t off = address - r->base;
        if (off >= r->pages * PAGE_SIZE) continue;
        if (r->flags & REGION_SPARSE) {
            uint32_t page = (address - USERVM_BASE) / PAGE_SIZE;
            const uint32_t *table = (const uint32_t *)vm->pt[page / TABLE_PAGES];
            uint32_t entry = table ? table[page % TABLE_PAGES] : 0;
            return (entry & PTE_P) ? (entry & ~(PAGE_SIZE - 1u)) + (off % PAGE_SIZE) : 0;
        }
        uint32_t index = r->first_page + off / PAGE_SIZE;
        for (const pmm_frames_t *node = r->frames; node; node = node->next) {
            if (index < node->count)
                return node->phys[index] + (off % PAGE_SIZE);
            index -= node->count;
        }
    }
    return 0;
}

uint32_t uservm_thread_stack_top(uservm_t *vm, uint32_t base) {
    uservm_region_t *r = region(vm, base);
    if (!r || r->shared || (r->flags & (RUNTIME_VM_READ_ONLY | REGION_SPARSE)) ||
        r->pages * PAGE_SIZE < RUNTIME_THREAD_MIN_STACK)
        return 0;
    return base + r->pages * PAGE_SIZE;
}
