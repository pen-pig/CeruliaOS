/*
 * syscall.c - 系统调用实现 + 用户态启动（步骤 4c）
 */
#include "syscall.h"
#include "idt.h"
#include "tty.h"
#include "keyboard.h"
#include "paging.h"
#include "pmm.h"
#include "panic.h"
#include "task.h"
#include "fd.h"
#include "exec.h"
#include "fs.h"
#include "net.h"
#include "webipc.h"
#include "isr.h"
#include "mem.h"
#include "gdt.h"
#include "irqflags.h"
#include "rtc.h"
#include "gfxwin.h"
#include "user.h"

/* kernel_entry.asm */
extern void syscall_entry(void);
extern int  enter_usermode(uint32_t entry, uint32_t user_esp);
extern uint32_t g_user_exited;

static uint32_t g_syscalls;

/* ---------- 无 libc 的小工具 ---------- */
static uint32_t us_len(const char *s) {
    uint32_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void us_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

/* ---------- 用户指针校验（安全边界） ---------- */
/*
 * 要求 [va, va+len) 范围内每一页都：
 *   1) 已映射（present）——否则内核解引用用户指针会 #PF
 *   2) 带 PTE_US——否则用户可借系统调用读写任意内核内存
 *   3) writable=1 时还须带 PTE_RW——内核会写这块内存。少了这条，
 *      用户只要传一个只读页（将来 .text 按 W^X 映射为 RO 就是），
 *      就能让内核在解引用时 #PF 崩溃，等于一条本地 DoS。
 * 长度 0 视为通过（无需解引用）。
 */
static int user_range_ok(uint32_t va, uint32_t len, int writable) {
    if (len == 0) return 1;
    if (va + len < va) return 0;                 /* 地址环绕 */
    uint32_t first = va & ~(uint32_t)0xFFF;
    uint32_t last  = (va + len - 1) & ~(uint32_t)0xFFF;
    for (uint32_t p = first; ; p += 0x1000u) {
        uint32_t phys = 0, flags = 0;
        if (paging_query(p, &phys, &flags) != 0) return 0;
        if (!(flags & PTE_US)) return 0;
        if (writable && !(flags & PTE_RW)) return 0;
        if (p == last) break;
    }
    return 1;
}

static uint32_t private_word_key(const task_t *owner, uint32_t address) {
    if (address & 3u) return 0;
    uint32_t key = uservm_wait_word(&owner->vm, address, 1);
    if (key) return key;
    /* Never accept supervisor aliases or addresses outside the two image
     * windows and the legacy stack. Query checks both levels for U/S. */
    if (!((address >= USER_IMAGE_BASE && address < USER_STACK_TOP) ||
          (address >= USER_IMAGE_WIDE_BASE && address < USER_IMAGE_WIDE_END))) return 0;
    uint32_t phys, flags;
    if (paging_query(address, &phys, &flags) != 0 || !(flags & PTE_US)) return 0;
    return phys + (address & (PAGE_SIZE - 1u));
}

/* 系统调用陷入时压好的完整寄存器帧地址，由 syscall_entry 汇编在 call 之前存好
 * （boot/kernel_entry.asm）。用它是为了**摆脱对 C 函数 prologue 的依赖**——
 * 之前在 syscall_handler 第一条语句读 esp 再按固定下标索引，那个下标随编译器
 * 生成的 prologue（push 几个 callee-saved、sub 多少局部空间）变化，函数一改就静默错位。
 * 布局（相对该基址，单位字节）：
 *   +0 eax  +4 ebx  +8 ecx  +12 edx        （syscall_handler 的四个参数槽）
 *   +16 edi +20 esi +24 ebp +28 esp        （pusha 区前半）
 *   +32 ebx +36 edx +40 ecx +44 eax        （pusha 区后半）
 *   +48 gs  +52 fs  +56 es  +60 ds
 *   +64 EIP +68 CS  +72 EFLAGS +76 ESP +80 SS   （int 0x80 从 ring3 陷入的 iret 帧）
 */
extern uint32_t g_syscall_frame;

/* ---------- 系统调用分发 ---------- */
static int dispatch(uint32_t num, uint32_t a1, uint32_t a2, uint32_t a3);

/* The UP gate serializes validation and page table edits. Calls that sleep
 * may outlive the check, even after wakeup but before they resume. Keep
 * the pin through the final copy-out. Unknown calls conservatively pin the
 * arena; joining and futex waits retain at most one word, often outside it. */
int syscall_handler(uint32_t num, uint32_t a1, uint32_t a2, uint32_t a3) {
    task_t *t = task_current();
    if (!t || !t->is_user) return dispatch(num, a1, a2, a3);
    t->pin_low = USERVM_BASE;
    t->pin_high = USERVM_END;
    if (num == SYS_THREAD_YIELD) t->pin_low = t->pin_high = 0;
    if (num == SYS_WAIT_WORD || num == SYS_ATOMIC_WAIT32 || num == SYS_THREAD_JOIN ||
        num == SYS_WAITPID || num == SYS_READ || num == SYS_WRITE) {
        uint32_t addr = num == SYS_WAIT_WORD || num == SYS_ATOMIC_WAIT32 ? a1 : a2;
        uint32_t n = num == SYS_READ || num == SYS_WRITE ? a3 : sizeof(uint32_t);
        if (addr + n >= addr) {
            t->pin_low = addr;
            t->pin_high = addr + n;
        }
    }
    /* No user pointers survive path copy-in except the stat output. Keep
     * independent VM edits available during slow USB reads. */
    task_t *reader = 0;
    if (num == SYS_VM_MAP_FILE_RO || num == SYS_STAT || num == SYS_CREATE_DIR ||
        num == SYS_CURRENT_DIR || num == SYS_READDIR) {
        if (num == SYS_VM_MAP_FILE_RO || num == SYS_CREATE_DIR) t->pin_low = t->pin_high = 0;
        else if (num == SYS_STAT && a2 <= 0xffffffffu - 8u) {
            t->pin_low = a2; t->pin_high = a2 + 8u;
        } else if (num == SYS_CURRENT_DIR && a1 + a2 >= a1) {
            t->pin_low = a1; t->pin_high = a1 + a2;
        } else if (num == SYS_READDIR && a3 <= MAX_READDIR_ENTRIES &&
                   a2 <= 0xffffffffu - a3 * sizeof(fs_dir_entry_t)) {
            t->pin_low = a2; t->pin_high = a2 + a3 * sizeof(fs_dir_entry_t);
        }
        reader = t->thread_owner;
        if (reader && reader->closing) { t->pin_low = t->pin_high = 0; return -1; }
        if (reader) ++reader->file_reads;
    }
    int rc = dispatch(num, a1, a2, a3);
    if (reader) --reader->file_reads;
    t->pin_low = t->pin_high = 0;
    return rc;
}

static int dispatch(uint32_t num, uint32_t a1, uint32_t a2, uint32_t a3) {

    g_syscalls++;
    task_t *cur = task_current();
    if(cur&&cur->web){
        web_ipc *p=cur->web;
        int stopped=(int32_t)(g_pit_ticks-p->deadline)>=0 ||
            __atomic_load_n(p->generation,__ATOMIC_RELAXED)!=p->expected;
        if(num==SYS_EXIT){process_exit((int)a1);return -1;}
        if(num==105)return stopped; /* QuickJS interrupt callback */
        if(stopped)return -1;
        if(num==106){
            if(!user_range_ok(a1,4,1))return -1;
            memcpy((void*)a1,&p->utc,4);return 0;
        }
        if(num==107){
            if(!p->dom_text||!a2||!user_range_ok(a1,a2,0))return -1;
            int n=p->dom_text((const uint8_t*)a1,a2,0);
            if(n<=0||!a3)return n;
            if(!user_range_ok(a3,(uint32_t)n,1))return -1;
            /* Copy from the same immutable document. The caller's source
             * and destination must not alias across the two lookups. */
            if(a3<a1+a2&&a1<a3+(uint32_t)n)return -1;
            return p->dom_text((const uint8_t*)a1,a2,(uint8_t*)a3);
        }
        if(num==SYS_READ&&a1==0){
            uint32_t n=p->source_len-p->in_at;
            if(n>a3)n=a3;
            if(!n)return 0;
            if(!user_range_ok(a2,n,1))return -1;
            memcpy((void*)a2,p->source+p->in_at,n);p->in_at+=n;return (int)n;
        }
        if(num==SYS_WRITE&&a1==1){
            if(a3>p->cap-p->out_at||!user_range_ok(a2,a3,0))return -1;
            memcpy(p->output+p->out_at,(const void*)a2,a3);p->out_at+=a3;return (int)a3;
        }
        /* Even under the root desktop, no fd, filesystem, network, or
         * process operations are available to the page's renderer. */
        return -1;
    }

    task_t *owner = cur && cur->thread_owner ? cur->thread_owner : cur;
    if (cur && cur->thread_owner) {
        /* Workers borrow memory but not mutable kernel descriptor tables.
         * Non-sleeping connected IPC is serialized with leader close.
         * File reads drain before task_drop_workers cancels waits and joins. */
        switch (num) {
        case SYS_RUNTIME_CAPS: case SYS_TLS_SET: case SYS_WAIT_WORD: case SYS_WAKE_WORD:
        case SYS_ATOMIC_WAIT32: case SYS_ATOMIC_WAKE32: case SYS_MONOTONIC_MS: case SYS_REALTIME_MS:
        case SYS_GETPID: case SYS_GETTID: case SYS_THREAD_EXIT: case SYS_EXIT: case SYS_VM_ALLOC:
        case SYS_VM_RESERVE: case SYS_VM_COMMIT: case SYS_VM_TRIM:
        case SYS_VM_RELEASE_TAIL: case SYS_VM_EDIT: case SYS_VM_ALIAS: case SYS_VM_MAP_FILE_RO: case SYS_STAT:
        case SYS_STACK_BOUNDS: case SYS_MEMORY_INFO: case SYS_DNS_SERVERS: case SYS_PROCESS_INFO:
        case SYS_PROCESS_MEMORY: case SYS_SESSION_ACTIVITY: case SYS_CPU_TIME:
        case SYS_ACCOUNT_INFO: case SYS_CURRENT_DIR: case SYS_CREATE_DIR: case SYS_READDIR:
        case SYS_THREAD_CREATE: case SYS_THREAD_JOIN: case SYS_THREAD_STACK_BYTES: case SYS_THREAD_YIELD:
        case SYS_LOCAL_STREAM_READY: case SYS_LOCAL_STREAM_TRY_READ: case SYS_LOCAL_STREAM_TRY_WRITE:
        case SYS_LOCAL_STREAM_STATE:
        case SYS_LOCAL_STREAM_CONTROL:
        case SYS_VM_SHARE_INFO:
            break;
        default: return -1;
        }
    }
    switch (num) {
    case SYS_RUNTIME_CAPS:
        return (int)(fpu_capabilities() | RUNTIME_CAP_ANON_VM | RUNTIME_CAP_SHARED_VM |
                     RUNTIME_CAP_GS_TLS | RUNTIME_CAP_WAIT_WORD | RUNTIME_CAP_THREADS |
                     RUNTIME_CAP_ELF_TLS | RUNTIME_CAP_ATOMIC_WAIT | RUNTIME_CAP_WIDE_ELF |
                     RUNTIME_CAP_SCATTER_ELF | RUNTIME_CAP_THREADED_VM_ALLOC |
                     RUNTIME_CAP_VM_RESERVATION | RUNTIME_CAP_VM_PAGE_ALLOCATOR |
                     RUNTIME_CAP_REALTIME_MS | RUNTIME_CAP_VM_FILE_RO |
                     RUNTIME_CAP_VM_RELEASE_TAIL | RUNTIME_CAP_DESKTOP_SURFACE |
                     RUNTIME_CAP_STACK_BOUNDS | RUNTIME_CAP_MEMORY_INFO |
                     RUNTIME_CAP_THREAD_GROUP | RUNTIME_CAP_VM_EDIT | RUNTIME_CAP_VM_ALIAS |
                     RUNTIME_CAP_PROCESS_INFO | RUNTIME_CAP_PROCESS_SPAWN |
                     RUNTIME_CAP_SPAWN_PIPE | RUNTIME_CAP_LOCAL_STREAM |
                     RUNTIME_CAP_LOCAL_STREAM_TRY_IO | RUNTIME_CAP_LOCAL_PIPE_RIGHTS |
                     RUNTIME_CAP_VM_SHARE_FD);
    case SYS_ACCOUNT_INFO: {
        if (a2 || a3 || !user_signed_in() ||
            !user_range_ok(a1, sizeof(runtime_account_t), 1)) return -1;
        runtime_account_t account = {0};
        const char *name = user_current_name(), *home = user_home();
        uint32_t n = us_len(name), h = us_len(home);
        if (!n || n >= sizeof(account.name) || !h || h >= sizeof(account.home)) return -1;
        account.uid = user_current_uid();
        account.gid = user_current_gid();
        us_copy(account.name, name, n);
        us_copy(account.home, home, h);
        us_copy((void *)a1, &account, sizeof(account));
        return 0;
    }
    case SYS_CURRENT_DIR: {
        if (!a2 || a3) return -1;
        fs_operation_lock();
        const char *path = fs_cwd_path();
        uint32_t n = us_len(path);
        int rc = -1;
        if (n >= a2) rc = -2;
        else if (n && user_range_ok(a1, n + 1u, 1)) {
            us_copy((void *)a1, path, n + 1u);
            rc = (int)n;
        }
        fs_operation_unlock();
        return rc;
    }
    case SYS_CREATE_DIR: {
        if (a2 || a3 || !user_signed_in() || a1 > 0xffffffffu - 255u) return -1;
        char path[256];
        uint32_t i = 0;
        for (; i < sizeof(path); ++i) {
            if (!user_range_ok(a1 + i, 1, 0)) return -1;
            path[i] = ((const char *)a1)[i];
            if (!path[i]) break;
        }
        if (!i || i == sizeof(path) || path[0] != '/') return -1;
        fs_operation_lock();
        uint32_t size;
        uint8_t dir;
        int rc = fs_stat(path, &size, &dir) == 0 ? -3 : fs_mkdir(path);
        fs_operation_unlock();
        return rc;
    }
    case SYS_DNS_SERVERS: {
        if (!cur || !cur->is_user || a3 || !a2 || a2 > 16u || !user_range_ok(a1, a2 * 4u, 1))
            return -1;
        uint32_t count = net_dns_server_count();
        if (count > a2) count = a2;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t be = net_dns_server_at(i);
            uint8_t *dst = (uint8_t *)a1 + i * 4u;
            dst[0] = be >> 24;
            dst[1] = be >> 16;
            dst[2] = be >> 8;
            dst[3] = be;
        }
        return (int)count;
    }
    case SYS_MEMORY_INFO: {
        if (!cur || !cur->is_user || a2 || a3 ||
            !user_range_ok(a1, sizeof(runtime_memory_info_t), 1)) return -1;
        runtime_memory_info_t info = {pmm_total_pages(), pmm_free_count(), PAGE_SIZE};
        us_copy((void *)a1, &info, sizeof(info));
        return 0;
    }
    case SYS_PROCESS_INFO: {
        if (a3 || !user_range_ok(a2, sizeof(runtime_process_info_t), 1)) return -1;
        runtime_process_info_t info;
        uint64_t started_ms, cpu_ms;
        int pid = task_process_info(owner, a1, &info.parent_pid, &started_ms, &cpu_ms);
        if (pid <= 0) return -1;
        info.pid = (uint32_t)pid;
        info.started_ms = started_ms;
        info.cpu_ms = cpu_ms;
        us_copy((void *)a2, &info, sizeof(info));
        return 0;
    }
    case SYS_CPU_TIME: {
        if (!cur || !cur->is_user || a2 || a3 ||
            !user_range_ok(a1, sizeof(runtime_cpu_time_t), 1)) return -1;
        runtime_cpu_time_t snapshot;
        cpu_sample_snapshot(&snapshot.user_ms, &snapshot.kernel_ms, &snapshot.idle_ms);
        us_copy((void *)a1, &snapshot, sizeof(snapshot));
        return 0;
    }
    case SYS_SESSION_ACTIVITY: {
        if (!cur || !cur->is_user || a2 || a3 ||
            !user_range_ok(a1, sizeof(runtime_session_activity_t), 1)) return -1;
        runtime_session_activity_t state = {0};
        state.idle_ms = session_idle_ms(&state.locked);
        us_copy((void *)a1, &state, sizeof(state));
        return 0;
    }
    case SYS_DIRECTORY_CLAIM: {
        if (!cur || cur != owner || !cur->is_user || a2 || a3) return -1;
        char path[256];
        if (a1) {
            uint32_t i = 0;
            for (; i < sizeof(path); i++) {
                if (a1 + i < a1 || !user_range_ok(a1 + i, 1, 0)) return -1;
                path[i] = ((const char *)a1)[i];
                if (!path[i]) break;
            }
            if (i == sizeof(path) || !i || path[0] != '/') return -1;
        }
        fs_operation_lock();
        uint32_t directory = a1 ? fs_claimable_directory(path) : 0;
        int result = a1 && !directory ? -1 : task_claim_directory(owner, directory);
        fs_operation_unlock();
        return result;
    }
    case SYS_PROCESS_MEMORY: {
        if (a3 || !user_range_ok(a2, sizeof(runtime_process_memory_t), 1)) return -1;
        runtime_process_memory_t info = {.bytes_per_page = PAGE_SIZE};
        if (task_process_rss_pages(owner, a1, &info.resident_pages)) return -1;
        us_copy((void *)a2, &info, sizeof(info));
        return 0;
    }
    case SYS_PROCESS_SPAWN:
    case SYS_PROCESS_SPAWN_PIPE: {
        /* The leader owns process creation; do not make worker fds mutable.
         * Validate and copy inputs before exec reaches a blocking disk read. */
        if (!cur || !cur->is_user || cur != owner || !cur->pd_phys) return -1;
        runtime_spawn_request_t request = {.argv_addr = a2, .argv_bytes = a3};
        if (num == SYS_PROCESS_SPAWN_PIPE) {
            if (a3 || !user_range_ok(a2, sizeof(request), 0)) return -1;
            us_copy(&request, (const void *)a2, sizeof(request));
            if (request.map_count > RUNTIME_SPAWN_MAP_MAX) return -1;
        }
        if (!request.argv_bytes || request.argv_bytes > RUNTIME_SPAWN_ARG_BYTES ||
            !user_range_ok(request.argv_addr, request.argv_bytes, 0)) return -1;
        char path[RUNTIME_SPAWN_PATH_BYTES];
        uint32_t n = 0;
        for (; n < sizeof(path); ++n) {
            if (a1 + n < a1 || !user_range_ok(a1 + n, 1, 0)) return -1;
            path[n] = *(const char *)(a1 + n);
            if (!path[n]) break;
        }
        if (n == sizeof(path) || n < 2 || path[0] != '/') return -1;
        _Static_assert(RUNTIME_SPAWN_ARG_BYTES <= PAGE_SIZE, "spawn snapshot size");
        uint32_t snapshot = pmm_alloc_pages(1);
        if (!snapshot) return -3;
        us_copy((void *)snapshot, (const void *)request.argv_addr, request.argv_bytes);
        cur->pin_low = cur->pin_high = 0;
        int pid;
        int rc = exec_file_vector(path, (const char *)snapshot, request.argv_bytes,
                                  request.map, request.map_count, &pid);
        pmm_free_pages(snapshot, 1);
        return rc < 0 ? rc : pid;
    }
    case SYS_THREAD_YIELD:
        if (a1 || a2 || a3) return -1;
        task_yield();
        return 0;
    case SYS_THREAD_CREATE:
        return task_create_thread(a1, a2, a3);
    case SYS_THREAD_JOIN:
        if (a3 > RUNTIME_JOIN_NONBLOCK || (a2 && !user_range_ok(a2, sizeof(uint32_t), 1)))
            return -1;
        return task_join_thread((int)a1, (uint32_t *)a2, (int)a3);
    case SYS_THREAD_EXIT:
        if (!cur || !cur->thread_owner) return -1;
        process_exit((int)(a1 & 255u));
        return -1;
    case SYS_GETTID:
        return cur ? (int)cur->pid : 0;
    case SYS_THREAD_STACK_BYTES:
        if (!owner || !owner->pd_phys) return -1;
        return (int)(RUNTIME_THREAD_MIN_STACK +
                     ((elf_tls_stack_extra(&owner->img.tls) + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u)));
    case SYS_STACK_BOUNDS: {
        if (!owner || !owner->pd_phys || !cur || !cur->is_user || a2 || a3 ||
            !user_range_ok(a1, sizeof(runtime_stack_bounds_t), 1)) return -1;
        runtime_stack_bounds_t bounds;
        if (cur->thread_owner) {
            bounds.low = cur->thread_stack;
            bounds.high = uservm_thread_stack_top(&owner->vm, bounds.low);
        } else {
            if (!cur->user_stack_phys || !cur->user_stack_pages ||
                cur->user_stack_pages >= USER_STACK_TOP / PAGE_SIZE) return -1;
            bounds.high = USER_STACK_TOP;
            bounds.low = USER_STACK_TOP - cur->user_stack_pages * PAGE_SIZE;
        }
        uint32_t tp;
        if (elf_tls_stack_layout(&owner->img.tls, bounds.low,
                                 &bounds.high, &tp) != 0 ||
            bounds.high <= bounds.low) return -1;
        memcpy((void *)a1, &bounds, sizeof(bounds));
        return 0;
    }
    case SYS_VM_ALLOC:
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        /* Add-only, to the shared address space. The UP syscall gate
         * runs with interrupts off and allocation never sleeps. Existing
         * stack/TLS/wait pointers are not remapped or invalidated. */
        return uservm_alloc(&owner->vm, owner->pd_phys, a1, a2);
    case SYS_VM_MAP_FILE_RO: {
        char path[256];
        if (!owner || !owner->is_user || !owner->pd_phys || a1 > 0xffffffffu - (sizeof(path) - 1u))
            return -1;
        for (uint32_t i = 0; i < sizeof(path); ++i) {
            if (!user_range_ok(a1 + i, 1, 0)) return -1;
            path[i] = ((const char *)a1)[i];
            if (!path[i]) return i ? uservm_map_file_ro(&owner->vm, owner->pd_phys, path, a2, a3) : -1;
        }
        return -1;
    }
    case SYS_VM_RELEASE:
        if (!cur || !cur->is_user || !cur->pd_phys || task_has_live_threads(cur)) return -1;
        return uservm_release(&cur->vm, cur->pd_phys, a1);
    case SYS_VM_PROTECT:
        if (!cur || !cur->is_user || !cur->pd_phys || task_has_live_threads(cur)) return -1;
        return uservm_protect(&cur->vm, cur->pd_phys, a1, a2);
    case SYS_VM_RESERVE:
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        return uservm_reserve(&owner->vm, owner->pd_phys, a1, a2, a3);
    case SYS_VM_COMMIT:
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        return uservm_commit(&owner->vm, owner->pd_phys, a1, a2, a3);
    case SYS_VM_TRIM:
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        /* Rolling back an unbacked reservation cannot invalidate another
         * worker's stack or futex key. Backed pages still require quiescence. */
        return uservm_trim(&owner->vm, owner->pd_phys, a1, a2, a3,
                           cur != owner || task_has_live_threads(owner));
    case SYS_VM_RELEASE_TAIL:
        if (!owner || !owner->is_user || !owner->pd_phys || a3) return -1;
        return uservm_release_tail(&owner->vm, owner->pd_phys, a1, a2,
                                   cur != owner || task_has_live_threads(owner));
    case SYS_VM_ALIAS:
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        return uservm_alias(&owner->vm, owner->pd_phys, a1, a2, a3);
    case SYS_VM_EDIT: {
        if (!owner || !owner->is_user || !owner->pd_phys || !a2 || a1 < USERVM_BASE ||
            a1 >= USERVM_END || a2 > USERVM_END - a1 || ((a1 | a2) & (PAGE_SIZE - 1u)))
            return -1;
        uint32_t count;
        const task_t *tasks = task_table(&count);
        for (uint32_t i = 0; i < count; ++i) {
            const task_t *t = tasks + i;
            if (t == cur || (t != owner && t->thread_owner != owner) ||
                t->state == TASK_UNUSED || t->state == TASK_ZOMBIE) continue;
            if (t->pin_low < t->pin_high && t->pin_low < a1 + a2 && t->pin_high > a1)
                return -2;
        }
        return uservm_edit(&owner->vm, owner->pd_phys, a1, a2, a3);
    }
    case SYS_VM_SET_ACCESS:
        if (!cur || !cur->is_user || !cur->pd_phys || task_has_live_threads(cur)) return -1;
        return uservm_set_access(&cur->vm, cur->pd_phys, a1, a2, a3);
    case SYS_DESKTOP_SURFACE:
        if (!cur || !cur->is_user || !cur->pd_phys) return -1;
        return gw_native_call(cur->pid, a1, a2, a3);
    case SYS_VM_PROTECT_RANGE:
    case SYS_VM_DECOMMIT:
        if (!cur || !cur->is_user || !cur->pd_phys || task_has_live_threads(cur)) return -1;
        if (num == SYS_VM_PROTECT_RANGE && a3 == RUNTIME_VM_READ_ONLY) {
            for (unsigned i = 0; i < cur->img.nseg; ++i) {
                uint32_t base = cur->img.seg[i].va, span = cur->img.seg[i].pages * PAGE_SIZE;
                if (a1 >= base && a1-base < span && a2 <= span-(a1-base))
                    return paging_user_seal_image(cur->pd_phys, a1, a2);
            }
        }
        if (num == SYS_VM_PROTECT_RANGE)
            return uservm_protect_range(&cur->vm, cur->pd_phys, a1, a2, a3);
        if (a3) return -1;
        return uservm_decommit(&cur->vm, cur->pd_phys, a1, a2);
    case SYS_TLS_SET: {
        if (!owner || !owner->is_user || !owner->pd_phys || cur->tls_elf ||
            a2 > RUNTIME_TLS_MAX_BYTES)
            return -1;
        if (a2 ? (!a1 || !user_range_ok(a1, a2, 1)) : a1 != 0) return -1;
        uint32_t irq = irq_save_disable();
        cur->tls_base = a1;
        cur->tls_bytes = a2;
        gdt_set_user_tls(a1, a2, 0);
        irq_restore(irq);
        return a2 ? (int)SEL_UTLS : (int)SEL_UDATA;
    }
    case SYS_WAIT_WORD:
    case SYS_WAKE_WORD: {
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        uint32_t key = uservm_wait_word(&owner->vm, a1, task_has_live_threads(owner));
        if (!key) return -1;
        if (num == SYS_WAIT_WORD) return task_wait_word(key, a2, a3);
        return task_wake_word(key, ~0u) < 0 ? -1 : 0; /* existing ABI */
    }
    case SYS_ATOMIC_WAIT32:
    case SYS_ATOMIC_WAKE32: {
        if (!owner || !owner->is_user || !owner->pd_phys) return -1;
        /* No release/protect until all workers exit; an allocation never
         * changes existing keys. A sleeping leader cannot unmap its own
         * wait address either. */
        uint32_t key = private_word_key(owner, a1);
        if (!key) return -1;
        return num == SYS_ATOMIC_WAIT32 ? task_wait_word(key, a2, a3) : task_wake_word(key, a2);
    }
    case SYS_MONOTONIC_MS: {
        if (!owner || !owner->is_user || !owner->pd_phys || !user_range_ok(a1, sizeof(uint64_t), 1))
            return -1;
        uint64_t now = pit_monotonic_ms();
        memcpy((void *)a1, &now, sizeof(now));
        return 0;
    }
    case SYS_REALTIME_MS: {
        if (!owner || !owner->is_user || !owner->pd_phys || !user_range_ok(a1, sizeof(uint64_t), 1))
            return -1;
        uint64_t now;
        if (rtc_epoch_ms(&now) != 0) return -1;
        memcpy((void *)a1, &now, sizeof(now));
        return 0;
    }
    case SYS_WRITE: {
        uint32_t fd = a1;
        const char *buf = (const char *)a2;
        uint32_t n = a3;
        if (!user_range_ok(a2, n, 0)) return -1;   /* 只读访问用户缓冲 */
        if (cur == 0) return -1;
        return fd_write(&cur->fds, (int)fd, (const uint8_t *)buf, n);
    }
    case SYS_READ: {
        /* 步骤 8a：stdin 是阻塞读——键盘缓冲空时 fd_read 会把当前任务
         * 睡到 IRQ1（keyboard_block），其它 fd 照旧同步返回。 */
        uint32_t fd = a1;
        char *buf = (char *)a2;
        uint32_t n = a3;
        if (!user_range_ok(a2, n, 1)) return -1;   /* 内核要写，必须可写 */
        if (cur == 0) return -1;
        return fd_read(&cur->fds, (int)fd, (uint8_t *)buf, n);
    }
    case SYS_OPEN: {
        /* 文件名是用户指针：逐字节校验并拷进内核栈缓冲 */
        const char *u_name = (const char *)a1;
        int flags = (int)a2;
        char kname[FD_MAX_NAME];
        uint32_t i = 0;
        while (i < FD_MAX_NAME - 1) {
            if (!user_range_ok(a1 + i, 1, 0)) return -1;
            char c = u_name[i];
            if (c == '\0') break;
            kname[i] = c;
            i++;
        }
        if (i >= FD_MAX_NAME - 1) return -1;       /* 未遇 NUL：过长 */
        kname[i] = '\0';
        if (cur == 0) return -1;
        return fd_open(&cur->fds, kname, flags);
    }
    case SYS_CLOSE: {
        uint32_t fd = a1;
        if (cur == 0) return -1;
        return fd_close(&cur->fds, (int)fd);
    }
    case SYS_PIPE: {
        /* ebx = 用户态 int fds[2]，内核写回两个 fd 号（须可写）。
         * 与 read 同一风格：失败返回 -1。 */
        int *fds = (int *)a1;
        if (!user_range_ok(a1, 2u * sizeof(int), 1)) return -1;
        if (cur == 0) return -1;
        return fd_pipe(&cur->fds, fds);
    }
    case SYS_LOCAL_STREAM_PAIR: {
        if (!owner || cur != owner || !cur->is_user || a3 ||
            !user_range_ok(a1, 2u * sizeof(int), 1)) return -1;
        int fds[2];
        int rc = fd_local_stream_pair(&owner->fds, fds, a2);
        if (!rc) us_copy((void *)a1, fds, sizeof(fds));
        return rc;
    }
    case SYS_LOCAL_STREAM_READY:
        if (!owner || !cur->is_user || owner->closing || a2 || a3) return -1;
        return fd_local_stream_ready(&owner->fds, a1);
    case SYS_LOCAL_STREAM_TRY_READ:
    case SYS_LOCAL_STREAM_TRY_WRITE: {
        int write = num == SYS_LOCAL_STREAM_TRY_WRITE;
        if (!owner || !cur->is_user || owner->closing ||
            !user_range_ok(a2, a3, !write)) return -1;
        return fd_local_stream_try_io(&owner->fds, a1, (void *)a2, a3, write);
    }
    case SYS_LOCAL_STREAM_STATE: {
        if (!owner || !cur->is_user || owner->closing || a3 ||
            !user_range_ok(a2, sizeof(runtime_stream_state_t), 1)) return -1;
        runtime_stream_state_t state;
        if (fd_local_stream_state(&owner->fds, a1, &state.identity, &state.ready)) return -1;
        us_copy((void *)a2, &state, sizeof(state));
        return 0;
    }
    case SYS_LOCAL_STREAM_CONTROL:
        if (!owner || !cur->is_user || owner->closing ||
            (cur != owner && a2 != RUNTIME_STREAM_GET_FLAGS)) return -1;
        return fd_local_stream_control(&owner->fds, a1, a2, a3);
    case SYS_LOCAL_STREAM_SEND_RIGHTS:
    case SYS_LOCAL_STREAM_RECV_RIGHTS: {
        int recv = num == SYS_LOCAL_STREAM_RECV_RIGHTS;
        if (!owner || !cur->is_user || cur != owner || owner->closing || a3 ||
            !user_range_ok(a2, sizeof(runtime_stream_msg_t), recv)) return -1;
        runtime_stream_msg_t msg;
        us_copy(&msg, (const void *)a2, sizeof(msg));
        if (!msg.data_bytes || msg.fd_count > RUNTIME_STREAM_MAX_RIGHTS ||
            !user_range_ok(msg.data_addr, msg.data_bytes, recv)) return -1;
        if (!recv)
            return fd_local_stream_send_rights(&owner->fds, a1, (const void *)msg.data_addr,
                                               msg.data_bytes, msg.fds, msg.fd_count);
        /* Do not allow the byte copy to overwrite the output descriptor list. */
        if (msg.data_addr < a2 + sizeof(msg) && a2 < msg.data_addr + msg.data_bytes)
            return -1;
        for (uint32_t i = 0; i < RUNTIME_STREAM_MAX_RIGHTS; ++i) msg.fds[i] = 0;
        int rc = fd_local_stream_recv_rights(&owner->fds, a1, (void *)msg.data_addr,
                                           msg.data_bytes, msg.fds, &msg.fd_count);
        if (rc >= 0) us_copy((void *)a2, &msg, sizeof(msg));
        return rc;
    }
    case SYS_VM_SHARE_EXPORT: {
        if (!owner || cur != owner || !cur->is_user || owner->closing || !owner->pd_phys)
            return -1;
        uint32_t irq = irq_save_disable();
        uservm_region_t cap;
        int rc = uservm_export_share(&owner->vm, a1, a2, a3, &cap);
        if (!rc) {
            rc = fd_install_vm_share(&owner->fds, &cap);
            if (rc < 0) uservm_share_drop(&cap);
        }
        irq_restore(irq);
        return rc;
    }
    case SYS_VM_SHARE_MAP: {
        if (!owner || cur != owner || !cur->is_user || owner->closing ||
            !owner->pd_phys || a3) return -1;
        uint32_t irq = irq_save_disable();
        uservm_region_t cap;
        int rc = fd_copy_vm_share(&owner->fds, a1, &cap);
        if (!rc) {
            rc = uservm_map_share(&owner->vm, owner->pd_phys, &cap, a2);
            uservm_share_drop(&cap);
        }
        irq_restore(irq);
        return rc;
    }
    case SYS_VM_SHARE_INFO: {
        if (!owner || !cur->is_user || owner->closing || a3 ||
            !user_range_ok(a2, sizeof(runtime_vm_share_info_t), 1)) return -1;
        uservm_region_t cap;
        if (fd_copy_vm_share(&owner->fds, a1, &cap)) return -1;
        runtime_vm_share_info_t info = {cap.pages * PAGE_SIZE, cap.flags};
        uservm_share_drop(&cap);
        us_copy((void *)a2, &info, sizeof(info));
        return 0;
    }
    case SYS_LSEEK: {
        uint32_t fd = a1;
        int32_t offset = (int32_t)a2;
        int whence = (int)a3;
        if (cur == 0) return -1;
        return fd_lseek(&cur->fds, (int)fd, offset, whence);
    }
    case SYS_SOCKCALL: {
        /* Linux i386 socketcall(102) style: ebx=subcmd, ecx=user u32 args[5].
         * The args array itself is copied in here; pointers INSIDE it
         * are validated by net.c at point of use (net_sockcall). */
        const uint32_t *ua = (const uint32_t *)a2;
        uint32_t ka[5];
        if (!user_range_ok(a2, sizeof(ka), 0)) return -1;
        for (int i = 0; i < 5; i++) ka[i] = ua[i];
        return net_sockcall(a1, ka);
    }
    case SYS_FORK: {
        /* 复制当前用户进程：父返回子 pid，子返回 0；非用户进程或失败返回 -1。
         * fesp 携带父进程的用户寄存器帧，使子进程从 fork 调用点之后原样继续。 */
        if (cur == 0 || cur->is_user == 0) return -1;
        int rc_fork = task_fork((void *)g_syscall_frame);
        return rc_fork;
    }
    case SYS_WAITPID: {
        /* 等待指定 pid 退出并取退出码（阻塞睡眠，非忙等）。
         * ebx=pid，ecx=status 用户指针（可为 0），edx=options：
         *   0      阻塞直到退出（或被其它 waiter 收走）
         *   WNOHANG 子进程还在跑则立即返回 0（不收割），已退出则回收并返回 pid */
        int pid = (int)a1;
        int *status = (int *)a2;
        int options = (int)a3;
        uint32_t parent_pid;
        uint64_t started_ms, cpu_ms;
        if (!owner || pid <= 0 || (options & ~WNOHANG) ||
            (uint32_t)pid == owner->pid ||
            task_process_info(owner, (uint32_t)pid, &parent_pid,
                              &started_ms, &cpu_ms) != pid ||
            parent_pid != owner->pid) return -1;
        if (status != 0 && !user_range_ok(a2, sizeof(int), 1)) return -1;
        int code = task_wait_pid_opt(pid, options);
        if (code == -1) return -1;              /* pid 不存在/已被收走 */
        if (code == -2) return 0;               /* WNOHANG：仍在运行，未收割 */
        if (status != 0) *status = code;        /* 退出码写回用户空间 */
        return pid;                             /* waitpid 成功返回被等进程的 pid */
    }
    case SYS_GETPID:
        /* libc getpid()：返回当前进程的 pid（用户态后台任务打印 [n] pid 用）。 */
        return owner ? (int)owner->pid : 0;
    case SYS_READDIR: {
        /* ebx=路径（用户指针，逐字节校验拷进核内缓冲，同 SYS_OPEN），
         * ecx=用户 user_dirent_t[]（与内核 fs_dir_entry_t 同布局），
         * edx=容量。一次性填完：成功返回条目数（0=空目录），失败 -1。
         *
         * 输出缓冲**校验后直写**（fs_read_dir_path 直接写用户内存），与
         * SYS_READ 让 fd_read 直写用户缓冲同一风格——内核侧不留 static
         * 暂存，多任务并发各自写各自的页，没有共享状态可踩。
         * 乘法前先查 edx 上界：count*sizeof 回绕会把校验长度变成 0，
         * 之后的大段写入全部落在未校验内存上（本项目经典事故形态）。 */
        uint32_t max = a3;
        if (max == 0 || max > MAX_READDIR_ENTRIES) return -1;
        if (!user_range_ok(a2, max * (uint32_t)sizeof(fs_dir_entry_t), 1))
            return -1;
        char kpath[256];
        uint32_t i = 0;
        while (i < sizeof(kpath) - 1) {
            if (!user_range_ok(a1 + i, 1, 0)) return -1;
            char c = ((const char *)a1)[i];
            if (c == '\0') break;
            kpath[i] = c;
            i++;
        }
        if (i >= sizeof(kpath) - 1) return -1;       /* 未遇 NUL：过长 */
        kpath[i] = '\0';
        fs_operation_lock();
        int count = fs_read_dir_path(kpath, (fs_dir_entry_t *)a2, (int)max);
        fs_operation_unlock();
        return count;
    }
    case SYS_STAT: {
        /* ebx=路径（逐字节拷核内），ecx=用户 user_stat_t*（8 字节：
         * +0 uint32 size, +4 uint8 is_dir，其余为对齐填充）。
         * 存在写回属性返回 0；不存在/未挂载 -1。 */
        char kpath[256];
        uint32_t i = 0;
        while (i < sizeof(kpath) - 1) {
            if (!user_range_ok(a1 + i, 1, 0)) return -1;
            char c = ((const char *)a1)[i];
            if (c == '\0') break;
            kpath[i] = c;
            i++;
        }
        if (i >= sizeof(kpath) - 1) return -1;
        kpath[i] = '\0';
        if (!user_range_ok(a2, 8, 1)) return -1;
        uint32_t size = 0;
        uint8_t is_dir = 0;
        fs_operation_lock();
        int status = fs_stat(kpath, &size, &is_dir);
        fs_operation_unlock();
        if (status != 0) return -1;
        uint8_t *out = (uint8_t *)a2;
        out[0] = (uint8_t)(size & 0xFF);
        out[1] = (uint8_t)((size >> 8) & 0xFF);
        out[2] = (uint8_t)((size >> 16) & 0xFF);
        out[3] = (uint8_t)((size >> 24) & 0xFF);
        out[4] = is_dir;
        return 0;
    }
    case SYS_EXIT:
        if (cur && cur->thread_owner) {
            process_exit((int)(a1 & 255u));
            return -1;
        }
        if (cur != 0 && cur->is_user) {
            /* 用户进程退出（步骤 6c）：拆地址空间、关 fd、记退出码并让出 CPU。
             * 它不会返回——本任务的 ring3 上下文就此作废。 */
            process_exit((int)a1);
        }
        /* utest 的内建用户程序：同步演示路径（task 0 上跑，没有独立地址空间），
         * 靠 g_user_exited 让 syscall_entry 直接回到 enter_usermode() 的调用者 */
        g_user_exited = 1;
        return (int)a1;
    default:
        return -1;
    }
}

