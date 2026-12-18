/* i686 compiler helper required by libc++'s chrono deadlines. The unsigned
 * long-division routine is already shared with Cerulia's freestanding kernel. */
extern unsigned long long __udivdi3(unsigned long long, unsigned long long);

long long __divdi3(long long num, long long den)
{
    unsigned long long a = (unsigned long long)num, b = (unsigned long long)den;
    if (num < 0) a = 0ull - a;
    if (den < 0) b = 0ull - b;
    const unsigned long long q = __udivdi3(a, b);
    return (long long)((num < 0) != (den < 0) ? 0ull - q : q);
}
