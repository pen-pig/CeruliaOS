"""Build portable musl formatting/math routines with Cerulia fd and TLS backends."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

from build_native_cxx import ROOT, run
from build_v8_bootstrap import MUSL, COMMON, check


FILES = {
    "ctype": "isalnum isalpha isblank iscntrl isdigit isgraph isprint ispunct isspace islower isupper isxdigit isascii tolower toupper "
             "iswlower iswupper towctrans __ctype_get_mb_cur_max iswalnum iswalpha iswblank "
             "iswcntrl iswdigit iswgraph iswprint iswpunct iswspace iswxdigit iswctype",
    "errno": "strerror",
    "multibyte": "internal btowc wctob mbrlen mbrtowc mbstowcs mbsinit mbsnrtowcs mbsrtowcs mbtowc wcrtomb wcsnrtombs wcsrtombs",
    "network": "htonl htons ntohl ntohs inet_ntop inet_pton in6addr_any in6addr_loopback gai_strerror",
    "locale": "c_locale localeconv strcoll strxfrm wcscoll wcsxfrm strtod_l langinfo __lctrans __mo_lookup",
    "time": "difftime strftime wcsftime strptime timegm gmtime_r __secs_to_tm __tm_to_secs __month_to_secs __year_to_secs",
    "regex": "fnmatch",
    "signal": "sigemptyset sigfillset sigismember sigaddset sigdelset",
    "stdlib": "abs llabs div atoi atol atof bsearch qsort qsort_nr strtol strtod wcstol wcstod",
    "prng": "rand rand_r",
    "internal": "intscan floatscan shgetc",
    "stdio": "printf fprintf vfprintf snprintf vsnprintf sprintf vsprintf vprintf "
             "fread fwrite fseek ftell feof ferror clearerr fputs fgets "
             "fileno __towrite __toread __overflow __uflow fwide fgetwc getwc fputwc "
             "ungetwc ungetc rewind vasprintf swprintf vswprintf vfwprintf vsscanf sscanf vfscanf fscanf puts",
    "string": "strerror_r strcasecmp strncasecmp wcschr wcscmp wmemcmp strlen strnlen strcmp strncmp strchr strchrnul strrchr strcpy stpcpy "
              "strncpy stpncpy strdup strcat strncat strstr memchr memrchr wmemchr wmemcpy wcslen wcsnlen wcscpy wcsncmp wcspbrk wcscspn strspn strcspn",
    "math": "atanh atanhf lround lrintf nearbyintf frexpf ilogbf __fpclassify __fpclassifyf ldexpf scalbnf llround frexpl frexp scalbnl scalbn copysignl copysign fabs fabsf fabsl lrint __signbitl __fpclassifyl "
            "acos asin atan atan2 cos sin tan cosh sinh tanh cbrt exp expm1 exp_data "
            "log log_data log1p log2 log2_data log10 pow pow_data sqrt sqrt_data "
            "fmod remainder remquo floorl powl __polevll llrint llroundf lroundf floor ceil ceilf round trunc rint nearbyint exp2 ldexp fmodl __cos __sin __tan __rem_pio2 "
            "__rem_pio2_large __expo2 modf modff nan nanf nextafter nextafterf",
}


def build(archive, work, out):
    check(archive, MUSL)
    with tarfile.open(archive) as tar:
        tar.extractall(work, filter="data")
    src = work / "musl-1.2.5"
    # musl's hosted pthread control block is not Cerulia's ELF TLS layout.
    locale = src / "src/internal/locale_impl.h"
    body = locale.read_text()
    body = body.replace('#include "pthread_impl.h"', '')
    body = body.replace("#define CURRENT_LOCALE (__pthread_self()->locale)",
                        "extern _Thread_local locale_t cerulia_locale;\n#define CURRENT_LOCALE cerulia_locale")
    body = body.replace("__pthread_self()->locale->cat", "CURRENT_LOCALE->cat")
    locale.write_text(body)
    subprocess.run(["./configure", "--target=i386", "CC=gcc -m32"], cwd=src, check=True)
    subprocess.run(["make", "obj/include/bits/alltypes.h"], cwd=src, check=True)
    dirs = ("obj/include", "arch/i386", "arch/generic", "src/internal", "src/include", "include")
    flags = [*COMMON, "-msse2", "-mfpmath=sse", "-nostdinc", "-D_INTERNAL_SYSCALL_H",
             "-Werror=implicit-function-declaration", "-I", ROOT / "user",
             *("-I" + str(src / d) for d in dirs)]
    files = [src / "src" / group / (name + ".c")
             for group, names in FILES.items() for name in names.split()]
    files += sorted((src / "src/math").glob("__math_*.c"))
    files += [src / "src/setjmp/i386" / name for name in ("setjmp.s", "longjmp.s")]
    files.append(ROOT / "user/libcxx_port/native_stdio.c")
    files.append(ROOT / "user/libcxx_port/native_fenv.c")
    files.append(ROOT / "user/libcxx_port/native_locale.c")
    objects = []
    for path in files:
        obj = work / (path.stem + ".o")
        run(["gcc", *flags, "-c", path, "-o", obj])
        objects.append(obj)
    lib = work / "libcerulia_c.a"
    run(["ar", "rcsD", lib, *objects])
    out.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(lib, out)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out", required=True, type=Path)
    args = p.parse_args()
    with tempfile.TemporaryDirectory(prefix="cerulia-libc-") as scratch:
        build(ROOT / "third_party/webjs/musl-1.2.5.tar.gz", Path(scratch), args.out.resolve())