uint32_t syscall_count(void) { return g_syscalls; }

void syscall_init(void) {
    /* 0xEE = 32-bit 中断门，DPL=3：允许 ring3 执行 int 0x80。
     * 用 0x8E（DPL=0）的话用户态 int 0x80 会直接 #GP。 */
    idt_set_gate(SYSCALL_VECTOR, (uint32_t)syscall_entry, 0x08, 0xEE);
}

/* ---------- 内建用户程序 ---------- */
/*
 * 32-bit 平面机器码（无重定位，装载到 USER_CODE_VA）：
 *
 *   mov eax, SYS_WRITE ; mov ebx, 1 ; mov ecx, msg1 ; mov edx, len1 ; int 0x80
 *   mov eax, SYS_WRITE ; mov ebx, 1 ; mov ecx, msg2 ; mov edx, len2 ; int 0x80
 *   mov eax, SYS_EXIT  ; mov ebx, 0 ; int 0x80
 *   msg1 / msg2（紧跟在代码后，地址在装载时回填）
 *
 * 两条 write 各往返一次 ring3->ring0->ring3，足以证明返回路径正确。
 * imm32 的偏移：ecx@11, edx@16（第一条）；ecx@33, edx@38（第二条）。
 */
static const uint8_t user_prog[] = {
    0xB8, 0x01, 0x00, 0x00, 0x00,       /* 00 mov eax,1        */
    0xBB, 0x01, 0x00, 0x00, 0x00,       /* 05 mov ebx,1        */
    0xB9, 0x00, 0x00, 0x00, 0x00,       /* 10 mov ecx,imm32    */
    0xBA, 0x00, 0x00, 0x00, 0x00,       /* 15 mov edx,imm32    */
    0xCD, 0x80,                         /* 20 int 0x80         */
    0xB8, 0x01, 0x00, 0x00, 0x00,       /* 22 mov eax,1        */
    0xBB, 0x01, 0x00, 0x00, 0x00,       /* 27 mov ebx,1        */
    0xB9, 0x00, 0x00, 0x00, 0x00,       /* 32 mov ecx,imm32    */
    0xBA, 0x00, 0x00, 0x00, 0x00,       /* 37 mov edx,imm32    */
    0xCD, 0x80,                         /* 42 int 0x80         */
    0xB8, 0x02, 0x00, 0x00, 0x00,       /* 44 mov eax,2        */
    0xBB, 0x00, 0x00, 0x00, 0x00,       /* 49 mov ebx,0        */
    0xCD, 0x80,                         /* 54 int 0x80         */
};
#define USER_PROG_SIZE   sizeof(user_prog)      /* 56 */

