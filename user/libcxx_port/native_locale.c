/* Builtin C and C.UTF-8 locales, using musl's real character tables and
 * per-thread Cerulia static TLS. No Linux TCB, locale archives or gettext IO. */
#include <locale_impl.h>
#include <errno.h>
#include <string.h>
#include <nl_types.h>
#include <time.h>

_Thread_local locale_t cerulia_locale = UTF8_LOCALE;
static _Thread_local int use_global = 1;

locale_t newlocale(int mask, const char *name, locale_t base) {
    if (!name || (mask & ~LC_ALL_MASK) || (base && base != C_LOCALE && base != UTF8_LOCALE)) {
        errno = EINVAL; return 0;
    }
    int utf = !*name || !strcmp(name,"C.UTF-8") || !strcmp(name,"C.utf8");
    if (!utf && strcmp(name,"C") && strcmp(name,"POSIX")) { errno = ENOENT; return 0; }
    if (!(mask & LC_CTYPE_MASK)) return base ? base : C_LOCALE;
    return utf ? UTF8_LOCALE : C_LOCALE;
}
void freelocale(locale_t loc) { (void)loc; /* builtin locales have static lifetime */ }
locale_t uselocale(locale_t loc) {
    locale_t old = use_global ? LC_GLOBAL_LOCALE : cerulia_locale;
    if (loc) {
        if (loc != LC_GLOBAL_LOCALE && loc != C_LOCALE && loc != UTF8_LOCALE) {
            errno = EINVAL; return 0;
        }
        use_global = loc == LC_GLOBAL_LOCALE;
        cerulia_locale = use_global ? UTF8_LOCALE : loc;
    }
    return old;
}
nl_catd catopen(const char *s, int flag) { (void)s; (void)flag; errno = ENOENT; return (nl_catd)-1; }
char *catgets(nl_catd d, int set, int id, const char *s) {
    (void)d; (void)set; (void)id; errno = ENOMSG; return (char *)s;
}
int catclose(nl_catd d) { (void)d; errno = EBADF; return -1; }
const char *__tm_to_tzname(const struct tm *tm) { return tm->tm_isdst < 0 ? "" : "UTC"; }
