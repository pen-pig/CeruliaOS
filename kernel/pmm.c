/*
 * pmm.c - 物理页帧分配器（步骤 5a）
 *
 * A page can be allocated only when admitted by the boot memory policy
 * and not already allocated. Firmware holes are not counted as allocations.
 */
#include "pmm.h"
#include "irqflags.h"
#include "paging.h"
#include "mem.h"

#define BITS_PER_WORD   32u
#define BITMAP_WORDS    ((PMM_POOL_PAGES + BITS_PER_WORD - 1u) / BITS_PER_WORD)

static uint32_t g_bitmap[BITMAP_WORDS];
static uint32_t g_usable[BITMAP_WORDS];
static uint32_t g_used;          /* 已分配页数（统计，避免每次遍历位图） */
static uint32_t g_total, g_scan_end;
static int      g_ready;
static int      g_handoff_applied;

/* ---------- 位图原语 ---------- */

static int bit_get(uint32_t i) {
    return (g_bitmap[i / BITS_PER_WORD] >> (i % BITS_PER_WORD)) & 1u;
}

static void bit_set(uint32_t i) {
    g_bitmap[i / BITS_PER_WORD] |= (1u << (i % BITS_PER_WORD));
}

static void bit_clear(uint32_t i) {
    g_bitmap[i / BITS_PER_WORD] &= ~(1u << (i % BITS_PER_WORD));
}

static int allowed(uint32_t i) {
    return (g_usable[i / BITS_PER_WORD] >> (i % BITS_PER_WORD)) & 1u;
}

static void allow(uint32_t i, int yes) {
    uint32_t bit = 1u << (i % BITS_PER_WORD);
    if (yes) g_usable[i / BITS_PER_WORD] |= bit;
    else g_usable[i / BITS_PER_WORD] &= ~bit;
}

static int in_pool(uint32_t phys, uint32_t n) {
    if (phys == 0 || (phys & (PMM_PAGE_SIZE - 1u)) != 0) return 0;
    if (phys < PMM_POOL_START) return 0;
    if (n == 0) return 0;
    /* 上界检查用减法避免 phys + n*PAGE 的溢出 */
    return phys < PMM_POOL_END && n <= (PMM_POOL_END - phys) / PMM_PAGE_SIZE;
}

static uint32_t idx_of(uint32_t phys) {
    return (phys - PMM_POOL_START) / PMM_PAGE_SIZE;
}

/* ---------- 对外 API ---------- */

void pmm_init(void) {
    memset(g_bitmap, 0, sizeof(g_bitmap));
    memset(g_usable, 0, sizeof(g_usable));
    g_used = g_total = 0;
    g_scan_end = 0;
    g_handoff_applied = 0;
    /* Old BIOS compatibility. Stage2 already checks the legacy minimum. */
    for (; g_scan_end < idx_of(PMM_LEGACY_END); ++g_scan_end) {
        allow(g_scan_end, 1);
        ++g_total;
    }
    g_ready = 1;
}

uint32_t pmm_alloc_page(void) {
    return pmm_alloc_pages(1);
}

uint32_t pmm_alloc_pages(uint32_t n) {
    if (!g_ready || n == 0 || n > g_total) return 0;

    /* 「找到连续空位」与「置位占用」之间不能断开：否则两次并发分配会选中
     * 同一段物理页——典型的 double allocation，同一块内存同时给两个所有者，
     * 比泄漏难查得多。约束见 irqflags.h。 */
    uint32_t f = irq_save_disable();
    uint32_t res = 0;

    /* First fit; never bridge firmware holes in a contiguous allocation. */
    uint32_t run = 0;
    for (uint32_t i = 0; i < g_scan_end && i < idx_of(PMM_IDENTITY_END) && n <= g_total - g_used; i++) {
        if (allowed(i) && !bit_get(i)) {
            run++;
            if (run == n) {
                uint32_t first = i + 1u - n;
                for (uint32_t k = 0; k < n; k++) bit_set(first + k);
                g_used += n;
                res = PMM_POOL_START + first * PMM_PAGE_SIZE;
                break;
            }
        } else {
            run = 0;
        }
    }
    irq_restore(f);
    return res;                         /* 0 = 池耗尽 */
}

