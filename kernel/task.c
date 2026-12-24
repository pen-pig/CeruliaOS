/*
 * task.c - 任务与抢占式调度器（步骤 6a）
 */
#include "task.h"
#include "mem.h"       /* memcpy：内核唯一实现 */
#include "gdt.h"
#include "isr.h"        /* g_pit_ticks */
#include "panic.h"
#include "fd.h"         /* task_reap_zombies / process_exit 里 fd_close */
#include "paging.h"     /* PAGING_PD_ADDR / paging_switch_cr3（6c 地址空间切换） */
#include "pmm.h"        /* 进程退出时按账回收物理页 */
#include "syscall.h"    /* USER_STACK_TOP / USER_STACK_PAGES：task_fork 复制用户栈用 */
#include "stackchk.h"   /* 任务内核栈守卫（水位 + canary + guard） */
#include "dmesg.h"      /* 栈守卫巡检告警 */
#include "irqflags.h"
#include "fpu.h"

/* ---------- 内核栈池 ----------
 * 每任务 16KB，.bss.kstack 由链接器放进内核 .bss 工作区。
 * 为什么不放 .bss.hi：那里已用 ~1.97MB（上限 2MB），8 个 16KB 会顶穿。
 * 栈向低地址生长，kstack_top = kstack + TASK_KSIZE。
 *
 * **每个 slot 前面（低地址侧）多留 KS_GUARD 字节**：栈向下生长，越界最先
 * 踩到的就是这里。越界写穿的后果是改掉相邻任务的栈或别的静态数据 —— 曾经
 * cmd_ls 的 entries[64] 就是这么把 fs.c 的 ro_cwd 写坏的，症状是提示符变成
 * `[A.TXT]`，看着像文件系统坏了。守卫见 kernel/stackchk.c。
 * 每个槽位多占 KS_GUARD 字节。 */
static uint8_t g_kstack_area[MAX_TASKS][KS_GUARD + TASK_KSIZE]
    __attribute__((section(".bss.kstack"), aligned(16)));

/* slot 的可用栈底 = 该 slot 区域起点 + guard 长度 */
static uint32_t ks_base(uint32_t slot) {
    return (uint32_t)(unsigned long)&g_kstack_area[slot][KS_GUARD];
}

/* ---- 栈守卫巡检（IRQ0）----
 * 只在 shell 里手动敲 stackchk 的话，"跑着跑着写穿了"没人知道——等到发现
 * 时现场早没了。所以 IRQ0 每 STACKCHK_TICK_MS 巡检一次全部已装载的槽位。
 * 开销：每槽几十字节比较，相对 1ms 一次的 IRQ0 可忽略。
 *
 * 这里**只报告、不停机**：中断上下文里 panic 会把一次"某个任务的栈快满了"
 * 变成整机不可用，还掩盖第一现场。处置交给 shell 的 stackchk（它能给出
 * 槽位、峰值、是哪一层坏了）。每槽只报一次，避免刷屏。 */
#define STACKCHK_TICK_MS 1000u
static uint32_t g_stackchk_tick;
static int      g_stackchk_reported[MAX_TASKS];

/* g_tasks 迁 .bss.hi（步骤 8a）：低 .bss 在 0x90000 栈区断言前只剩
 * ~160B，等待队列新字段（wait_next/wake_tick/wait_q）加上必然顶爆
 * ASSERT。高段（1-2MB）identity 映射且所有进程 PD 共享，IRQ/系统调用
 * 上下文访问无碍（同 net.c 的 socket 表/ARP 缓存的取舍）。 */
static task_t   g_tasks[MAX_TASKS] __attribute__((section(".bss.hi")));
static uint32_t g_current;              /* 当前任务在表中的下标 */
static uint32_t g_next_pid = 1;
static uint32_t g_sched_count;
static uint32_t g_lock_depth;           /* 临界区嵌套计数 */
static int      g_ready;                /* task_init 是否已完成 */

/* ZOMBIE 收割等待队列（步骤 8a）：task_wait_pid 睡在这上面，
 * 子进程 process_exit 时唤醒——取代旧的"轮询 + task_yield"忙等。
 * {-1}：head 哨兵必须是 -1（0 是合法任务下标，静态零初始化会把
 * shell 误挂进空队列）。所有静态等待队列同理。 */
static wait_queue_t g_wq_reap = {-1};
#define WORD_WAIT_TIMED 1u
#define WORD_WAIT_SIGNALED 2u

extern void switch_to(uint32_t *old_esp, uint32_t new_esp);

/* ---------- 栈初始化 ---------- */
/*
 * 新任务的栈必须摆成**完整的 IRQ0 中断帧**，因为抢占切换发生在中断上下文里。
 *
 * switch_to 恢复序列（步骤 8a 起）：pop edi; pop esi; pop ebx; pop ebp;
 * popfd; ret。ret 落到 task_irq_trampoline，它执行 popa; sti; iret（等价于
 * irq0 桩的后半段）——iret 弹出 EIP/CS/EFLAGS 进入 fn，EFLAGS 预置 0x202
 * 使 IF=1。popfd 槽预置 0x0002（IF=0）：首次出场由 trampoline 的 sti
 * 再开中断，与切换点 IF=0 的约定一致（见 task_switch.asm 的注释）。
 *
 *   esp+ 0  edi          <- switch_to 的 pop edi
 *   esp+ 4  esi
 *   esp+ 8  ebx
 *   esp+12  ebp
 *   esp+16  EFLAGS=0x0002 <- switch_to 的 popfd（IF=0）
 *   esp+20  trampoline   <- switch_to 的 ret 目标
 *   esp+24  eax          <- popa 区（低地址是 eax：pusha 先压 eax）
 *   esp+28  ecx
 *   esp+32  edx
 *   esp+36  ebx
 *   esp+40  esp (dummy)
 *   esp+44  ebp
 *   esp+48  esi
 *   esp+52  edi
 *   esp+56  EIP = fn     <- iret 弹出（ring0 中断：无 ESP/SS）
 *   esp+60  CS  = 0x08
 *   esp+64  EFLAGS=0x202 (IF=1)
 *   esp+68  task_exit    <- fn 的返回地址
 *   esp+72  arg          <- fn 的参数
 *
 * 若改动 irq0 桩（boot/kernel_entry.asm）或 task_switch.asm 的 trampoline/
 * popfd 序列，本布局必须同步修改——三者是绑定的。
 */
extern void task_irq_trampoline(void);
extern void task_fork_trampoline(void);

