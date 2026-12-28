#ifndef RET2_IO_H
#define RET2_IO_H

#include <stddef.h>
#include <stdint.h>

#include "../ret2.h"

/*
 * Limits:
 * - Files must not be changed or truncated while mapped. Access may then
 *   raise SIGBUS, which the library does not catch.
 * - Prefer local disks. Network filesystems can also raise SIGBUS on I/O
 *   errors.
 * - Close a file only after freeing every replay and fork that uses it.
 * - The whole file, including future data, is readable by the process. This
 *   is not isolation.
 */

typedef struct ret2_file ret2_file;
typedef struct ret2_writer ret2_writer;

/* Return RET2_OK, RET2_EREAD for file/format/I/O failure, or RET2_ENOMEM. */
int ret2_file_open(ret2_file **out, const char *path);
void ret2_file_close(ret2_file *file);
uint64_t ret2_file_count(const ret2_file *file);
int ret2_file_read(
    void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len);

/* Open a temporary writer in the destination directory. */
int ret2_writer_open(ret2_writer **out, const char *path);
/* Return RET2_EORDER if t decreases. Any add failure discards the writer;
 * call ret2_writer_close to free it and remove temporary files. */
int ret2_writer_add(ret2_writer *w, int64_t t, const void *data, size_t len);
/* Consume w. Errors remove temporary files and leave the destination intact. */
int ret2_writer_close(ret2_writer *w);

#endif
