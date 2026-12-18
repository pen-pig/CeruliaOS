/* VM-backed process allocator for the optional freestanding CRT. */
#include "runtime_crt.h"
#include "runtime_sync.h"

enum { UNIT = 16, PAGE = 4096, FIRST_CHUNK = 64 * 1024, CHUNK_TARGET = 4 * 1024 * 1024 };
enum { ALLOCATED = 0xc311a110u };
typedef struct __attribute__((aligned(UNIT))) block {
    size_t span;                 /* includes this header, always UNIT-aligned */
    struct block *next;
    uint32_t tag;
} block_t;
_Static_assert(sizeof(block_t) == UNIT && sizeof(uintptr_t) == 4, "i386 heap layout");

static cerulia_mutex_t heap_lock = CERULIA_MUTEX_INIT;
static block_t *free_blocks;
static size_t next_chunk = FIRST_CHUNK;
static size_t held_bytes, live_bytes;

/* Chromium's tracing allocator snapshot. Do not allocate while sampling. */
void cerulia_heap_usage(size_t *held, size_t *live) {
    if (cerulia_mutex_lock(&heap_lock) != 0) abort();
    *held = held_bytes;
    *live = live_bytes;
    if (cerulia_mutex_unlock(&heap_lock) != 0) abort();
}

/* Caller holds heap_lock. Blocks are sorted by user address. The runtime
 * keeps its VM regions until exit, so adjacent regions can be coalesced. */
static void insert_free(block_t *block) {
    block_t **link = &free_blocks;
    block_t *prev = 0;
    while (*link && (uintptr_t)*link < (uintptr_t)block) {
        prev = *link;
        link = &prev->next;
    }
    block_t *next = *link;
    block->tag = 0;
    block->next = next;
    if (next && (uintptr_t)block + block->span == (uintptr_t)next) {
        block->span += next->span;
        block->next = next->next;
    }
    if (prev && (uintptr_t)prev + prev->span == (uintptr_t)block) {
        prev->span += block->span;
        prev->next = block->next;
    } else {
        *link = block;
    }
}

static void *take_block(size_t size, size_t alignment) {
    for (block_t **link = &free_blocks; *link; link = &(*link)->next) {
        block_t *hole = *link;
        uintptr_t start = (uintptr_t)hole;
        uintptr_t end = start + hole->span;
        uintptr_t payload = (start + sizeof(block_t) + alignment - 1u) & ~(alignment - 1u);
        uintptr_t header = payload - sizeof(block_t);
        // A left fragment needs a header plus at least one aligned payload.
        if (header != start && header - start < sizeof(block_t) + UNIT) {
            payload += alignment;
            header += alignment;
        }
        if (payload < start || payload > end || size > end - payload) continue;
        block_t *next = hole->next;
        uintptr_t rest = payload + size;
        if (end - rest >= sizeof(block_t) + UNIT) {
            block_t *tail = (block_t *)rest;
            *tail = (block_t){end - rest, next, 0};
            next = tail;
        } else {
            rest = end;
        }
        if (header != start) {
            hole->span = header - start;
            hole->next = next;
        } else {
            *link = next;
        }
        *(block_t *)header = (block_t){rest - header, 0, ALLOCATED};
        live_bytes += rest - payload;
        return (void *)payload;
    }
    return 0;
}

static int grow(size_t required) {
    size_t chunk = required > next_chunk ? required : next_chunk;
    int addr = cerulia_call3(SYS_VM_ALLOC, chunk, 0, 0);
    if (addr <= 0 && chunk != required) {
        chunk = required;
        addr = cerulia_call3(SYS_VM_ALLOC, chunk, 0, 0);
    }
    if (addr <= 0) return -1;
    block_t *block = (block_t *)(uintptr_t)addr;
    block->span = chunk;
    held_bytes += chunk;
    insert_free(block);
    if (next_chunk < CHUNK_TARGET && chunk >= next_chunk) next_chunk *= 2;
    return 0;
}

static void *allocate(size_t size, size_t alignment) {
    if (!alignment || (alignment & (alignment - 1u))) return 0;
    if (alignment < UNIT) alignment = UNIT;
    if (!size) size = 1;
    /* Include enough for alignment and a usable left fragment. Ordinary
     * 16-byte allocations need no extra alignment padding. */
    size_t aligned, required;
    if (__builtin_add_overflow(size, UNIT - 1u, &aligned)) return 0;
    aligned &= ~(size_t)(UNIT - 1u);
    required = aligned;
    if (alignment > UNIT && (__builtin_add_overflow(required, alignment, &required) ||
                            __builtin_add_overflow(required, UNIT, &required))) return 0;
    if (__builtin_add_overflow(required, sizeof(block_t) + PAGE - 1u, &required)) return 0;
    required &= ~(size_t)(PAGE - 1u);
    if (cerulia_mutex_lock(&heap_lock) != 0) return 0;
    void *ptr = take_block(aligned, alignment);
    if (!ptr && grow(required) == 0) ptr = take_block(aligned, alignment);
    if (cerulia_mutex_unlock(&heap_lock) != 0) abort();
    return ptr;
}

void *malloc(size_t size) {
    return allocate(size, UNIT);
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (!alignment || (alignment & (alignment - 1u)) || (size & (alignment - 1u))) return 0;
    return allocate(size, alignment);
}

int posix_memalign(void **result, size_t alignment, size_t size) {
    /* musl i386 errno ABI: POSIX returns the error, does not change *result. */
    if (alignment < sizeof(void*) || (alignment & (alignment - 1u))) return 22;
    void *ptr = allocate(size, alignment);
    if (!ptr) return 12;
    *result = ptr;
    return 0;
}

size_t malloc_usable_size(void *ptr) {
    if (!ptr) return 0;
    const block_t *block = (const block_t *)ptr - 1;
    if (block->tag != ALLOCATED) abort();
    return block->span - sizeof(block_t);
}

void free(void *ptr) {
    if (!ptr) return;
    block_t *block = (block_t *)ptr - 1;
    if (cerulia_mutex_lock(&heap_lock) != 0) abort();
    if (block->tag != ALLOCATED) abort();
    live_bytes -= block->span - sizeof(block_t);
    insert_free(block);
    if (cerulia_mutex_unlock(&heap_lock) != 0) abort();
}

void *calloc(size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) return 0;
    void *ptr = malloc(total);
    if (ptr) __builtin_memset(ptr, 0, total);
    return ptr;
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (!size) {
        free(ptr);
        return 0;
    }
    size_t available = malloc_usable_size(ptr);
    if (available >= size) return ptr;
    void *result = malloc(size);
    if (result) {
        __builtin_memcpy(result, ptr, available);
        free(ptr);
    }
    return result;
}