static void stack_init(task_t *t, void (*fn)(void *), void *arg) {
    uint32_t *sp = (uint32_t *)t->kstack_top;
    *--sp = (uint32_t)arg;              /* +72 */
    *--sp = (uint32_t)task_exit;        /* +68 */
    *--sp = 0x202u;                     /* +64 EFLAGS: IF=1 */
    *--sp = 0x08u;                      /* +60 CS = 内核代码段 */
    *--sp = (uint32_t)fn;               /* +56 EIP */
    *--sp = 0u;                         /* +52 edi (popa) */
    *--sp = 0u;                         /* +48 esi */
    *--sp = 0u;                         /* +44 ebp */
    *--sp = 0u;                         /* +40 esp (dummy) */
    *--sp = 0u;                         /* +36 ebx */
    *--sp = 0u;                         /* +32 edx */
    *--sp = 0u;                         /* +28 ecx */
    *--sp = 0u;                         /* +24 eax */
    *--sp = (uint32_t)task_irq_trampoline;  /* +20 switch_to ret 目标 */
    *--sp = 0x0002u;                    /* +16 EFLAGS for popfd（IF=0，bit1 恒 1） */
    *--sp = 0u;                         /* +12 ebp */
    *--sp = 0u;                         /* +8  ebx */
    *--sp = 0u;                         /* +4  esi */
    *--sp = 0u;                         /* +0  edi */
    t->esp = (uint32_t)sp;
}

/* ---------- 生命周期 ---------- */

void task_init(void) {
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        g_tasks[i].pid = 0;
        g_tasks[i].state = TASK_UNUSED;
        g_tasks[i].esp = 0;
        g_tasks[i].kstack = 0;
        g_tasks[i].kstack_top = 0;
        g_tasks[i].ticks = 0;
        g_tasks[i].switches = 0;
        g_tasks[i].name[0] = '\0';
        g_tasks[i].cr3 = 0;
        g_tasks[i].is_user = 0;
        g_tasks[i].web = 0;
        g_tasks[i].fpu_saved = 0;
        g_tasks[i].tls_base = g_tasks[i].tls_bytes = 0;
        g_tasks[i].tls_elf = 0;
        g_tasks[i].thread_owner = 0;
        g_tasks[i].thread_stack = g_tasks[i].word_wait_slot = 0;
        g_tasks[i].word_wait_flags = 0;
        g_tasks[i].pin_low = g_tasks[i].pin_high = 0;
        g_tasks[i].file_reads = g_tasks[i].closing = 0;
        g_tasks[i].exit_code = 0;
        g_tasks[i].user_stack_phys = 0;
        g_tasks[i].user_stack_pages = 0;
        g_tasks[i].pd_phys = 0;
        g_tasks[i].img.nseg = 0;
        g_tasks[i].img.entry = 0;
        g_tasks[i].img.brk = 0;
        g_tasks[i].wait_next = -1;
        g_tasks[i].wake_tick = 0;
        g_tasks[i].wait_q = 0;
    }

    /* 0 号任务 = 当前执行流（kernel_main → shell）。它用的还是启动栈，
     * 没有独立内核栈——切换时只需保存 esp，不需要 TSS.esp0（它永不在
     * ring3 被抢占，因此不存在"陷入栈"一说）。 */
    task_t *t = &g_tasks[0];
    t->pid = 0;
    t->state = TASK_RUNNING;
    t->ticks = TASK_TIMESLICE;
    t->switches = 1;
    t->kstack = 0;
    /* task 0 一直在启动栈（0x90000）上跑，没有本任务专属内核栈；但切回它时
     * 必须把 TSS.esp0 还原成公共陷入栈，否则会沿用上一个任务的栈顶——
     * 两个任务共用一个陷入栈会互相覆写现场。 */
    t->kstack_top = SYSCALL_TRAP_STACK_TOP;
    const char *n = "idle/shell";
    for (int i = 0; n[i]; i++) t->name[i] = n[i];
    fd_table_init(&t->fds);

    g_current = 0;
    g_sched_count = 0;
    g_lock_depth = 0;
    g_ready = 1;
}

int task_create(const char *name, void (*fn)(void *), void *arg) {
    if (!g_ready || fn == 0) return -1;

    /* 找空位 */
    int slot = -1;
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_UNUSED) { slot = (int)i; break; }
    }
    if (slot < 0) return -1;

    task_t *t = &g_tasks[slot];
    t->kstack     = ks_base(slot);
    t->kstack_top = t->kstack + TASK_KSIZE;
    stackchk_arm(t->kstack, TASK_KSIZE);   /* 守卫：见 stackchk.h */
    g_stackchk_reported[slot] = 0;   /* 槽位复用：告警状态归零 */
    t->pid        = g_next_pid++;
    t->state      = TASK_READY;
    t->ticks      = TASK_TIMESLICE;
    t->switches   = 0;
    t->cr3        = 0;              /* 内核线程：用内核页目录 */
    t->is_user    = 0;
    t->web        = 0;
    t->fpu_saved  = 0;
    memset(&t->vm, 0, sizeof(t->vm));
    t->tls_base = t->tls_bytes = 0;
    t->tls_elf = 0;
    t->thread_owner = 0;
    t->thread_stack = t->word_wait_slot = 0;
    t->word_wait_flags = 0;
    t->pin_low = t->pin_high = 0;
    t->file_reads = t->closing = 0;
    t->claimed_directory = 0;
    t->exit_code  = 0;
    t->user_stack_phys = 0;
    t->user_stack_pages = 0;
    t->pd_phys    = 0;
    t->img.nseg   = 0;
    t->wait_next  = -1;             /* 槽位复用：等待字段必须清——上个任务
                                       的残留链指针会挂出幽灵队列 */
    t->wake_tick  = 0;
    t->wait_q     = 0;
    if (name) {
        int i = 0;
        for (; name[i] && i < 15; i++) t->name[i] = name[i];
        t->name[i] = '\0';
    } else {
        t->name[0] = '\0';
    }
    fd_table_init(&t->fds);
    stack_init(t, fn, arg);
    return (int)t->pid;
}

void task_exit(void) {
    if (!g_ready) return;
    g_tasks[g_current].state = TASK_ZOMBIE;
    /* 让出 CPU：ZOMBIE 不会被再选中，调度器自然切走 */
    task_yield();
    /* 不该走到这里（没有别的可运行任务时 schedule 直接返回）。
     * 停车必须 sti 而不是 cli：僵尸占着 CPU 只是暂态，等待者可能睡在
     * 定时唤醒上——关中断会让 PIT 停摆，全系统的超时一起冻死。 */
    for (;;) asm volatile("sti; hlt");
}

/* ---------- 用户进程（步骤 6c） ---------- */

task_t *task_find(int pid) {
    if (!g_ready || pid <= 0) return 0;
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state != TASK_UNUSED && g_tasks[i].pid == (uint32_t)pid)
            return &g_tasks[i];
    }
    return 0;
}

