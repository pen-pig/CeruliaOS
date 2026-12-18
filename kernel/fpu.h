#ifndef FPU_H
#define FPU_H

#include "types.h"

/* 探测并初始化 x87。返回：
 *   0  存在且已 fninit（控制字 = 0x037F：无穷大/舍入默认，所有异常屏蔽）
 *   -1 不存在（无 FPU 的 386/486SX，calc 不可用但不影响其余功能） */
int fpu_init(void);

/* fpu_init() 之后是否可用 */
int fpu_available(void);
uint32_t fpu_capabilities(void);

/* FXSAVE requires 16-byte alignment. Legacy hosts use only the first 108 bytes.
 * Never map these kernel-owned images into userspace. */
typedef struct {
    uint8_t bytes[512];
} __attribute__((aligned(16))) fpu_state_t;

/* Called with interrupts disabled. Save is non-destructive even on x87 hosts.
 * Passing NULL to restore loads a clean initial state for a new task. */
void fpu_save(fpu_state_t *state);
void fpu_restore(const fpu_state_t *state);

/* 自检：基本四则 + 比较精度。out==NULL 时静默。返回失败的断言数（0=全过） */
int fpu_selftest(void (*out)(const char *));

#endif