int pmm_alloc_scatter(uint32_t *out, uint32_t n) {
    if (!g_ready || !out || !n) return -1;
    uint32_t f = irq_save_disable();
    if (n > g_total - g_used) { irq_restore(f); return -1; }

    uint32_t count = 0;
    uint32_t words = (g_scan_end + BITS_PER_WORD - 1u) / BITS_PER_WORD;
    /* Prefer high frames, leaving identity-mapped RAM for page tables,
     * kernel objects and stacks. Fill from the end to preserve ordering. */
    for (uint32_t w = words; w && count < n;) {
        --w;
        uint32_t available = g_usable[w] & ~g_bitmap[w];
        while (available && count < n) {
            uint32_t bit = 31u - (uint32_t)__builtin_clz(available);
            uint32_t mask = 1u << bit;
            available &= ~mask;
            g_bitmap[w] |= mask;
            out[n - ++count] = PMM_POOL_START + (w * BITS_PER_WORD + bit) * PMM_PAGE_SIZE;
        }
    }
    if (count != n) {
        while (count) bit_clear(idx_of(out[n - count--]));
        irq_restore(f);
        return -1;
    }
    g_used += n;
    irq_restore(f);
    return 0;
}

_Static_assert(sizeof(pmm_frames_t) == PMM_PAGE_SIZE, "one frame-list node per page");
#define FRAMES_PER_NODE (PMM_PAGE_SIZE / sizeof(uint32_t) - 2u)

void pmm_frames_release(pmm_frames_t *head) {
    while (head) {
        pmm_frames_t *next = head->next;
        for (uint32_t i = 0; i < head->count; ++i)
            if (head->phys[i]) pmm_free_page(head->phys[i]);
        pmm_free_page((uint32_t)head);
        head = next;
    }
}

pmm_frames_t *pmm_frames_take(pmm_frames_t *src, uint32_t first, uint32_t count) {
    pmm_frames_t *head = 0, **link = &head;
    while (src && first >= src->count) {
        first -= src->count;
        src = src->next;
    }
    /* Pack destination nodes exactly like pmm_frames_alloc so the resulting
     * list can be cloned at fork even if first was mid-node. */
    while (count) {
        pmm_frames_t *node = (pmm_frames_t *)pmm_alloc_page();
        if (!node) goto fail;
        node->next = 0;
        node->count = 0;
        *link = node;
        link = &node->next;
        while (count && node->count < FRAMES_PER_NODE) {
            if (!src || first >= src->count || !src->phys[first]) goto fail;
            node->phys[node->count++] = src->phys[first];
            src->phys[first] = 0;
            if (++first == src->count) { first = 0; src = src->next; }
            --count;
        }
    }
    return head;
fail:
    pmm_frames_release(head);
    return 0;
}

pmm_frames_t *pmm_frames_alloc(uint32_t pages, const pmm_frames_t *source) {
    if (!pages || pages > pmm_free_count()) return 0;
    pmm_frames_t *head = 0;
    pmm_frames_t **link = &head;
    int cloning = source != 0;
    while (pages) {
        uint32_t count = pages < FRAMES_PER_NODE ? pages : FRAMES_PER_NODE;
        if (cloning && (!source || source->count != count)) goto fail;
        pmm_frames_t *node = (pmm_frames_t *)pmm_alloc_page();
        if (!node) goto fail;
        node->next = 0;
        node->count = 0;
        *link = node;
        if (pmm_alloc_scatter(node->phys, count) != 0) goto fail;
        node->count = count;
        for (uint32_t i = 0; i < count; ++i) {
            void *page = pmm_pointer(node->phys[i]);
            if (source) memcpy(page, pmm_pointer(source->phys[i]), PMM_PAGE_SIZE);
            else memset(page, 0, PMM_PAGE_SIZE);
        }
        if (source) source = source->next;
        pages -= count;
        link = &node->next;
    }
    if (source) goto fail;
    return head;
fail:
    pmm_frames_release(head);
    return 0;
}

uint32_t pmm_frames_phys_at(const pmm_frames_t *frames, uint32_t index) {
    for (; frames; frames = frames->next) {
        if (index < frames->count) return frames->phys[index];
        index -= frames->count;
    }
    return 0;
}