int task_create_process(const char *name, uint32_t entry, uint32_t user_esp,
                        uint32_t pd_phys, uint32_t tls_tp) {
    if (!g_ready || pd_phys == 0) return -1;

    int slot = -1;
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_UNUSED) { slot = (int)i; break; }
    }
    if (slot < 0) return -1;

    task_t *t = &g_tasks[slot];
    t->kstack     = ks_base(slot);
    t->kstack_top = t->kstack + TASK_KSIZE;
    stackchk_arm(t->kstack, TASK_KSIZE);   /* 守卫：见 stackchk.h */
    g_stackchk_reported[slot] = 0;   /* 槽位复用：告警状态归零 */
    t->pid        = g_next_pid++;
    t->state      = TASK_READY;
    t->ticks      = TASK_TIMESLICE;
    t->switches   = 0;
    t->cr3        = pd_phys;
    t->is_user    = 1;
    task_t *creator = &g_tasks[g_current];
    if (creator->thread_owner) creator = creator->thread_owner;
    t->parent_pid = creator->is_user ? creator->pid : 0;
    t->started_ms = pit_monotonic_ms();
    t->cpu_ms = 0;
    t->web        = 0;
    t->fpu_saved  = 0;
    memset(&t->vm, 0, sizeof(t->vm));
    t->tls_base = tls_tp;
    t->tls_bytes = 0;
    t->tls_elf = tls_tp != 0;
    t->thread_owner = 0;
    t->thread_stack = t->word_wait_slot = 0;
    t->word_wait_flags = 0;
    t->pin_low = t->pin_high = 0;
    t->file_reads = t->closing = 0;
    t->claimed_directory = 0;
    t->exit_code  = 0;
    t->user_stack_phys = 0;
    t->user_stack_pages = 0;
    t->pd_phys    = pd_phys;
    t->img.nseg   = 0;
    t->img.tls = (elf_tls_t){0};
    t->wait_next  = -1;             /* 槽位复用：同 task_create */
    t->wake_tick  = 0;
    t->wait_q     = 0;
    if (name) {
        int i = 0;
        for (; name[i] && i < 15; i++) t->name[i] = name[i];
        t->name[i] = '\0';
    } else {
        t->name[0] = '\0';
    }
    fd_table_init(&t->fds);

    /*
     * 用户进程的首次出场与内核线程不同：iret 帧是 **ring3 帧**。
     *
     *   esp+ 0  edi          <- switch_to 的 pop edi
     *   esp+ 4  esi
     *   esp+ 8  ebx
     *   esp+12  ebp
     *   esp+16  EFLAGS (IF=0), esp+20 trampoline
     *   esp+24  GS/FS/ES/DS (pop; GS points at TLS for ELF programs)
     *   esp+40  popa 区（8 个哑元）
     *   esp+72  EIP, CS, EFLAGS (IF=1), ESP, SS <- iret
     *
     * 落到 ring3 后，用户程序从 entry 开始，栈顶就是 argc/argv（由 exec
     * 预先摆在其用户栈页上）。CR3 由 schedule() 在 switch_to 之前切好，
     * 所以 iret 取指时用的已经是进程自己的页目录。
     */
    uint32_t *sp = (uint32_t *)t->kstack_top;
    *--sp = 0x23u;                  /* SS */
    *--sp = user_esp;               /* ESP */
    *--sp = 0x202u;                 /* EFLAGS: IF=1 */
    *--sp = 0x1Bu;                  /* CS = 用户代码段 | RPL3 */
    *--sp = entry;                  /* EIP */
    for (int i = 0; i < 8; i++) *--sp = 0u;      /* popa 区 */
    *--sp = SEL_UDATA;
    *--sp = SEL_UDATA;
    *--sp = SEL_UDATA;
    *--sp = tls_tp ? SEL_UTLS : SEL_UDATA;
    *--sp = (uint32_t)task_fork_trampoline;
    *--sp = 0x0002u;                /* EFLAGS for popfd（IF=0，bit1 恒 1） */
    *--sp = 0u;                     /* ebp */
    *--sp = 0u;                     /* ebx */
    *--sp = 0u;                     /* esi */
    *--sp = 0u;                     /* edi */
    t->esp = (uint32_t)sp;
    return (int)t->pid;
}

int task_has_live_threads(const task_t *owner) {
    for (uint32_t i = 0; i < MAX_TASKS; ++i) {
        const task_t *t = &g_tasks[i];
        if (t->thread_owner == owner && t->state != TASK_UNUSED && t->state != TASK_ZOMBIE)
            return 1;
    }
    return 0;
}

int task_create_thread(uint32_t entry, uint32_t stack_base, uint32_t arg) {
    task_t *owner = task_current();
    if (owner && owner->thread_owner) owner = owner->thread_owner;
    if (!owner || !owner->is_user || !owner->pd_phys || owner->web || owner->closing)
        return -1;
    uint32_t irq = irq_save_disable();
    uint32_t top = uservm_thread_stack_top(&owner->vm, stack_base);
    uint32_t flags;
    int tid = -1;
    if (!top || !entry || paging_query(entry, 0, &flags) != 0 || !(flags & PTE_US))
        goto out;
    for (uint32_t i = 0; i < MAX_TASKS; ++i)
        if (g_tasks[i].thread_owner == owner && g_tasks[i].thread_stack == stack_base)
            goto out;  /* a stack belongs to one joinable worker at a time */

    uint32_t tls_tp;
    if (elf_tls_stack_layout(&owner->img.tls, stack_base + RUNTIME_THREAD_MIN_STACK,
                             &top, &tls_tp) != 0) goto out;

    /* i386 cdecl: ESP+4 aligned to 16, argument immediately above return PC.
     * The worker's user-mode entry is responsible for THREAD_EXIT. */
    uint32_t sp = top - 20u;
    tid = task_create_process("worker", entry, sp, owner->pd_phys, tls_tp);
    if (tid > 0) {
        task_t *t = task_find(tid);
        t->thread_owner = owner;
        t->thread_stack = stack_base;
        t->pd_phys = 0;  /* only the owner frees the address space */
        elf_tls_populate(&owner->img.tls, tls_tp, tls_tp);
        ((uint32_t *)sp)[0] = 0;
        ((uint32_t *)sp)[1] = arg;
    }
out:
    irq_restore(irq);
    return tid;
}

static void task_clear_user_slot(task_t *t) {
    t->state = TASK_UNUSED;
    t->pid = 0;
    t->is_user = 0;
    t->cr3 = 0;
    t->thread_owner = 0;
    t->thread_stack = 0;
    t->word_wait_slot = 0;
    t->word_wait_flags = 0;
    t->pin_low = t->pin_high = 0;
    t->file_reads = t->closing = 0;
    t->claimed_directory = 0;
    t->name[0] = '\0';
}

int task_join_thread(int tid, uint32_t *status, int nonblock) {
    task_t *me = task_current();
    if (!me || !me->is_user || tid <= 0 || (uint32_t)tid == me->pid) return -1;
    task_t *owner = me->thread_owner ? me->thread_owner : me;
    for (;;) {
        uint32_t irq = irq_save_disable();
        task_t *t = task_find(tid);
        if (!t || t->thread_owner != owner) { irq_restore(irq); return -1; }
        if (t->state == TASK_ZOMBIE) {
            if (status) *status = (uint32_t)t->exit_code;
            task_clear_user_slot(t);
            irq_restore(irq);
            return tid;
        }
        if (nonblock) { irq_restore(irq); return 0; }
        task_sleep(&g_wq_reap, 0);
        irq_restore(irq);
    }
}

static void task_drop_workers(task_t *owner);

