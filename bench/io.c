#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../io/ret2_io.h"

#define PAYLOAD 64

typedef struct {
	int64_t t;
	const void *data;
	size_t len;
} item;

typedef struct {
	const item *items;
	size_t n;
} array_input;

static int
array_read(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	array_input *in = ctx;
	const item *it;

	if (seq >= in->n)
		return RET2_END;
	it = &in->items[(size_t)seq];
	*t = it->t;
	*data = it->data;
	*len = it->len;
	return RET2_OK;
}

static char *
temp_path(void)
{
	const char *base = getenv("TMPDIR");
	char *p;
	size_t n;
	int slash, fd;

	if (base == NULL || *base == '\0')
		base = "/tmp";
	n = strlen(base);
	slash = base[n - 1] == '/';
	p = malloc(n + (slash ? 0 : 1) + sizeof("ret2bench.XXXXXX"));
	if (p == NULL)
		return NULL;
	snprintf(p, n + (slash ? 0 : 1) + sizeof("ret2bench.XXXXXX"), "%s%s%s",
	    base, slash ? "" : "/", "ret2bench.XXXXXX");
	fd = mkstemp(p);
	if (fd < 0) {
		free(p);
		return NULL;
	}
	if (close(fd) != 0 || unlink(p) != 0) {
		free(p);
		return NULL;
	}
	return p;
}

static int
parse_mb(const char *s, uint64_t *out)
{
	char *end;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || *s == '\0' || *end != '\0' || v == 0 ||
	    (uint64_t)v > UINT64_MAX / (1024ULL * 1024ULL))
		return -1;
	*out = (uint64_t)v;
	return 0;
}

static void
fill_data(unsigned char *data, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		data[i] = (unsigned char)(i * 131U + 7U);
}

static void
fill_items(item *items, uint64_t count, const unsigned char *data)
{
	uint64_t i;

	for (i = 0; i < count; i++) {
		items[i].t = (int64_t)i;
		items[i].data = data + (size_t)i * PAYLOAD;
		items[i].len = PAYLOAD;
	}
}

static int
write_bench_file(const char *path, uint64_t count, const unsigned char *data)
{
	ret2_writer *w;
	uint64_t i;
	int error;

	error = ret2_writer_open(&w, path);
	if (error != RET2_OK)
		return error;
	for (i = 0; i < count; i++) {
		error = ret2_writer_add(
		    w, (int64_t)i, data + (size_t)i * PAYLOAD, PAYLOAD);
		if (error != RET2_OK) {
			(void)ret2_writer_close(w);
			return error;
		}
	}
	return ret2_writer_close(w);
}

static int
run_replay(ret2_read read, void *ctx, uint64_t expect, double *seconds,
    unsigned char out[32])
{
	struct timespec start, stop;
	ret2 *r = ret2_new();
	ret2_event event;
	uint64_t count = 0;
	int status;

	if (r == NULL)
		return 1;
	if (ret2_input(r, 1, read, ctx, RET2_STABLE) != RET2_OK) {
		ret2_free(r);
		return 1;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
		ret2_free(r);
		return 1;
	}
	while ((status = ret2_next(r, &event)) == RET2_OK)
		count++;
	if (clock_gettime(CLOCK_MONOTONIC, &stop) != 0) {
		ret2_free(r);
		return 1;
	}
	if (status != RET2_END || count != expect) {
		ret2_free(r);
		return 1;
	}
	ret2_digest(r, out);
	ret2_free(r);
	*seconds = (double)(stop.tv_sec - start.tv_sec) +
	           (double)(stop.tv_nsec - start.tv_nsec) / 1000000000.0;
	return *seconds > 0.0 ? 0 : 1;
}

static void
report(const char *name, uint64_t events, uint64_t bytes, double seconds)
{
	printf("%-5s  %" PRIu64 " events  %.3f s  %.0f events/s  %.1f MB/s\n",
	    name, events, seconds, (double)events / seconds,
	    (double)bytes / seconds / 1000000.0);
}

static int
bench_size(uint64_t mb)
{
	uint64_t bytes = mb * 1024ULL * 1024ULL;
	uint64_t count = bytes / PAYLOAD;
	char *path = NULL;
	unsigned char *data = NULL;
	item *items = NULL;
	unsigned char da[32], db[32];
	ret2_file *file = NULL;
	array_input in;
	double sec_a, sec_m;
	int rc = 1;

	if (bytes == 0 || bytes > (uint64_t)SIZE_MAX || count == 0 ||
	    count > SIZE_MAX / sizeof(*items) || count > (uint64_t)INT64_MAX) {
		fprintf(stderr, "bench: bad size\n");
		return 1;
	}
	path = temp_path();
	data = malloc((size_t)bytes);
	items = malloc((size_t)count * sizeof(*items));
	if (path == NULL || data == NULL || items == NULL)
		goto out;
	fill_data(data, (size_t)bytes);
	fill_items(items, count, data);
	if (write_bench_file(path, count, data) != RET2_OK)
		goto out;
	if (ret2_file_open(&file, path) != RET2_OK)
		goto out;
	in.items = items;
	in.n = (size_t)count;
	if (run_replay(array_read, &in, count, &sec_a, da) != 0 ||
	    run_replay(ret2_file_read, file, count, &sec_m, db) != 0)
		goto out;
	if (memcmp(da, db, sizeof(da)) != 0) {
		fprintf(stderr, "bench: digest mismatch\n");
		goto out;
	}
	report("array", count, bytes, sec_a);
	report("mmap", count, bytes, sec_m);
	printf("payload %" PRIu64 " MB, RET2_STABLE, digest enabled\n", mb);
	rc = 0;
out:
	ret2_file_close(file);
	if (path != NULL)
		(void)unlink(path);
	free(items);
	free(data);
	free(path);
	return rc;
}

int
main(int argc, char *argv[])
{
	uint64_t mb = 64;

	if (argc > 2 || (argc == 2 && parse_mb(argv[1], &mb) != 0)) {
		fprintf(
		    stderr, "usage: %s [payload MB, default 64]\n", argv[0]);
		return 2;
	}
	return bench_size(mb);
}
