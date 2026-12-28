#define _POSIX_C_SOURCE 200809L

#include "ret2_io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define HEADER_SIZE 32
#define INDEX_SIZE 24

static const unsigned char file_magic[8] = {
    0x72, 0x65, 0x74, 0x32, 0x69, 0x6e, 0x70, 0x00};

struct ret2_file {
	const unsigned char *map;
	size_t size;
	uint64_t count, index_offset;
};

struct ret2_writer {
	int data_fd, index_fd, data_temp, index_temp;
	char *path, *data_path, *index_path;
	uint64_t offset, count;
	int64_t last_t;
	int have_last, failed;
};

static int
write_all(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len != 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int
copy_to(int dst, int src)
{
	unsigned char buf[4096];

	if (lseek(src, 0, SEEK_SET) != 0)
		return -1;
	for (;;) {
		ssize_t n = read(src, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -1;
		if (n == 0)
			return 0;
		if (write_all(dst, buf, (size_t)n) != 0)
			return -1;
	}
}

static char *
temp_name(const char *path, const char *suffix)
{
	size_t plen = strlen(path), slen = strlen(suffix);
	char *p;

	if (plen > SIZE_MAX - slen - 1)
		return NULL;
	p = malloc(plen + slen + 1);
	if (p == NULL)
		return NULL;
	memcpy(p, path, plen);
	memcpy(p + plen, suffix, slen + 1);
	return p;
}

static void
encode32(unsigned char *p, uint32_t x)
{
	p[0] = (unsigned char)x;
	p[1] = (unsigned char)((x >> 8) & 0xffU);
	p[2] = (unsigned char)((x >> 16) & 0xffU);
	p[3] = (unsigned char)((x >> 24) & 0xffU);
}

static void
encode64(unsigned char *p, uint64_t x)
{
	size_t i;

	for (i = 0; i < 8; i++)
		p[i] = (unsigned char)((x >> (8 * i)) & 0xffU);
}

static uint32_t
decode32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}

static uint64_t
decode64(const unsigned char *p)
{
	uint64_t x = 0;
	size_t i;

	for (i = 0; i < 8; i++)
		x |= (uint64_t)p[i] << (8 * i);
	return x;
}

static int64_t
decode_time(const unsigned char *p)
{
	uint64_t u = decode64(p);

	if (u <= (uint64_t)INT64_MAX)
		return (int64_t)u;
	return -1 - (int64_t)(UINT64_MAX - u);
}

static void
writer_cleanup(ret2_writer *w)
{
	if (w->data_fd >= 0) {
		close(w->data_fd);
		w->data_fd = -1;
	}
	if (w->index_fd >= 0) {
		close(w->index_fd);
		w->index_fd = -1;
	}
	if (w->data_temp)
		unlink(w->data_path);
	if (w->index_temp)
		unlink(w->index_path);
	w->data_temp = w->index_temp = 0;
}

static void
writer_free(ret2_writer *w)
{
	writer_cleanup(w);
	free(w->path);
	free(w->data_path);
	free(w->index_path);
	free(w);
}

static int
writer_fail(ret2_writer *w, int error)
{
	if (w->failed == RET2_OK)
		w->failed = error;
	writer_cleanup(w);
	return w->failed;
}

int
ret2_writer_open(ret2_writer **out, const char *path)
{
	size_t plen;
	ret2_writer *w;

	if (out == NULL || path == NULL)
		return RET2_EINVALID;
	plen = strlen(path);
	w = calloc(1, sizeof(*w));
	if (w == NULL)
		return RET2_ENOMEM;
	w->data_fd = w->index_fd = -1;
	w->path = malloc(plen + 1);
	w->data_path = temp_name(path, ".XXXXXX");
	w->index_path = temp_name(path, ".idx.XXXXXX");
	if (w->path == NULL || w->data_path == NULL || w->index_path == NULL) {
		writer_free(w);
		return RET2_ENOMEM;
	}
	memcpy(w->path, path, plen + 1);
	w->data_fd = mkstemp(w->data_path);
	if (w->data_fd < 0) {
		writer_free(w);
		return RET2_EREAD;
	}
	w->data_temp = 1;
	w->index_fd = mkstemp(w->index_path);
	if (w->index_fd < 0) {
		writer_free(w);
		return RET2_EREAD;
	}
	w->index_temp = 1;
	if (lseek(w->data_fd, HEADER_SIZE, SEEK_SET) != HEADER_SIZE) {
		writer_free(w);
		return RET2_EREAD;
	}
	w->offset = HEADER_SIZE;
	*out = w;
	return RET2_OK;
}

int
ret2_writer_add(ret2_writer *w, int64_t t, const void *data, size_t len)
{
	unsigned char entry[INDEX_SIZE];
	uint64_t add = (uint64_t)len, next_count, next_offset;

	if (w == NULL)
		return RET2_EINVALID;
	if (w->failed != RET2_OK)
		return w->failed;
	if (len != 0 && data == NULL)
		return writer_fail(w, RET2_EINVALID);
	if (w->have_last && t < w->last_t)
		return writer_fail(w, RET2_EORDER);
	if (add > UINT64_MAX - w->offset || w->count == UINT64_MAX)
		return writer_fail(w, RET2_EREAD);
	next_offset = w->offset + add;
	next_count = w->count + 1;
	if (next_count > (UINT64_MAX - next_offset) / INDEX_SIZE)
		return writer_fail(w, RET2_EREAD);
	if (len != 0 && write_all(w->data_fd, data, len) != 0)
		return writer_fail(w, RET2_EREAD);
	encode64(entry, (uint64_t)t);
	encode64(entry + 8, w->offset);
	encode64(entry + 16, add);
	if (write_all(w->index_fd, entry, sizeof(entry)) != 0)
		return writer_fail(w, RET2_EREAD);
	w->offset = next_offset;
	w->count = next_count;
	w->last_t = t;
	w->have_last = 1;
	return RET2_OK;
}

static void
encode_header(unsigned char *header, uint64_t count, uint64_t index_offset)
{
	memcpy(header, file_magic, sizeof(file_magic));
	encode32(header + 8, 1);
	encode32(header + 12, 0);
	encode64(header + 16, count);
	encode64(header + 24, index_offset);
}

int
ret2_writer_close(ret2_writer *w)
{
	unsigned char header[HEADER_SIZE];
	int error;

	if (w == NULL)
		return RET2_EINVALID;
	if (w->failed != RET2_OK) {
		error = w->failed;
		writer_free(w);
		return error;
	}
	if (copy_to(w->data_fd, w->index_fd) != 0)
		goto fail;
	if (close(w->index_fd) != 0) {
		w->index_fd = -1;
		goto fail;
	}
	w->index_fd = -1;
	if (unlink(w->index_path) != 0)
		goto fail;
	w->index_temp = 0;
	if (lseek(w->data_fd, 0, SEEK_SET) != 0)
		goto fail;
	encode_header(header, w->count, w->offset);
	if (write_all(w->data_fd, header, sizeof(header)) != 0 ||
	    fsync(w->data_fd) != 0)
		goto fail;
	if (close(w->data_fd) != 0) {
		w->data_fd = -1;
		goto fail;
	}
	w->data_fd = -1;
	if (rename(w->data_path, w->path) != 0)
		goto fail;
	w->data_temp = 0;
	writer_free(w);
	return RET2_OK;
fail:
	error = writer_fail(w, RET2_EREAD);
	writer_free(w);
	return error;
}

static int
file_parse(ret2_file *f, uint64_t size)
{
	uint64_t count, index;

	if (f->size < HEADER_SIZE ||
	    memcmp(f->map, file_magic, sizeof(file_magic)) != 0 ||
	    decode32(f->map + 8) != 1 || decode32(f->map + 12) != 0)
		return -1;
	count = decode64(f->map + 16);
	index = decode64(f->map + 24);
	if (index < HEADER_SIZE || index > size)
		return -1;
	if (count > (UINT64_MAX - index) / INDEX_SIZE)
		return -1;
	if (index + count * INDEX_SIZE != size)
		return -1;
	f->count = count;
	f->index_offset = index;
	return 0;
}

int
ret2_file_open(ret2_file **out, const char *path)
{
	struct stat st;
	ret2_file *f;
	uint64_t size;
	int fd;

	if (out == NULL || path == NULL)
		return RET2_EINVALID;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return RET2_EREAD;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size < HEADER_SIZE ||
	    (uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
		close(fd);
		return RET2_EREAD;
	}
	size = (uint64_t)st.st_size;
	f = calloc(1, sizeof(*f));
	if (f == NULL) {
		close(fd);
		return RET2_ENOMEM;
	}
	f->size = (size_t)size;
	f->map = mmap(NULL, f->size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (f->map == MAP_FAILED) {
		close(fd);
		free(f);
		return RET2_EREAD;
	}
	if (close(fd) != 0) {
		munmap((void *)f->map, f->size);
		free(f);
		return RET2_EREAD;
	}
	(void)posix_madvise((void *)f->map, f->size, POSIX_MADV_SEQUENTIAL);
	if (file_parse(f, size) != 0) {
		munmap((void *)f->map, f->size);
		free(f);
		return RET2_EREAD;
	}
	*out = f;
	return RET2_OK;
}

void
ret2_file_close(ret2_file *file)
{
	if (file == NULL)
		return;
	munmap((void *)file->map, file->size);
	free(file);
}

uint64_t
ret2_file_count(const ret2_file *file)
{
	return file == NULL ? 0 : file->count;
}

static const ret2_file *
file_ctx(void *ctx)
{
	return ctx;
}

int
ret2_file_read(
    void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	const ret2_file *file = file_ctx(ctx);
	const unsigned char *entry;
	uint64_t offset, length, at;
	int64_t when;

	if (file == NULL || t == NULL || data == NULL || len == NULL)
		return RET2_EREAD;
	if (seq >= file->count)
		return RET2_END;
	at = file->index_offset + seq * INDEX_SIZE;
	entry = file->map + (size_t)at;
	when = decode_time(entry);
	offset = decode64(entry + 8);
	length = decode64(entry + 16);
	if (offset > (uint64_t)SIZE_MAX || length > (uint64_t)SIZE_MAX)
		return RET2_EREAD;
	if (offset < HEADER_SIZE || offset > file->index_offset)
		return RET2_EREAD;
	if (offset > UINT64_MAX - length)
		return RET2_EREAD;
	if (offset + length > file->index_offset)
		return RET2_EREAD;
	*t = when;
	*data = file->map + (size_t)offset;
	*len = (size_t)length;
	return RET2_OK;
}