static void publish_exit(task_t *me, int code) __attribute__((noreturn));
static void publish_exit(task_t *me, int code) {
    asm volatile("cli" ::: "memory");
    me->exit_code = code;
    me->state = TASK_ZOMBIE;
    task_wake_all(&g_wq_reap);
    if (me->wait_q != 0) task_wake_all(me->wait_q);
    schedule();
    for (;;) asm volatile("sti; hlt");
}

static void process_finish(int code, int commit_files) {
    if (!g_ready) return;
    task_t *me = &g_tasks[g_current];
    if (!me->is_user) {
        /* 内核线程误用进程退出路径：退化成普通退出 */
        task_exit();
        return;
    }
    /* Worker exit (including a ring-3 fault) is collected by THREAD_JOIN.
     * It must not unmap any of the owner process's memory or close its fds. */
    if (me->thread_owner) publish_exit(me, code);
    /* Stop every worker before removing mappings they might still use. */
    task_drop_workers(me);

    /* 1) 先回内核地址空间——下面要释放的正是当前页目录所在的页 */
    paging_switch_cr3(PAGING_PD_ADDR);
    me->cr3 = 0;
    uservm_destroy(&me->vm, me->pd_phys);

    /* 2) 按账回收（谁分配谁记账，回查页表在这个时刻已经没有意义） */
    paging_user_destroy(me->pd_phys);
    me->pd_phys = 0;
    elf_release(&me->img);
    if (me->user_stack_pages) pmm_free_pages(me->user_stack_phys, me->user_stack_pages);
    me->user_stack_phys = 0;
    me->user_stack_pages = 0;

    /* 3) 正常退出提交缓冲；异常退出不能提交可能只写了一半的文件。 */
    for (uint32_t f = 3; f < MAX_OPEN_FDS; f++) {
        if (me->fds.fds[f].type == FD_TYPE_FREE) continue;
        if (!commit_files) fd_discard(&me->fds, (int)f);
        else if (fd_close(&me->fds, (int)f) != 0 && code == 0) code = 1;
    }

    /* 4) 关句柄可能睡眠。直到清理完成才发布退出状态，防止 waitpid
     * 抢先回收还在使用的槽位/内核栈。发布与切换期间不能被抢占。 */
    publish_exit(me, code);
}

void process_exit(int code) { process_finish(code, 1); }
void process_fault_exit(int code) { process_finish(code, 0); }

int task_wait_pid_opt(int pid, int options) {
    if (!g_ready || pid <= 0) return -1;

    for (;;) {
        uint32_t flags = irq_save_disable();
        task_t *t = task_find(pid);
        if (t == 0 || t->thread_owner) { irq_restore(flags); return -1; }
        if (t->state == TASK_ZOMBIE) {
            int code = t->exit_code;
            task_clear_user_slot(t);
            irq_restore(flags);
            return code;
        }
        /* 非阻塞变体：子进程还在跑，调用方自己决定何时再来收（后台任务收割）。 */
        if (options & WNOHANG) { irq_restore(flags); return -2; }
        /* 保持 IF=0 直到 task_sleep 入队，不能错过刚发生的退出唤醒。 */
        task_sleep(&g_wq_reap, 0);
        asm volatile("cli" ::: "memory");
        irq_restore(flags);
    }
}

int task_wait_pid(int pid) {
    return task_wait_pid_opt(pid, 0);
}

/* ---------- fork（步骤 9：用户态生态第二步） ----------
 *
 * 复制父进程（当前正在执行 fork 系统调用的用户进程）的用户地址空间与 fd 表，
 * 建立一个可运行的子任务。设计要点：
 *
 * 1) 子进程的"出场帧"完全照搬父进程此刻的系统调用现场（syscall_entry 在
 *    syscall_handler 入口压下的那一帧）。frame 是 syscall_handler 入口的 esp，
 *    其下方布局由 kernel_entry.asm 固定：
 *       idx  内容
 *        5   edi (pusha)        6  esi       7  ebp
 *        9   ebx (pusha)       10  edx      11  ecx      12  eax (pusha)
 *       17   SS (iret 帧)      18  ESP      19  EFLAGS   20  CS   21  EIP
 *    子进程栈上摆成与 task_create_process 同构的 ring3 帧，只是寄存器换成父进程
 *    的真实值、且 eax 槽置 0（子进程 fork 返回值）。子进程被调度后沿
 *    switch_to → trampoline → popa → iret 回到 ring3，EIP/CS/EFLAGS/ESP 与父
 *    进程从同一 int 0x80 返回时完全一致——于是父子"同时"从 fork 调用点之后继续，
 *    子进程 eax=0，父进程 eax=子 pid（由 syscall_handler 的返回值给出）。
 *
 * 2) ELF 和栈通过物理直映别名深拷贝，在新建的页目录中按需映射。
 *    子进程的内核 PDE 从原始内核目录复制，绝不继承父进程私有页表。
 *
 * 3) 全程 task_lock()：关中断 + 禁调度，建子进程期间不被抢占（共享 g_tasks 与
 *    页表）。fd 复制的 pipe 引用计数递增也依赖这个 cli 窗口。
 */