static int frame_io(const pmm_frames_t *node, uint32_t off, uint8_t *dst,
                    const uint8_t *src, uint32_t size) {
    uint32_t index = off / PMM_PAGE_SIZE;
    uint32_t skip = off % PMM_PAGE_SIZE;
    while (node && index >= node->count) {
        index -= node->count;
        node = node->next;
    }
    while (size && node) {
        uint32_t n = PMM_PAGE_SIZE - skip;
        if (n > size) n = size;
        if (!node->phys[index]) return -1; /* transferred out of a snapshot */
        void *page = pmm_pointer(node->phys[index] + skip);
        if (dst) { memcpy(dst, page, n); dst += n; }
        else { memcpy(page, src, n); src += n; }
        size -= n;
        skip = 0;
        if (++index == node->count) { node = node->next; index = 0; }
    }
    return size ? -1 : 0;
}

int pmm_frames_read(const pmm_frames_t *frames, uint32_t offset, void *dst, uint32_t size) {
    return !dst && size ? -1 : frame_io(frames, offset, dst, 0, size);
}

int pmm_frames_write(const pmm_frames_t *frames, uint32_t offset, const void *src, uint32_t size) {
    return !src && size ? -1 : frame_io(frames, offset, 0, src, size);
}

int pmm_free_page(uint32_t phys) {
    return pmm_free_pages(phys, 1);
}

int pmm_free_pages(uint32_t phys, uint32_t n) {
    if (!g_ready || !in_pool(phys, n)) return -1;

    uint32_t first = idx_of(phys);
    if (first + n > PMM_POOL_PAGES) return -1;

    /* 「检测是否已空闲」与「清位」必须一气呵成：否则同一区间的两次并发
     * 释放都会通过重复释放检测（两者都读到 bit=1），各自清位后 g_used
     * 被多减，真正的 double free 反而被漏掉。 */
    uint32_t f = irq_save_disable();
    int res = 0;

    /* 重复释放检测：只要有一位已经是 0（空闲），说明调用方给错了范围 */
    for (uint32_t k = 0; k < n; k++) {
        if (!allowed(first + k) || !bit_get(first + k)) { res = -1; break; }
    }
    if (res == 0) {
        for (uint32_t k = 0; k < n; k++) bit_clear(first + k);
        g_used -= n;
    }
    irq_restore(f);
    return res;
}

uint32_t pmm_total_pages(void) { return g_total; }
uint32_t pmm_used_pages(void)  { return g_used; }
uint32_t pmm_free_count(void) { return g_total - g_used; }

/* ---------- 自检 ---------- */

static void phex(pmm_puts_fn out, uint32_t v) {
    static const char h[] = "0123456789ABCDEF";
    char s[12];
    int n = 0;
    do { s[n++] = h[v & 0xFu]; v >>= 4; } while (v);
    while (n < 8) s[n++] = '0';
    while (n) { char c = s[--n]; char t[2] = { c, 0 }; out(t); }
}