static const char user_msg1[] = "[ring3] hello from user mode (int 0x80 write)\n";
static const char user_msg2[] = "[ring3] second syscall returned to ring3 OK\n";

int usermode_run_demo(void) {
    /* 1) 用户页：代码页 + 栈页，都是 identity 物理页，权限加 PTE_US */
    uint32_t stack_page = USER_STACK_TOP - 0x1000u;
    if (paging_map(USER_CODE_VA, USER_CODE_VA, PAGING_USR_FLAGS) != 0) return -1;
    if (paging_map(stack_page, stack_page, PAGING_USR_FLAGS) != 0) return -1;

    /* 2) 装入程序 + 回填字符串地址 */
    uint8_t *code = (uint8_t *)USER_CODE_VA;
    us_copy(code, user_prog, USER_PROG_SIZE);

    char *m1 = (char *)(USER_CODE_VA + USER_PROG_SIZE);
    uint32_t l1 = us_len(user_msg1);
    us_copy(m1, user_msg1, l1 + 1);

    char *m2 = m1 + l1 + 1;
    uint32_t l2 = us_len(user_msg2);
    us_copy(m2, user_msg2, l2 + 1);

    *(uint32_t *)(code + 11) = (uint32_t)m1;
    *(uint32_t *)(code + 16) = l1;
    *(uint32_t *)(code + 33) = (uint32_t)m2;
    *(uint32_t *)(code + 38) = l2;

    /* 3) 用户态执行期间若崩，panic 屏能显示这条上下文 */
    panic_set_context("ring3 user program");

    /* 4) 切入 ring3。用户程序 SYS_EXIT 前不返回。 */
    int rc = enter_usermode(USER_CODE_VA, USER_STACK_TOP);

    panic_set_context("shell");
    return rc;
}

/* 供 shell/自检调用：确认安全边界确实拒绝非用户页（只读语义） */
int syscall_user_range_ok(uint32_t va, uint32_t len) {
    return user_range_ok(va, len, 0);
}

/* 自检用可写语义：拒绝"已映射用户页但只读"的情况 */
int syscall_user_range_rw(uint32_t va, uint32_t len) {
    return user_range_ok(va, len, 1);
}