int task_fork(void *syscall_frame) {
    if (!g_ready || syscall_frame == 0) return -1;
    task_t *parent = &g_tasks[g_current];
    if (!parent->is_user || parent->cr3 == 0 || parent->thread_owner ||
        task_has_live_threads(parent)) return -1;

    uint32_t *fr = (uint32_t *)syscall_frame;

    task_lock();   /* cli + 禁调度，覆盖槽位分配 / 页表 / fd 复制 */

    /* 找一个空闲任务槽（先于资源分配，避免占了内存却没地方挂） */
    int slot = -1;
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_UNUSED) { slot = (int)i; break; }
    }
    if (slot < 0) { task_unlock(); return -1; }

    /* 1) 子进程页目录 + 用户区页表 */
    uint32_t pd_phys = paging_user_create();
    if (!pd_phys) {
        task_unlock();
        return -1;
    }

    /* 2) ELF 段和 TLS 模板复制，数据帧不要求连续。 */
    elf_image_t child_img;
    int fail = elf_clone(&parent->img, parent->pd_phys, pd_phys, &child_img) != 0;

    /* 3) 复制用户栈（连续块） */
    uint32_t child_stack = 0;
    if (!fail) {
        uint32_t pages = parent->user_stack_pages;
        child_stack = pmm_alloc_pages(pages);
        if (child_stack == 0) {
            fail = 1;
        } else {
            uint32_t sva = USER_STACK_TOP - pages * PMM_PAGE_SIZE;
            memcpy((void *)child_stack, (const void *)parent->user_stack_phys, pages * PAGE_SIZE);
            for (uint32_t k = 0; k < pages; k++) {
                if (paging_user_map(pd_phys, sva + k * PAGE_SIZE,
                                    child_stack + k * PAGE_SIZE, PTE_RW) != 0) {
                    fail = 1;
                    break;
                }
            }
        }
    }

    task_t *c = &g_tasks[slot];
    memset(&c->vm, 0, sizeof(c->vm));
    if (!fail && uservm_clone(&parent->vm, &c->vm, pd_phys) != 0) fail = 1;

    /* 失败：按自己记的账对称回滚，绝不回查页表 */
    if (fail) {
        paging_user_destroy(pd_phys);
        elf_release(&child_img);
        if (child_stack) pmm_free_pages(child_stack, parent->user_stack_pages);
        task_unlock();
        return -1;
    }

    /* 4) 登记子任务，复制 fd 表（pipe 递增引用计数在 fd_table_dup 内完成） */
    c->kstack     = ks_base(slot);
    c->kstack_top = c->kstack + TASK_KSIZE;
    stackchk_arm(c->kstack, TASK_KSIZE);   /* 守卫：见 stackchk.h */
    g_stackchk_reported[slot] = 0;   /* 槽位复用：告警状态归零 */
    c->pid        = g_next_pid++;
    c->state      = TASK_READY;
    c->ticks      = TASK_TIMESLICE;
    c->switches   = 0;
    c->cr3        = pd_phys;
    c->is_user    = 1;
    c->parent_pid = parent->pid;
    c->started_ms = pit_monotonic_ms();
    c->cpu_ms     = 0;
    c->web        = 0;
    c->tls_base   = parent->tls_base;
    c->tls_bytes  = parent->tls_bytes;
    c->tls_elf    = parent->tls_elf;
    c->thread_owner = 0;
    c->thread_stack = c->word_wait_slot = 0;
    c->word_wait_flags = 0;
    c->pin_low = c->pin_high = 0;
    c->file_reads = c->closing = 0;
    c->claimed_directory = 0;
    /* The parent's live registers are not necessarily in parent->fpu:
     * fork returns with identical floating-point state in both tasks. */
    c->fpu_saved  = fpu_available();
    if (c->fpu_saved) fpu_save(&c->fpu);
    c->exit_code  = 0;
    c->user_stack_phys   = child_stack;
    c->user_stack_pages  = parent->user_stack_pages;
    c->pd_phys    = pd_phys;
    c->img        = child_img;
    c->wait_next  = -1;
    c->wake_tick  = 0;
    c->wait_q     = 0;
    {
        const char *n = parent->name;
        int i = 0;
        for (; n[i] && i < 15; i++) c->name[i] = n[i];
        c->name[i] = '\0';
    }
    fd_table_dup(&c->fds, &parent->fds);

    /* 5) 摆子进程内核栈：ring3 出场帧，寄存器照搬父进程，eax 槽置 0 */
    /* 帧布局见 syscall.c 顶部注释（由 syscall_entry 汇编给出基址，不依赖 C prologue）：
     *   16 edi  17 esi  18 ebp  19 esp  20 ebx  21 edx  22 ecx  23 eax（pusha 区，/4 后）
     *   64/4=16 ... ; iret 帧：EIP=64 CS=68 EFLAGS=72 ESP=76 SS=80 -> 下标 16..20
     * 注意 pusha 区起始是 +16 字节 = 下标 4，别把两套下标混了。 */
    {
        uint32_t *sp = (uint32_t *)c->kstack_top;
        *--sp = fr[20];                  /* SS   （+80） */
        *--sp = fr[19];                  /* ESP  （+76） */
        *--sp = fr[18];                  /* EFLAGS（+72） */
        *--sp = fr[17];                  /* CS   （+68） */
        *--sp = fr[16];                  /* EIP  （+64） */
        *--sp = 0u;                      /* popa: eax（子进程返回 0） */
        *--sp = fr[10];                  /* ecx  （+40） */
        *--sp = fr[9];                   /* edx  （+36） */
        *--sp = fr[8];                   /* ebx  （+32） */
        *--sp = 0u;                      /* esp 占位（+28，popa 会弹掉，值无意义） */
        *--sp = fr[6];                   /* ebp  （+24） */
        *--sp = fr[5];                   /* esi  （+20） */
        *--sp = fr[4];                   /* edi  （+16） */
        *--sp = fr[15] & 0xffffu;       /* DS */
        *--sp = fr[14] & 0xffffu;       /* ES */
        *--sp = fr[13] & 0xffffu;       /* FS */
        *--sp = fr[12] & 0xffffu;       /* GS, including native TLS */
        *--sp = (uint32_t)task_fork_trampoline;
        *--sp = 0x0002u;                /* popfd 用 EFLAGS（IF=0） */
        *--sp = 0u;                     /* ebp  */
        *--sp = 0u;                     /* ebx  */
        *--sp = 0u;                     /* esi  */
        *--sp = 0u;                     /* edi  */
        c->esp = (uint32_t)sp;
    }

    int child_pid = (int)c->pid;
    task_unlock();                /* 此时子进程已完整（含栈帧），可被调度 */
    return child_pid;             /* 父进程拿到子 pid；子进程经栈帧返回 0 */
}

/* ---------- 等待队列与可睡眠阻塞（步骤 8a） ----------
 *
 * 正确性核心：丢失唤醒在结构上不可能。
 *   task_sleep 全程 IF=0——"查条件→入队→置 BLOCKED→切换"这条路径上
 *   任何唤醒源（IRQ1 键盘 / IRQ11 网卡 / IRQ0 定时）都无法插进来：
 *   唤醒者要么整体先跑（条件已真，等待者根本不入队），要么整体后跑
 *   （必然看得到入队与 BLOCKED 置位）。单核上，cli 窗口就是原子性。
 *
 * 超时用 g_pit_ticks（1ms/格，uint32 约 49.7 天回绕）：deadline 比较用
 * 回绕安全的有符号差。注意"超时打断后再次 task_sleep"会重新计满整个
 * timeout——本原语的调用方（wait_cond 风格包装）都持自己的绝对
 * deadline，不依赖 task_sleep 保留剩余预算。
 *
 * schedule() 发现无人可切而直接返回时，睡眠者"顶着 BLOCKED 状态"继续
 * 持有 CPU（状态对调度器的谎言）：此时它留在队列上，由 task_sleep 收尾
 * 摘链并 sti;hlt 停机等唤醒源。停机只能发生在任务上下文——schedule 若
 * 从 IRQ0 进来，被中断任务的 state 是 RUNNING，走不到这个分支。
 */

static void wq_push(wait_queue_t *wq, int idx) {
    g_tasks[idx].wait_next = wq->head;
    g_tasks[idx].wait_q = wq;
    wq->head = idx;
}

static void wq_remove(wait_queue_t *wq, int idx) {
    int *p = &wq->head;
    while (*p != -1) {
        if (*p == idx) {
            *p = g_tasks[idx].wait_next;
            g_tasks[idx].wait_next = -1;
            g_tasks[idx].wait_q = 0;
            return;
        }
        p = &g_tasks[*p].wait_next;
    }
}

/* panic 屏用：第一个守卫损坏的槽位（返回 slot+1），0 = 全部完好。
 *
 * 崩溃现场最该先知道的就是"是不是栈写穿了"—— 写穿的症状（某个看起来
 * 无关的静态数据被改）和"文件系统坏了""内存坏了"完全一样，没有这一行
 * 的话，每次都得重新推理一遍。 */
