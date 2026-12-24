#ifndef CERULIA_NATIVE_ASSETS_H
#define CERULIA_NATIVE_ASSETS_H
#include <sys/types.h>

int asset_export_shared_fd(int fd);

// Kernel fds, urandom, immutable snapshots, then event descriptors.
enum { ASSET_FIRST = 96, ASSET_END = 256 };
static inline int is_asset(int fd) { return fd >= ASSET_FIRST && fd < ASSET_END; }
int asset_open(const char *name);
int asset_close(int fd);
ssize_t asset_read(int fd, void *buf, size_t size, off_t at);
off_t asset_seek(int fd, off_t offset, int whence);
void *asset_map(int fd, off_t offset, size_t length, int prot, int flags);
// 0 = released, 1 = not a snapshot, -1 = invalid or still pinned.
int asset_unmap(void *addr, size_t bytes);
#endif
