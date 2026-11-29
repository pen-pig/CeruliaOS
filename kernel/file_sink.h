#ifndef FILE_SINK_H
#define FILE_SINK_H

#include "types.h"

/* Receives successive file bytes from a filesystem-owned I/O buffer.
 * Must consume them before returning, without re-entering the filesystem. */
typedef int (*file_sink_fn)(void *ctx, uint32_t offset, const uint8_t *data, uint32_t size);

#endif