int task_stack_first_bad(void) {
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].kstack == 0) continue;
        if (stackchk_broken_layer(g_tasks[i].kstack, TASK_KSIZE) != -1)
            return (int)i + 1;
    }
    return 0;
}

void task_timer_tick(void) {
    if (!g_ready) return;
    task_t *running = &g_tasks[g_current];
    if (running->state == TASK_RUNNING && running->is_user) {
        task_t *leader = running->thread_owner ? running->thread_owner : running;
        ++leader->cpu_ms;
    }
    uint32_t now = g_pit_ticks;
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        task_t *t = &g_tasks[i];
        if (t->state != TASK_BLOCKED ||
            (!t->wake_tick && !(t->word_wait_flags & WORD_WAIT_TIMED))) continue;
        if ((int32_t)(now - t->wake_tick) < 0) continue;   /* 未到期 */
        if (t->wait_q != 0) wq_remove(t->wait_q, (int)i);
        t->wake_tick = 0;
        t->state = TASK_READY;     /* 真唤醒还是超时，由等待循环自查条件 */
    }

    /* 栈守卫巡检（见文件头的守卫说明） */
    if ((uint32_t)(now - g_stackchk_tick) >= STACKCHK_TICK_MS) {
        g_stackchk_tick = now;
        for (uint32_t i = 0; i < MAX_TASKS; i++) {
            if (g_tasks[i].kstack == 0) continue;      /* 没装载过 */
            if (g_stackchk_reported[i]) continue;      /* 已报过 */
            int layer = stackchk_broken_layer(g_tasks[i].kstack, TASK_KSIZE);
            if (layer == -1) continue;
            g_stackchk_reported[i] = 1;
            dmesg_write(layer == 1
                ? "STACKCHK: guard broken (a task wrote past its kernel "
                  "stack base)"
                : "STACKCHK: canary broken (a task kernel stack is nearly "
                  "exhausted)");
        }
    }
}

void task_wake_all(wait_queue_t *wq) {
    if (!g_ready || wq == 0) return;
    int i = wq->head;
    while (i != -1) {
        int nx = g_tasks[i].wait_next;
        g_tasks[i].wait_next = -1;
        g_tasks[i].wait_q = 0;
        g_tasks[i].wake_tick = 0;
        /* 只动真正睡着的。顶 BLOCKED 状态持 CPU 的睡眠者（见文件头）
         * 还没被切走，wake_all 若把它置 READY 会让 schedule 多派一次——
         * 但它随后的收尾会把状态归位，这里保持只字面唤醒。 */
        if (g_tasks[i].state == TASK_BLOCKED) g_tasks[i].state = TASK_READY;
        i = nx;
    }
    wq->head = -1;
}

static void task_sleep_impl(wait_queue_t *wq, uint32_t timeout_ms, int keep_irq_off) {
    if (!g_ready || wq == 0) return;
    if (g_lock_depth != 0) return;     /* 临界区内不许睡：schedule 也不切 */

    int me = (int)g_current;
    task_t *t = &g_tasks[me];

    asm volatile("cli");
    t->wake_tick = timeout_ms ? (g_pit_ticks + timeout_ms) : 0;
    if (timeout_ms && !t->wake_tick && !(t->word_wait_flags & WORD_WAIT_TIMED))
        t->wake_tick = 1; /* legacy queues use zero as the deadline sentinel */
    t->state = TASK_BLOCKED;
    wq_push(wq, me);
    schedule();                        /* 全程 IF=0：路径不可分割 */

    /* 回到这里两种可能：
     *   a) 被切走又切回——唤醒/超时方已摘链，调度器派发时置了 RUNNING；
     *   b) 无人可切，schedule 未切换直接返回——本任务"顶着 BLOCKED"
     *      继续持 CPU，且仍在队列上（这正是要的：wake_all 与 timer_tick
     *      都还能找到它。若在此前摘链/清 deadline，停机后就再无人能唤醒
     *      ——PIT 到点无人可标 READY，等于自锁）。 */
    if (t->state == TASK_BLOCKED) {
        /* b)：保持登记，开中断停机。从 hlt 醒来即某个唤醒源已跑完：
         * 可能是真唤醒、超时、或无关中断（假唤醒——调用方循环重查条件）。
         * 无论哪种，这里归一化状态后返回，由调用方判定下一步。 */
        if (keep_irq_off) asm volatile("sti; hlt; cli" ::: "memory");
        else asm volatile("sti; hlt");
        if (t->wait_q == wq) wq_remove(wq, me);
        t->wake_tick = 0;
        t->state = TASK_RUNNING;       /* 此刻 CPU 就在它手里，如实登记 */
        return;
    }
    t->wake_tick = 0;                  /* a)：清残留 deadline 即可 */
}

void task_sleep(wait_queue_t *wq, uint32_t timeout_ms) {
    task_sleep_impl(wq, timeout_ms, 0);
}

void task_yield(void) {
    if (!g_ready) return;
    /* 强制让出：不清零时间片的话，schedule() 会因为"片还没用完"直接返回，
     * yield 就成了空操作——忙等让位的循环会变成死锁。 */
    g_tasks[g_current].ticks = 0;
    schedule();
}

/* Wait queues remain live while woken tasks are waiting to be scheduled.
 * A sleeping process still owns a mapping reference, pinning its key. */
static struct {
    uint32_t key, refs;
    wait_queue_t queue;
} g_word_wait[MAX_TASKS];

static void task_drop_workers(task_t *owner) {
    uint32_t irq = irq_save_disable();
    /* Never cancel a worker holding the FS lock, device state or unpublished
     * frames. Block new reads first, then drain those already in the kernel. */
    owner->closing = 1;
    while (owner->file_reads) task_sleep_impl(&g_wq_reap, 2, 1);
    for (uint32_t i = 0; i < MAX_TASKS; ++i) {
        task_t *t = &g_tasks[i];
        if (t->thread_owner != owner) continue;
        /* A canceled worker never resumes its join or word wait. Unlink
         * both kinds of queue, but only word waits hold a key reference. */
        if (t->wait_q) wq_remove(t->wait_q, (int)i);
        if (t->word_wait_slot) --g_word_wait[t->word_wait_slot - 1].refs;
        task_clear_user_slot(t);
    }
    irq_restore(irq);
}