static void pdec(pmm_puts_fn out, uint32_t v) {
    char s[16];
    int n = 0;
    if (v == 0) s[n++] = '0';
    while (v) { s[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n) { char c = s[--n]; char t[2] = { c, 0 }; out(t); }
}

static void pmm_null_puts(const char *s) { (void)s; }

int pmm_selftest(pmm_puts_fn out) {
    /* out==NULL：静默模式（开机自检用），只跑断言不打印 */
    if (!out) { out = pmm_null_puts; }
    int fail = 0;
    /* UEFI boots enter with firmware pages pre-marked; leak check must
     * compare against this baseline, not absolute zero. */
    uint32_t used_base = pmm_used_pages();

    out("pmm self-test:\n");
    out("  pool 0x"); phex(out, PMM_POOL_START);
    out("-0x");        phex(out, PMM_POOL_END);
    out(" ("); pdec(out, g_total); out(" admitted pages)\n");

    /* 1) 单页分配/回收：地址必须落在池内且 4KB 对齐 */
    uint32_t a = pmm_alloc_page();
    int ok = (a != 0) && in_pool(a, 1);
    out("  alloc page -> 0x"); phex(out, a);
    out(ok ? " [OK]\n" : " [FAIL]\n");
    if (!ok) fail++;

    /* 2) 两次分配不能给同一页 */
    uint32_t b = pmm_alloc_page();
    ok = (b != 0) && (b != a);
    out("  distinct pages: ");
    out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
    if (!ok) fail++;

    /* 3) 释放后计数回退；重复释放必须被拒 */
    uint32_t before = pmm_used_pages();
    ok = (pmm_free_page(a) == 0) && (pmm_used_pages() == before - 1u);
    out("  free + count: ");
    out(ok ? "[OK]\n" : "[FAIL]\n");
    if (!ok) fail++;

    ok = (pmm_free_page(a) != 0);          /* 重复释放 */
    out("  double free rejected: ");
    out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
    if (!ok) fail++;

    /* 4) 越界地址必须被拒（池外的地址不能误释放） */
    ok = (pmm_free_page(0x00400000u) != 0) && (pmm_free_page(0) != 0);
    out("  out-of-range free rejected: ");
    out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
    if (!ok) fail++;

    /* 5) 连续多页分配（ELF 段需要） */
    uint32_t c = pmm_alloc_pages(4);
    ok = (c != 0) && in_pool(c, 4);
    out("  alloc 4 contiguous -> 0x"); phex(out, c);
    out(ok ? " [OK]\n" : " [FAIL]\n");
    if (!ok) fail++;

    if (c) pmm_free_pages(c, 4);
    if (b) pmm_free_page(b);

    /* 6) 统计收尾：全部归还后 used 应为 0（自检自身不泄漏页） */
    out("  used after test: "); pdec(out, pmm_used_pages());
    out(" / "); pdec(out, pmm_total_pages()); out("\n");
    if (pmm_used_pages() != used_base) {
        out("  [FAIL] selftest leaked pages\n");
        fail++;
    }

    out(fail == 0 ? "  result: PASS\n" : "  result: FAIL\n");
    return fail;
}

/* Firmware handoff page shared by the BIOS and UEFI loaders. */
#define FW_GFX_MAGIC_ADDR 0x5010u
#define FW_MAP_HDR        0x5020u
#define FW_MAP_DATA       0x5100u
#define FW_MAP_END        0x6000u
#define FW_E820_MAGIC     0x30323845u
#define FW_UEFI_MAGIC     0x55454649u
#define FW_UEFI_COMPLETE  0x324d4d50u  /* PMM2 compact extension */
#define E820_STRIDE       24u

static uint32_t rd32(uint32_t addr) { return *(const volatile uint32_t *)addr; }
static uint64_t rd64(uint32_t addr) {
    return (uint64_t)rd32(addr) | ((uint64_t)rd32(addr + 4) << 32);
}

static uint64_t end_of(uint64_t start, uint64_t length) {
    return length > ~(uint64_t)0 - start ? ~(uint64_t)0 : start + length;
}

static void mark_interval(uint64_t start, uint64_t end, uint32_t low,
                          uint32_t high, int usable) {
    if (start >= end || start >= high || end <= low) return;
    uint32_t first = start > low ? (uint32_t)start : low;
    uint32_t last  = end < high ? (uint32_t)end : high;
    const uint32_t mask = PMM_PAGE_SIZE - 1u;
    if (usable) {
        first = (first + mask) & ~mask;
        last &= ~mask;
    } else {
        /* An overlapping reserved byte is enough to exclude its whole page. */
        first &= ~mask;
        last = (last + mask) & ~mask;
    }
    for (uint32_t p = first; p < last; p += PMM_PAGE_SIZE) allow(idx_of(p), usable);
}

static int start_handoff(void) {
    if (!g_ready || g_handoff_applied || g_used) return 0;
    g_handoff_applied = 1;
    memset(g_usable, 0, sizeof(g_usable));
    return 1;
}

static void finish_handoff(void) {
    g_total = g_scan_end = 0;
    for (uint32_t i = 0; i < PMM_POOL_PAGES; ++i) {
        if (!allowed(i)) continue;
        uint32_t phys = PMM_POOL_START + i * PMM_PAGE_SIZE;
        uint32_t va = (uint32_t)pmm_pointer(phys);
        if (phys >= PMM_EXT_START &&
            /* Never reclaim a framebuffer or overwrite an existing alias. */
            (paging_query(phys, 0, 0) == 0 ||
             (va != phys && paging_query(va, 0, 0) == 0) ||
             paging_map(va, phys, PAGING_KRN_FLAGS | PTE_RAM_ALIAS) != 0)) {
            allow(i, 0);
            continue;
        }
        ++g_total;
        g_scan_end = i + 1;
    }
}

int pmm_apply_bios_map(void) {
    if (rd32(FW_GFX_MAGIC_ADDR) == FW_UEFI_MAGIC ||
        rd32(FW_MAP_HDR) != FW_E820_MAGIC) return 0;
    uint32_t count = rd32(FW_MAP_HDR + 4);
    if (!count || count > (FW_MAP_END - FW_MAP_DATA) / E820_STRIDE ||
        !start_handoff()) return 0;

    /* Reserved entries must win even if the firmware lists overlaps in
     * reverse order. Unknown types also exclude their address range. */
    for (int usable = 1; usable >= 0; --usable) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t d = FW_MAP_DATA + i * E820_STRIDE;
            uint32_t attr = rd32(d + 20);
            int type_ram = rd32(d + 16) == 1u && (attr & 0x0bu) == 1u;
            if (type_ram != usable) continue;
            uint64_t start = rd64(d), end = end_of(start, rd64(d + 8));
            mark_interval(start, end, PMM_POOL_START, PMM_LEGACY_END, usable);
            mark_interval(start, end, PMM_EXT_START, PMM_POOL_END, usable);
        }
    }
    finish_handoff();
    return 1;
}

