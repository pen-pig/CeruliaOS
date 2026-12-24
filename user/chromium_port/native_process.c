// Per-process environment and entropy for the freestanding Chromium CRT.
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>
#include "runtime_sync.h"
#include <sys/utsname.h>
#include "../../kernel/version.h"

int uname(struct utsname *out) {
    if (!out) { errno = EFAULT; return -1; }
    memset(out, 0, sizeof(*out));
    memcpy(out->sysname, "CeruliaOS", sizeof("CeruliaOS"));
    memcpy(out->release, EZOS_VERSION, sizeof(EZOS_VERSION));
    memcpy(out->machine, "i686", sizeof("i686"));
    return 0;
}

static runtime_account_t session;

// Populate the target environment before Chromium's C++ constructors.
// The kernel prevents account changes while a user process is running.
__attribute__((constructor(101))) static void init_session(void) {
    if (cerulia_call3(SYS_ACCOUNT_INFO, (uintptr_t)&session, 0, 0)) return;
    if (setenv("HOME", session.home, 1) || setenv("USER", session.name, 1) ||
        setenv("LOGNAME", session.name, 1) || setenv("TMPDIR", session.home, 1))
        abort();
}

uid_t getuid(void) { return session.name[0] ? session.uid : (uid_t)-1; }
gid_t getgid(void) { return session.name[0] ? session.gid : (gid_t)-1; }
uid_t geteuid(void) { return getuid(); }
gid_t getegid(void) { return getgid(); }

char *getcwd(char *buf, size_t size) {
    int allocated = !buf;
    if (!buf) {
        if (!size) size = 256;
        buf = malloc(size);
        if (!buf) { errno = ENOMEM; return NULL; }
    }
    if (!size) { errno = EINVAL; return NULL; }
    int result = cerulia_call3(SYS_CURRENT_DIR, (uintptr_t)buf, size, 0);
    if (result >= 0) return buf;
    if (allocated) free(buf);
    errno = result == -2 ? ERANGE : EIO;
    return NULL;
}

static cerulia_mutex_t env_lock = CERULIA_MUTEX_INIT;
static char **owned;

static int finish_env(int rc, int error) {
    if (cerulia_mutex_unlock(&env_lock)) abort();
    if (error) errno = error;
    return rc;
}

static size_t find_env(const char *key, size_t length) {
    size_t i = 0;
    while (environ[i] && (strncmp(environ[i], key, length) || environ[i][length] != '=')) ++i;
    return i;
}

char *getenv(const char *key) {
    if (!key || !*key || strchr(key, '=')) return NULL;
    size_t length = strlen(key);
    if (cerulia_mutex_lock(&env_lock)) abort();
    char *entry = environ[find_env(key, length)];
    finish_env(0, 0);
    return entry ? entry + length + 1 : NULL;
}

int setenv(const char *key, const char *value, int overwrite) {
    if (!key || !*key || strchr(key, '=') || !value) { errno = EINVAL; return -1; }
    if (cerulia_mutex_lock(&env_lock)) abort();
    size_t length = strlen(key), i = find_env(key, length);
    if (environ[i] && !overwrite) return finish_env(0, 0);
    size_t size = strlen(value);
    if (size > SIZE_MAX - 2 || length > SIZE_MAX - size - 2) return finish_env(-1, ENOMEM);
    char *entry = malloc(length + size + 2);
    if (!entry) return finish_env(-1, ENOMEM);
    memcpy(entry, key, length);
    entry[length] = '=';
    memcpy(entry + length + 1, value, size + 1);
    // CRT startup supplies an empty, static vector. Only realloc our own.
    if (!environ[i]) {
        char **next = realloc(owned, (i + 2) * sizeof(*owned));
        if (!next) { free(entry); return finish_env(-1, ENOMEM); }
        next[i + 1] = NULL;
        environ = owned = next;
    } else {
        free(environ[i]);
    }
    environ[i] = entry;
    return finish_env(0, 0);
}

int unsetenv(const char *key) {
    if (!key || !*key || strchr(key, '=')) { errno = EINVAL; return -1; }
    if (cerulia_mutex_lock(&env_lock)) abort();
    size_t i = find_env(key, strlen(key));
    if (environ[i]) {
        free(environ[i]);
        do { environ[i] = environ[i + 1]; } while (environ[i++]);
    }
    return finish_env(0, 0);
}

// Match the Rust target: no clock, address or deterministic fallback. Never
// execute RDRAND on guests whose virtual CPU masks this feature.
ssize_t getrandom(void *out, size_t bytes, unsigned flags) {
    if (flags & ~(GRND_NONBLOCK | GRND_RANDOM)) { errno = EINVAL; return -1; }
    if (!bytes) return 0;
    if (!out) { errno = EFAULT; return -1; }
    unsigned ecx, leaf;
    __asm__ volatile("cpuid" : "=c"(ecx), "=a"(leaf) : "1"(1u) : "ebx", "edx");
    if (!(ecx & (1u << 30))) { errno = ENOSYS; return -1; }
    if (bytes > INT_MAX) bytes = INT_MAX;
    size_t done = 0;
    while (done < bytes) {
        uint32_t word;
        unsigned char ok;
        for (unsigned tries = 0; ; ++tries) {
            __asm__ volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
            if (ok) break;
            if (tries == 9) { errno = EIO; return -1; }
            __asm__ volatile("pause");
        }
        size_t n = bytes - done < sizeof(word) ? bytes - done : sizeof(word);
        memcpy((char *)out + done, &word, n);
        done += n;
    }
    return done;
}

int getentropy(void *out, size_t length) {
    if (length > 256) { errno = EIO; return -1; }
    return getrandom(out, length, 0) < 0 ? -1 : 0;
}