int task_wait_word(uint32_t key, uint32_t expected, uint32_t timeout_ms) {
    if (!g_ready || g_lock_depth || !key || (key & 3u) || timeout_ms > 0x7fffffffu) return -1;
    uint32_t irq = irq_save_disable();
    if (*(const volatile uint32_t *)pmm_pointer(key) != expected) {
        irq_restore(irq);
        return 1;
    }
    int slot = -1, free_slot = -1;
    for (int i = 0; i < MAX_TASKS; ++i) {
        if (g_word_wait[i].refs && g_word_wait[i].key == key) { slot = i; break; }
        if (!g_word_wait[i].refs) free_slot = i;
    }
    if (slot < 0) {
        slot = free_slot;
        if (slot < 0) { irq_restore(irq); return -1; }
        g_word_wait[slot].key = key;
        g_word_wait[slot].queue.head = -1;
    }
    ++g_word_wait[slot].refs;
    task_t *me = task_current();
    me->word_wait_slot = (uint32_t)slot + 1u;
    me->word_wait_flags = timeout_ms ? WORD_WAIT_TIMED : 0;
    uint32_t deadline = g_pit_ticks + timeout_ms;
    int result = 0;
    while (!(me->word_wait_flags & WORD_WAIT_SIGNALED)) {
        int32_t remaining = (int32_t)(deadline - g_pit_ticks);
        if (timeout_ms && remaining <= 0) { result = 2; break; }
        /* A spurious idle IRQ must not leave an interruptible dequeue /
         * requeue gap. Only an explicit wake of this task ends the wait. */
        task_sleep_impl(&g_word_wait[slot].queue, timeout_ms ? (uint32_t)remaining : 0, 1);
    }
    --g_word_wait[slot].refs;
    me->word_wait_slot = 0;
    me->word_wait_flags = 0;
    irq_restore(irq);
    return result;
}

int task_wake_word(uint32_t key, uint32_t limit) {
    if (!key || (key & 3u) || !limit) return -1;
    uint32_t irq = irq_save_disable();
    uint32_t count = 0;
    for (int i = 0; i < MAX_TASKS; ++i) {
        if (!g_word_wait[i].refs || g_word_wait[i].key != key) continue;
        wait_queue_t *q = &g_word_wait[i].queue;
        while (q->head != -1 && count < limit) {
            int idx = q->head;
            task_t *t = &g_tasks[idx];
            wq_remove(q, idx);
            if (t->state != TASK_BLOCKED) continue;
            t->word_wait_flags |= WORD_WAIT_SIGNALED;
            t->wake_tick = 0;
            t->state = TASK_READY;
            ++count;
        }
        break;
    }
    irq_restore(irq);
    return (int)count;
}

/* ---------- 调度 ---------- */

/*
 * 收割 ZOMBIE：任务退出（task_exit 把自己置 ZOMBIE）后，它的任务槽、
 * fd 表、内核栈都可以回收了。由 schedule() 在每次切换**之后**统一做：
 *   - 只收割 ZOMBIE（退出语义已经完成，谁都不再引用它的状态）
 *   - 从不收割 RUNNING/READY（正在用的栈）
 * 谁分配谁记账的对称面：task_create 分配的 fd 表在这里关闭释放。
 */
static void task_reap_zombies(void) {
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        task_t *t = &g_tasks[i];
        if (t->state != TASK_ZOMBIE) continue;
        /* 用户进程的 ZOMBIE 要留到 task_wait_pid 取走退出码再回收——
         * 自动回收会让父进程永远读不到退出码。 */
        if (t->is_user) continue;
        /* 关掉它打开的所有文件句柄（dirty 的落盘），防止 fd/kmalloc 泄漏 */
        for (uint32_t f = 3; f < MAX_OPEN_FDS; f++)
            fd_close(&t->fds, (int)f);
        t->pid = 0;
        t->esp = 0;
        t->state = TASK_UNUSED;
        t->name[0] = '\0';
        /* kstack/kstack_top 保留为 0 即可（栈池按槽位静态分配，无需 free） */
    }
}

void schedule(void) {
    if (!g_ready || g_lock_depth != 0) return;   /* 临界区内不切换 */

    task_t *cur = &g_tasks[g_current];
    /* 先判断再递减：ticks 是无符号数，若为 0 时再 -- 会下溢成 0xFFFFFFFF，
     * 于是下面的 "> 0" 永远成立，任务再也不会被切走（task_yield 会失效）。 */
    if (cur->ticks > 0) cur->ticks--;
    if (cur->state == TASK_RUNNING && cur->ticks > 0) return;   /* 时间片未用完 */

    /* 轮转：从当前下一位开始找 RUNNABLE */
    uint32_t next = g_current;
    for (uint32_t i = 1; i <= MAX_TASKS; i++) {
        uint32_t cand = (g_current + i) % MAX_TASKS;
        /* BLOCKED（步骤 8a）：睡在等待队列上，只等唤醒，不参与轮转 */
        if (g_tasks[cand].state == TASK_READY || g_tasks[cand].state == TASK_RUNNING) {
            next = cand;
            break;
        }
    }
    if (next == g_current) {
        /* 没有别的候选：睡眠者的等待循环自己负责停机等待（task_sleep
         * 里的 sti;hlt——只能任务上下文做，中断上下文 sti 会引 PIT 嵌套），
         * 这里直接返回，让调用方（很可能正睡在循环里）继续。 */
        cur->ticks = TASK_TIMESLICE;
        return;
    }

    task_t *n = &g_tasks[next];
    if (cur->state == TASK_RUNNING) cur->state = TASK_READY;

    uint32_t old_idx = g_current;
    g_current = next;
    n->state = TASK_RUNNING;
    n->ticks = TASK_TIMESLICE;
    n->switches++;
    g_sched_count++;

    /* 内核栈同时充当该任务的 ring3 陷入栈 */
    if (n->kstack_top) tss_set_kernel_stack(n->kstack_top);
    /* Incoming IRQ/syscall or fork frames reload GS after this update. */
    gdt_set_user_tls(n->tls_base, n->tls_bytes, n->tls_elf);

    /* 地址空间切换（步骤 6c）：用户进程带自己的页目录，内核任务用内核的。
     * 必须在 switch_to 之前——新任务可能首次出场，它的 iret 就要用新页目录
     * 取指；而本段代码所在的栈（旧任务内核栈）在两个页目录里都是
     * identity 映射的，换 CR3 不会让当前这条执行流失控。 */
    uint32_t cr3_cur = cur->cr3 ? cur->cr3 : PAGING_PD_ADDR;
    uint32_t cr3_new = n->cr3 ? n->cr3 : PAGING_PD_ADDR;
    if (cr3_new != cr3_cur) paging_switch_cr3(cr3_new);

    /* Interrupt-driven preemption can arrive with live x87/XMM registers.
     * Never expose a previous task's registers to a new/reused slot. */
    if (fpu_available()) {
        fpu_save(&cur->fpu);
        cur->fpu_saved = 1;
        fpu_restore(n->fpu_saved ? &n->fpu : 0);
    }
    switch_to(&g_tasks[old_idx].esp, n->esp);

    /* 切换回来后收割 ZOMBIE 槽位（含 fd 表释放）。
     * 放在 switch_to 之后：此刻我们在新任务上下文里，旧任务已停走，
     * 它的 ZOMBIE 状态不会再变。 */
    task_reap_zombies();
}

/* ---------- 临界区 ---------- */

void task_lock(void) {
    asm volatile("cli");
    g_lock_depth++;
}

void task_unlock(void) {
    if (g_lock_depth) g_lock_depth--;
    if (g_lock_depth == 0) asm volatile("sti");
}

/* ---------- 查询 ---------- */