int pmm_apply_uefi_map(uint32_t *usable_kb) {
    if (usable_kb) *usable_kb = 0;
    if (rd32(FW_GFX_MAGIC_ADDR) != FW_UEFI_MAGIC || !start_handoff()) return -1;
    uint32_t size = rd32(FW_MAP_HDR), stride = rd32(FW_MAP_HDR + 4);
    uint32_t data = rd32(FW_MAP_HDR + 12);
    if (data != FW_MAP_DATA || stride < 40 || (stride & 7u) ||
        size < stride || size > FW_MAP_END - FW_MAP_DATA || size % stride) {
        /* Unlike old BIOS's E801 fallback, a malformed EFI map grants no RAM. */
        finish_handoff();
        return -1;
    }
    uint32_t ext = rd32(FW_MAP_HDR + 24), count = rd32(FW_MAP_HDR + 28);
    int extend = rd32(FW_MAP_HDR + 16) == FW_UEFI_COMPLETE &&
                 ext == data + size && count <= (FW_MAP_END - ext) / 8u;
    for (uint32_t i = 0; extend && i < count; ++i) {
        uint32_t s = rd32(ext + 8u*i), e = rd32(ext + 8u*i + 4u) & ~1u;
        if (s < PMM_EXT_START || e > PMM_POOL_END || s >= e ||
            ((s | e) & (PMM_PAGE_SIZE - 1u))) extend = 0;
    }
    uint64_t total = 0;
    for (int usable = 1; usable >= 0; --usable) {
        for (uint32_t off = 0; off < size; off += stride) {
            uint32_t d = data + off, type = rd32(d);
            uint64_t start = rd64(d + 8), pages = rd64(d + 24), attr = rd64(d + 32);
            int reusable = !(attr & ((1ull << 63) | 0x28000ull)) &&
                           (type == 7 || (type >= 1 && type <= 4));
            if (reusable != usable) continue;
            if (usable && total < 0x40000000ull)
                total += pages < 0x40000000ull ? pages : 0x40000000ull;
            uint64_t end = pages > (~(uint64_t)0 / PMM_PAGE_SIZE) ? ~(uint64_t)0 :
                           end_of(start, pages * PMM_PAGE_SIZE);
            mark_interval(start, end, PMM_POOL_START, PMM_LEGACY_END, usable);
        }
        for (uint32_t i = 0; extend && i < count; ++i) {
            uint32_t s = rd32(ext + 8u*i), e = rd32(ext + 8u*i + 4u);
            if ((int)(e & 1u) == usable)
                mark_interval(s, e & ~1u, PMM_EXT_START, PMM_POOL_END, usable);
        }
    }
    if (usable_kb) *usable_kb = extend ? rd32(FW_MAP_HDR + 20) :
        (total >= 0x40000000ull ? 0xffffffffu : (uint32_t)total * 4u);
    finish_handoff();
    uint32_t legacy = 0;
    for (uint32_t i = 0; i < idx_of(PMM_LEGACY_END); ++i) legacy += allowed(i);
    return (int)(idx_of(PMM_LEGACY_END) - legacy);
}
