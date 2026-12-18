/* The pinned IA32 V8 configuration requires SSE2. Preserve the rounding
 * direction, masks and flags not requested in both floating-point units. */
#include <fenv.h>
#include <stdint.h>

int fetestexcept(int excepts) {
    uint16_t sw;
    uint32_t mx;
    __asm__ volatile ("fnstsw %0" : "=a"(sw));
    __asm__ volatile ("stmxcsr %0" : "=m"(mx));
    return (sw | mx) & excepts & FE_ALL_EXCEPT;
}

int feclearexcept(int excepts) {
    unsigned mask = (unsigned)excepts & FE_ALL_EXCEPT;
    uint32_t mx;
    /* 32-bit protected-mode FNSTENV layout: status word at byte 4.
     * FNSTENV temporarily masks exceptions; FLDENV restores the control word. */
    struct { uint16_t control, reserved, status, rest[11]; } env;
    _Static_assert(sizeof(env) == 28, "i386 x87 env");
    __asm__ volatile ("fnstenv %0" : "=m"(env));
    env.status &= (uint16_t)~mask;
    __asm__ volatile ("fldenv %0" :: "m"(env));
    __asm__ volatile ("stmxcsr %0" : "=m"(mx));
    mx &= ~mask;
    __asm__ volatile ("ldmxcsr %0" :: "m"(mx));
    return 0;
}

extern unsigned long long __umoddi3(unsigned long long, unsigned long long);
extern unsigned long long __udivmoddi4(unsigned long long, unsigned long long, unsigned long long *);
long long __divmoddi4(long long n, long long d, long long *rem) {
    unsigned long long a = n, b = d, r;
    unsigned long long q = __udivmoddi4(n < 0 ? 0ull-a : a, d < 0 ? 0ull-b : b, &r);
    *rem = (long long)(n < 0 ? 0ull-r : r);
    return (long long)((n < 0) != (d < 0) ? 0ull-q : q);
}
long long __moddi3(long long num, long long den) {
    unsigned long long a = num, b = den;
    unsigned long long rem = __umoddi3(num < 0 ? 0ull-a : a, den < 0 ? 0ull-b : b);
    return (long long)(num < 0 ? 0ull-rem : rem);
}