task_t *task_current(void) { return g_ready ? &g_tasks[g_current] : 0; }

int task_directory_claimed(uint32_t directory) {
    uint32_t flags = irq_save_disable();
    int found = 0;
    for (uint32_t i = 0; g_ready && i < sizeof(g_tasks) / sizeof(g_tasks[0]); i++) {
        const task_t *t = &g_tasks[i];
        if (t->state != TASK_UNUSED && t->state != TASK_ZOMBIE &&
            t->claimed_directory &&
            (!directory || t->claimed_directory == directory)) {
            found = 1;
            break;
        }
    }
    irq_restore(flags);
    return found;
}

int task_claim_directory(task_t *owner, uint32_t directory) {
    if (!owner || owner != task_current() || !owner->is_user || owner->thread_owner ||
        !owner->pd_phys || owner->closing) return -1;
    if (!directory || owner->claimed_directory == directory) {
        owner->claimed_directory = directory;
        return 0;
    }
    if (owner->claimed_directory) return -1;
    if (task_directory_claimed(directory)) return -2;
    owner->claimed_directory = directory;
    return 0;
}

/* Caller checks and all access to the returned task stay under the IRQ gate. */
static task_t *task_observable_process(task_t *caller, uint32_t pid) {
    if (!caller || !caller->is_user || caller->thread_owner) return 0;
    task_t *target = !pid || pid == caller->pid ? caller : task_find((int)pid);
    if (!target || !target->is_user || target->thread_owner ||
        (target != caller && target->parent_pid != caller->pid)) return 0;
    return target;
}

int task_process_info(task_t *caller, uint32_t pid, uint32_t *parent_pid,
                      uint64_t *started_ms, uint64_t *cpu_ms) {
    uint32_t flags = irq_save_disable();
    task_t *target = task_observable_process(caller, pid);
    if (!target) {
        irq_restore(flags);
        return -1;
    }
    *parent_pid = target->parent_pid;
    *started_ms = target->started_ms;
    *cpu_ms = target->cpu_ms;
    const int result = (int)target->pid;
    irq_restore(flags);
    return result;
}

int task_process_rss_pages(task_t *caller, uint32_t pid, uint32_t *pages) {
    uint32_t flags = irq_save_disable();
    task_t *target = task_observable_process(caller, pid);
    if (!target || !target->pd_phys || target->closing || target->state == TASK_ZOMBIE) {
        irq_restore(flags);
        return -1;
    }
    uint32_t n = target->user_stack_pages + uservm_count_resident_pages(&target->vm);
    for (uint32_t i = 0; i < target->img.nseg; ++i)
        n += target->img.seg[i].pages;
    *pages = n;
    irq_restore(flags);
    return 0;
}
const task_t *task_table(uint32_t *out_count) {
    if (out_count) *out_count = MAX_TASKS;
    return g_tasks;
}
uint32_t task_count_running(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < MAX_TASKS; i++)
        if (g_tasks[i].state == TASK_READY || g_tasks[i].state == TASK_RUNNING) n++;
    return n;
}
uint32_t schedule_count(void) { return g_sched_count; }

/* ---------- 自检 ---------- */
/*
 * 两个计数线程各自自增一段时间。真抢占的判据不是"计数都涨了"
 * （协作式也会涨），而是：
 *   1) 两个任务的 switches 都 > 1  -> 调度器确实来回切过
 *   2) 总计数量级相当                 -> 没有饿死
 *   3) 切换过程中没有崩溃（能打印就说明栈没错）
 */
static volatile uint32_t g_a, g_b;
static volatile int g_a_done, g_b_done;
static wait_queue_t g_wq_self = {-1};   /* 自检：定时睡眠用（哨兵 -1，同上） */

static void tick_a(void *arg) {
    (void)arg;
    for (uint32_t i = 0; i < 200000u; i++) g_a++;
    g_a_done = 1;
}
static void tick_b(void *arg) {
    (void)arg;
    for (uint32_t i = 0; i < 200000u; i++) g_b++;
    g_b_done = 1;
}

int task_selftest(void (*out)(const char *)) {
    if (!out) return -1;
    int fail = 0;
    out("task scheduler self-test:\n");

    if (!g_ready) { out("  scheduler not initialized\n"); return 1; }

    g_a = g_b = 0;
    g_a_done = g_b_done = 0;
    int pa = task_create("selftest_a", tick_a, 0);
    int pb = task_create("selftest_b", tick_b, 0);
    if (pa < 0 || pb < 0) { out("  task_create failed\n"); return 1; }

    /* 自旋等待两者完成：期间 PIT 抢占应把它们来回切 */
    uint32_t guard = 0;
    while ((!g_a_done || !g_b_done) && guard++ < 0x2000000u) task_yield();

    /* 找这两个任务的最终状态 */
    task_t *ta = 0, *tb = 0;
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].pid == (uint32_t)pa) ta = &g_tasks[i];
        if (g_tasks[i].pid == (uint32_t)pb) tb = &g_tasks[i];
    }

    int ok_counts = (g_a == 200000u) && (g_b == 200000u);
    out("  both threads finished: ");
    out(ok_counts ? "yes [OK]\n" : "NO [FAIL]\n");
    if (!ok_counts) fail++;

    int ok_sw = (ta && tb && ta->switches > 1 && tb->switches > 1);
    out("  preempted more than once: ");
    out(ok_sw ? "yes [OK]\n" : "NO [FAIL]\n");
    if (!ok_sw) fail++;

    /* 两个任务被调度的次数不应差一个数量级（没饿死） */
    int ok_fair = 1;
    if (ta && tb && ta->switches && tb->switches) {
        uint32_t hi = ta->switches > tb->switches ? ta->switches : tb->switches;
        uint32_t lo = ta->switches > tb->switches ? tb->switches : ta->switches;
        if (lo == 0 || hi / lo > 10u) ok_fair = 0;
    }
    out("  no starvation: ");
    out(ok_fair ? "yes [OK]\n" : "NO [FAIL]\n");
    if (!ok_fair) fail++;

    if (ta) ta->state = TASK_UNUSED;
    if (tb) tb->state = TASK_UNUSED;

    /* 4) 定时睡眠（步骤 8a）：此刻没有别的可运行任务——task_sleep 会
     * 走"无人可切 → 保持入队登记 → sti;hlt 停机"路径，30ms 后由 IRQ0
     * 的 task_timer_tick 标 READY 并把 CPU 从 hlt 拉起来。睡眠期间
     * tick 必须前进（ woke = PIT 没停摆），且偏差在教学容差内。 */
    {
        uint32_t t0 = g_pit_ticks;
        task_sleep(&g_wq_self, 30);
        uint32_t dt = g_pit_ticks - t0;
        int ok_sleep = (dt >= 25u && dt <= 500u);
        out("  timed sleep 30ms woke via PIT: ");
        out(ok_sleep ? "yes [OK]\n" : "NO [FAIL]\n");
        if (!ok_sleep) fail++;
    }

    out(fail == 0 ? "  result: PASS\n" : "  result: FAIL\n");
    return fail;
}
