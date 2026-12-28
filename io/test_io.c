#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ret2_io.h"

#define CHECK(...)                                                             \
	do {                                                                   \
		if (!(__VA_ARGS__))                                            \
			return fail(__LINE__, #__VA_ARGS__);                   \
	} while (0)

static int
fail(int line, const char *condition)
{
	fprintf(stderr, "io/test_io.c:%d: check failed: %s\n", line, condition);
	return 1;
}

typedef struct {
	int64_t t;
	const void *data;
	size_t len;
} item;

typedef struct {
	const item *items;
	size_t n;
} array_input;

typedef struct {
	uint64_t state;
	int64_t t;
} rng;

static char *
temp_dir(void)
{
	const char *base = getenv("TMPDIR");
	char *p;
	size_t n;
	int slash;

	if (base == NULL || *base == '\0')
		base = "/tmp";
	n = strlen(base);
	slash = base[n - 1] == '/';
	p = malloc(n + (slash ? 0 : 1) + sizeof("ret2io.XXXXXX"));
	if (p == NULL)
		return NULL;
	snprintf(p, n + (slash ? 0 : 1) + sizeof("ret2io.XXXXXX"), "%s%s%s",
	    base, slash ? "" : "/", "ret2io.XXXXXX");
	{
		int fd = mkstemp(p);

		if (fd < 0) {
			free(p);
			return NULL;
		}
		close(fd);
		if (unlink(p) != 0 || mkdir(p, 0700) != 0) {
			free(p);
			return NULL;
		}
	}
	return p;
}

static char *
join_path(const char *dir, const char *name)
{
	size_t n = strlen(dir) + strlen(name) + 2;
	char *p = malloc(n);

	if (p != NULL)
		snprintf(p, n, "%s/%s", dir, name);
	return p;
}

static int
write_all(int fd, const void *data, size_t len)
{
	const unsigned char *p = data;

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
write_bytes(const char *path, const void *data, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	int rc;

	if (fd < 0)
		return -1;
	rc = write_all(fd, data, len);
	if (close(fd) != 0)
		rc = -1;
	return rc;
}

static int
read_file(const char *path, unsigned char **out, size_t *out_len)
{
	struct stat st;
	unsigned char *data = NULL;
	size_t len, done = 0;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0 || st.st_size < 0 ||
	    (uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
		close(fd);
		return -1;
	}
	len = (size_t)st.st_size;
	data = malloc(len == 0 ? 1 : len);
	if (data == NULL) {
		close(fd);
		return -1;
	}
	while (done < len) {
		ssize_t n = read(fd, data + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			free(data);
			close(fd);
			return -1;
		}
		done += (size_t)n;
	}
	if (close(fd) != 0) {
		free(data);
		return -1;
	}
	*out = data;
	*out_len = len;
	return 0;
}

static int
file_equals(const char *path, const void *want, size_t want_len)
{
	unsigned char *got;
	size_t len;
	int rc = 0;

	if (read_file(path, &got, &len) != 0)
		return 0;
	if (len != want_len || (len != 0 && memcmp(got, want, len) != 0))
		rc = 0;
	else
		rc = 1;
	free(got);
	return rc;
}

static int
count_prefix(const char *dir, const char *prefix)
{
	DIR *d = opendir(dir);
	const struct dirent *e;
	size_t plen = strlen(prefix);
	int count = 0;

	if (d == NULL)
		return -1;
	while ((e = readdir(d)) != NULL) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		if (strncmp(e->d_name, prefix, plen) == 0)
			count++;
	}
	closedir(d);
	return count;
}

static void
put32(unsigned char *p, uint32_t x)
{
	p[0] = (unsigned char)x;
	p[1] = (unsigned char)((x >> 8) & 0xffU);
	p[2] = (unsigned char)((x >> 16) & 0xffU);
	p[3] = (unsigned char)((x >> 24) & 0xffU);
}

static void
put64(unsigned char *p, uint64_t x)
{
	size_t i;

	for (i = 0; i < 8; i++)
		p[i] = (unsigned char)((x >> (8 * i)) & 0xffU);
}

static uint32_t
get32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}

static uint64_t
get64(const unsigned char *p)
{
	uint64_t x = 0;
	size_t i;

	for (i = 0; i < 8; i++)
		x |= (uint64_t)p[i] << (8 * i);
	return x;
}

static int
header_is(const unsigned char *p, size_t len, uint64_t count, uint64_t index)
{
	static const unsigned char magic[8] = {
	    0x72, 0x65, 0x74, 0x32, 0x69, 0x6e, 0x70, 0x00};

	return len >= 32 && memcmp(p, magic, sizeof(magic)) == 0 &&
	       get32(p + 8) == 1 && get32(p + 12) == 0 &&
	       get64(p + 16) == count && get64(p + 24) == index;
}

static int
test_writer_empty(const char *dir)
{
	unsigned char *data;
	size_t len;
	char *path = join_path(dir, "empty");
	ret2_writer *w;
	int ok;

	CHECK(path != NULL);
	CHECK(ret2_writer_open(&w, path) == RET2_OK);
	CHECK(ret2_writer_close(w) == RET2_OK);
	CHECK(read_file(path, &data, &len) == 0);
	ok = header_is(data, len, 0, 32) && len == 32;
	free(data);
	CHECK(ok);
	CHECK(count_prefix(dir, "empty.") == 0);
	free(path);
	return 0;
}

static int
test_writer_entries(const char *dir)
{
	unsigned char want[107];
	char *path = join_path(dir, "raw");
	ret2_writer *w;

	CHECK(path != NULL);
	memset(want, 0, sizeof(want));
	memcpy(want, "ret2inp", 8);
	put32(want + 8, 1);
	put32(want + 12, 0);
	put64(want + 16, 3);
	put64(want + 24, 35);
	want[32] = 'a';
	want[33] = 'b';
	want[34] = 'c';
	put64(want + 35, (uint64_t)INT64_MIN);
	put64(want + 43, 32);
	put64(want + 51, 0);
	put64(want + 59, (uint64_t)-1);
	put64(want + 67, 32);
	put64(want + 75, 1);
	put64(want + 83, (uint64_t)INT64_MAX);
	put64(want + 91, 33);
	put64(want + 99, 2);
	CHECK(ret2_writer_open(&w, path) == RET2_OK);
	CHECK(ret2_writer_add(w, INT64_MIN, NULL, 0) == RET2_OK);
	CHECK(ret2_writer_add(w, -1, "a", 1) == RET2_OK);
	CHECK(ret2_writer_add(w, INT64_MAX, "bc", 2) == RET2_OK);
	CHECK(ret2_writer_close(w) == RET2_OK);
	CHECK(file_equals(path, want, sizeof(want)));
	CHECK(count_prefix(dir, "raw.") == 0);
	free(path);
	return 0;
}

static int
test_writer_failure(const char *dir)
{
	static const unsigned char original[] = "original";
	char *path = join_path(dir, "orig");
	char *other = join_path(dir, "written");
	char *fresh = join_path(dir, "fresh");
	char *dpath = join_path(dir, "dirfail");
	struct stat st;
	ret2_writer *w;
	int rc;

	CHECK(path != NULL && other != NULL && fresh != NULL && dpath != NULL);
	CHECK(write_bytes(path, original, sizeof(original) - 1) == 0);
	CHECK(ret2_writer_open(&w, path) == RET2_OK);
	CHECK(ret2_writer_add(w, 5, "a", 1) == RET2_OK);
	CHECK(ret2_writer_add(w, 4, "b", 1) == RET2_EORDER);
	CHECK(ret2_writer_close(w) == RET2_EORDER);
	CHECK(file_equals(path, original, sizeof(original) - 1));
	CHECK(count_prefix(dir, "orig.") == 0);
	CHECK(ret2_writer_open(&w, other) == RET2_OK);
	CHECK(ret2_writer_add(w, 5, "a", 1) == RET2_OK);
	CHECK(ret2_writer_add(w, 5, "b", 1) == RET2_OK);
	CHECK(ret2_writer_close(w) == RET2_OK);
	CHECK(ret2_writer_open(&w, fresh) == RET2_OK);
	CHECK(ret2_writer_add(w, 5, "a", 1) == RET2_OK);
	CHECK(ret2_writer_add(w, 4, "b", 1) == RET2_EORDER);
	CHECK(ret2_writer_close(w) == RET2_EORDER);
	CHECK(access(fresh, F_OK) != 0);
	CHECK(mkdir(dpath, 0700) == 0);
	CHECK(ret2_writer_open(&w, dpath) == RET2_OK);
	CHECK(ret2_writer_add(w, 1, "x", 1) == RET2_OK);
	rc = ret2_writer_close(w);
	CHECK(rc != RET2_OK);
	CHECK(stat(dpath, &st) == 0 && S_ISDIR(st.st_mode));
	CHECK(count_prefix(dir, "dirfail.") == 0);
	free(path);
	free(other);
	free(fresh);
	free(dpath);
	return 0;
}

static int
write_items(const char *path, const item *items, size_t n)
{
	ret2_writer *w;
	size_t i;
	int error;

	error = ret2_writer_open(&w, path);
	if (error != RET2_OK)
		return error;
	for (i = 0; i < n; i++) {
		error =
		    ret2_writer_add(w, items[i].t, items[i].data, items[i].len);
		if (error != RET2_OK) {
			(void)ret2_writer_close(w);
			return error;
		}
	}
	return ret2_writer_close(w);
}

static int
read_matches(ret2_file *file, uint64_t seq, const item *it)
{
	int64_t t;
	const void *data;
	size_t len;

	if (ret2_file_read(file, seq, &t, &data, &len) != RET2_OK)
		return 0;
	if (t != it->t || len != it->len)
		return 0;
	return len == 0 || memcmp(data, it->data, len) == 0;
}

static int
roundtrip_items(const char *dir, const char *name, const item *items, size_t n)
{
	char *path = join_path(dir, name);
	ret2_file *file;
	int64_t t;
	const void *data;
	size_t len;
	uint64_t i;
	int ok;

	CHECK(path != NULL);
	CHECK(write_items(path, items, n) == RET2_OK);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	ok = ret2_file_count(file) == n;
	for (i = 0; ok && i < n; i++)
		ok = read_matches(file, i, &items[i]);
	if (ok)
		ok = ret2_file_read(file, (uint64_t)n, &t, &data, &len) ==
		     RET2_END;
	if (ok)
		ok = ret2_file_read(file, UINT64_MAX, &t, &data, &len) ==
		     RET2_END;
	ret2_file_close(file);
	free(path);
	CHECK(ok);
	return 0;
}

static int
test_roundtrip_cases(const char *dir)
{
	static const unsigned char raw[] = {0, 0xff, 0x80, 0x7f};
	static const item one[] = {{7, "one", 3}};
	static const item small[] = {{INT64_MIN, NULL, 0}, {INT64_MIN, "a", 1},
	    {-1, NULL, 0}, {0, raw, sizeof(raw)}, {0, "", 0},
	    {INT64_MAX, "z", 1}};

	CHECK(roundtrip_items(dir, "rt0", NULL, 0) == 0);
	CHECK(roundtrip_items(dir, "rt1", one, 1) == 0);
	CHECK(roundtrip_items(dir, "rts", small, 6) == 0);
	return 0;
}

static uint64_t
rng_next(rng *g)
{
	g->state = g->state * 6364136223846793005ULL + 1442695040888963407ULL;
	return g->state;
}

static void
rng_entry(rng *g, int64_t *t, unsigned char *buf, size_t *len)
{
	size_t i, n;

	*t = g->t;
	g->t += (int64_t)(rng_next(g) % 1000);
	n = (size_t)(rng_next(g) % 97);
	for (i = 0; i < n; i++)
		buf[i] = (unsigned char)(rng_next(g) >> 56);
	*len = n;
}

static int
test_random(const char *dir)
{
	enum { COUNT = 100000 };
	static const rng start = {88172645463325252ULL, -1000000000000LL};
	unsigned char buf[97];
	char *path = join_path(dir, "random");
	ret2_writer *w;
	ret2_file *file;
	rng g = start;
	int64_t t, want_t = 0;
	const void *data;
	size_t len, want_len = 0;
	uint64_t i;
	int ok = 1;

	CHECK(path != NULL);
	CHECK(ret2_writer_open(&w, path) == RET2_OK);
	for (i = 0; i < COUNT; i++) {
		rng_entry(&g, &t, buf, &len);
		CHECK(ret2_writer_add(w, t, buf, len) == RET2_OK);
	}
	CHECK(ret2_writer_close(w) == RET2_OK);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	ok = ret2_file_count(file) == COUNT;
	g = start;
	for (i = 0; ok && i < COUNT; i++) {
		rng_entry(&g, &want_t, buf, &want_len);
		if (ret2_file_read(file, i, &t, &data, &len) != RET2_OK ||
		    t != want_t || len != want_len ||
		    (len != 0 && memcmp(data, buf, len) != 0))
			ok = 0;
	}
	if (ok)
		ok = ret2_file_read(file, COUNT, &t, &data, &len) == RET2_END;
	ret2_file_close(file);
	free(path);
	CHECK(ok);
	return 0;
}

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

static int
replay_digest(
    ret2_read read, void *ctx, unsigned flags, size_t n, unsigned char out[32])
{
	ret2 *r = ret2_new();
	ret2_event event;
	int status;
	size_t count = 0;

	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, read, ctx, flags) == RET2_OK);
	while ((status = ret2_next(r, &event)) == RET2_OK)
		count++;
	CHECK(status == RET2_END);
	CHECK(count == n);
	ret2_digest(r, out);
	ret2_free(r);
	return 0;
}

static int
digest_is(const ret2 *r, const char *want)
{
	static const char digits[] = "0123456789abcdef";
	unsigned char digest[32];
	char got[65];
	size_t i;

	ret2_digest(r, digest);
	for (i = 0; i < 32; i++) {
		got[2 * i] = digits[digest[i] >> 4];
		got[2 * i + 1] = digits[digest[i] & 15];
	}
	got[64] = '\0';
	if (strcmp(got, want) != 0)
		fprintf(stderr, "digest: got %s, want %s\n", got, want);
	return strcmp(got, want) == 0;
}

static int
test_digest_parity(const char *dir)
{
	static const unsigned char bin[] = {0, 1, 2, 3, 0xff};
	static const item items[] = {{INT64_MIN, NULL, 0}, {INT64_MIN, "ab", 2},
	    {-5, "", 0}, {0, bin, sizeof(bin)}, {0, "q", 1},
	    {7, "long payload text", 17}, {INT64_MAX, NULL, 0}};
	enum { N = sizeof(items) / sizeof(items[0]) };
	array_input in = {items, N};
	char *path = join_path(dir, "parity");
	ret2_file *file;
	unsigned char a[32], b[32];

	CHECK(path != NULL);
	CHECK(write_items(path, items, N) == RET2_OK);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	CHECK(replay_digest(array_read, &in, 0, N, a) == 0);
	CHECK(replay_digest(ret2_file_read, file, 0, N, b) == 0);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	CHECK(replay_digest(array_read, &in, RET2_STABLE, N, b) == 0);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	CHECK(replay_digest(ret2_file_read, file, RET2_STABLE, N, b) == 0);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	ret2_file_close(file);
	free(path);
	return 0;
}

static int
test_v2_files(const char *dir)
{
	static const item seven[] = {{10, "a", 1}, {10, "b", 1}, {20, "c", 1}};
	static const item three[] = {{10, "d", 1}, {20, "e", 1}};
	static const char want[] =
	    "809e6fdf3f5c53e46faeb271d360e1ff8a6dd2bf1a5dd7beae341db3bacb3e57";
	char *p7 = join_path(dir, "v2-7");
	char *p3 = join_path(dir, "v2-3");
	ret2_file *f7, *f3;
	int order;

	CHECK(p7 != NULL && p3 != NULL);
	CHECK(write_items(p7, seven, 3) == RET2_OK);
	CHECK(write_items(p3, three, 2) == RET2_OK);
	CHECK(ret2_file_open(&f7, p7) == RET2_OK);
	CHECK(ret2_file_open(&f3, p3) == RET2_OK);
	for (order = 0; order < 2; order++) {
		ret2 *r = ret2_new();
		ret2_event event;
		int status, n = 0;

		CHECK(r != NULL);
		CHECK(ret2_input(r, order ? 3 : 7, ret2_file_read,
			  order ? f3 : f7, RET2_STABLE) == RET2_OK);
		CHECK(ret2_input(r, order ? 7 : 3, ret2_file_read,
			  order ? f7 : f3, RET2_STABLE) == RET2_OK);
		while ((status = ret2_next(r, &event)) == RET2_OK)
			n++;
		CHECK(status == RET2_END && n == 5);
		CHECK(digest_is(r, want));
		ret2_free(r);
	}
	ret2_file_close(f3);
	ret2_file_close(f7);
	free(p3);
	free(p7);
	return 0;
}

static int
test_fork_file(const char *dir)
{
	static const item items[] = {
	    {1, "a", 1}, {2, "bb", 2}, {2, "ccc", 3}, {5, "", 0}};
	enum { N = 4 };
	char *path = join_path(dir, "fork");
	ret2_file *file;
	ret2 *q, *r;
	ret2_event event;
	unsigned char a[32], b[32];
	size_t i;

	CHECK(path != NULL);
	CHECK(write_items(path, items, N) == RET2_OK);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 9, ret2_file_read, file, RET2_STABLE) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.len == 1 && memcmp(event.data, "a", 1) == 0);
	CHECK(ret2_fork(r, &q) == RET2_OK);
	for (i = 1; i < N; i++) {
		CHECK(ret2_next(r, &event) == RET2_OK);
		CHECK(event.t == items[i].t && event.len == items[i].len);
		if (event.len != 0)
			CHECK(
			    memcmp(event.data, items[i].data, event.len) == 0);
	}
	CHECK(ret2_next(r, &event) == RET2_END);
	for (i = 1; i < N; i++) {
		CHECK(ret2_next(q, &event) == RET2_OK);
		CHECK(event.t == items[i].t && event.len == items[i].len);
		if (event.len != 0)
			CHECK(
			    memcmp(event.data, items[i].data, event.len) == 0);
	}
	CHECK(ret2_next(q, &event) == RET2_END);
	ret2_digest(r, a);
	ret2_digest(q, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	ret2_free(q);
	ret2_free(r);
	ret2_file_close(file);
	free(path);
	return 0;
}

static int
test_stable_pointer(const char *dir)
{
	static const item items[] = {{1, "alpha", 5}, {2, "beta", 4}};
	char *path = join_path(dir, "stable");
	ret2_file *file;
	ret2 *q, *r;
	ret2_event event;
	const void *raw[2];
	size_t raw_len[2];
	int64_t t;
	size_t i;

	CHECK(path != NULL);
	CHECK(write_items(path, items, 2) == RET2_OK);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	for (i = 0; i < 2; i++) {
		CHECK(ret2_file_read(file, i, &t, &raw[i], &raw_len[i]) ==
		      RET2_OK);
		CHECK(raw_len[i] == items[i].len);
	}
	CHECK((const unsigned char *)raw[1] ==
	      (const unsigned char *)raw[0] + items[0].len);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, ret2_file_read, file, RET2_STABLE) == RET2_OK);
	CHECK(ret2_fork(r, &q) == RET2_OK);
	for (i = 0; i < 2; i++) {
		CHECK(ret2_next(r, &event) == RET2_OK);
		CHECK(event.data == raw[i] && event.len == raw_len[i]);
		CHECK(memcmp(event.data, items[i].data, event.len) == 0);
	}
	for (i = 0; i < 2; i++) {
		CHECK(ret2_next(q, &event) == RET2_OK);
		CHECK(event.data == raw[i]);
	}
	CHECK(memcmp(raw[0], items[0].data, items[0].len) == 0);
	ret2_free(q);
	ret2_free(r);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, ret2_file_read, file, 0) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.data != raw[0] && event.len == raw_len[0]);
	CHECK(memcmp(event.data, items[0].data, event.len) == 0);
	ret2_free(r);
	ret2_file_close(file);
	free(path);
	return 0;
}

static int
open_fails(const char *path)
{
	ret2_file *file = NULL;
	int status = ret2_file_open(&file, path);

	if (status == RET2_OK) {
		ret2_file_close(file);
		return 0;
	}
	return status == RET2_EREAD;
}

static void
build_header(unsigned char *b, uint64_t count, uint64_t index)
{
	memset(b, 0, 32);
	memcpy(b, "ret2inp", 8);
	put32(b + 8, 1);
	put32(b + 12, 0);
	put64(b + 16, count);
	put64(b + 24, index);
}

static int
bad_header_cases(
    const char *path, unsigned char *buf, const unsigned char *base, size_t len)
{
	static const uint32_t versions[] = {0, 2, UINT32_MAX};
	size_t i;

	for (i = 0; i < 8; i++) {
		memcpy(buf, base, len);
		buf[i] ^= 0x5a;
		if (write_bytes(path, buf, len) != 0 || !open_fails(path))
			return 0;
	}
	for (i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
		memcpy(buf, base, len);
		put32(buf + 8, versions[i]);
		if (write_bytes(path, buf, len) != 0 || !open_fails(path))
			return 0;
	}
	memcpy(buf, base, len);
	put32(buf + 12, 1);
	return write_bytes(path, buf, len) == 0 && open_fails(path);
}

static int
test_bad_header(const char *dir, const unsigned char *base, size_t len)
{
	char *path = join_path(dir, "badhdr");
	unsigned char *buf;
	int ok;

	CHECK(path != NULL);
	CHECK(len > 32);
	buf = malloc(len);
	if (buf == NULL) {
		free(path);
		return fail(__LINE__, "malloc");
	}
	ok = bad_header_cases(path, buf, base, len);
	free(buf);
	free(path);
	CHECK(ok);
	return 0;
}

static int
test_truncations(const char *dir, const unsigned char *base, size_t len)
{
	char *path = join_path(dir, "trunc");
	size_t n;

	CHECK(path != NULL);
	for (n = 0; n < len; n++) {
		CHECK(write_bytes(path, base, n) == 0);
		CHECK(open_fails(path));
	}
	free(path);
	return 0;
}

static int
test_bad_header_fields(const char *dir)
{
	static const struct {
		uint64_t count, index;
		size_t size;
	} bad[] = {{UINT64_MAX, 32, 32}, {1, 0, 56}, {1, 31, 56},
	    {1, UINT64_MAX, 56}, {1, 32, 55}, {1, 32, 57}, {2, 32, 56},
	    {0, 32, 56}};
	unsigned char buf[64];
	char *path = join_path(dir, "badfield");
	size_t i;

	CHECK(path != NULL);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		memset(buf, 0, sizeof(buf));
		build_header(buf, bad[i].count, bad[i].index);
		CHECK(bad[i].size <= sizeof(buf));
		CHECK(write_bytes(path, buf, bad[i].size) == 0);
		CHECK(open_fails(path));
	}
	free(path);
	return 0;
}

static int
make_index_file(const char *path, uint64_t offset, uint64_t length)
{
	unsigned char b[64];
	size_t i;

	memset(b, 0, sizeof(b));
	build_header(b, 1, 40);
	for (i = 32; i < 40; i++)
		b[i] = (unsigned char)i;
	put64(b + 40, 7);
	put64(b + 48, offset);
	put64(b + 56, length);
	return write_bytes(path, b, sizeof(b));
}

static int
test_bad_entry_bounds(const char *dir)
{
	static const struct {
		uint64_t offset, length;
	} bad[] = {{0, 1}, {16, 1}, {31, 2}, {32, 9}, {36, 6}, {39, 2}, {40, 1},
	    {41, 0}, {UINT64_MAX, 1}, {32, UINT64_MAX}, {40, UINT64_MAX - 10}};
	char *path = join_path(dir, "bounds");
	ret2_file *file;
	int64_t t;
	const void *data;
	size_t len, i;

	CHECK(path != NULL);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(make_index_file(path, bad[i].offset, bad[i].length) == 0);
		CHECK(ret2_file_open(&file, path) == RET2_OK);
		CHECK(ret2_file_count(file) == 1);
		CHECK(ret2_file_read(file, 0, &t, &data, &len) == RET2_EREAD);
		ret2_file_close(file);
	}
	CHECK(make_index_file(path, 32, 8) == 0);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	CHECK(ret2_file_read(file, 0, &t, &data, &len) == RET2_OK);
	CHECK(t == 7 && len == 8);
	CHECK(memcmp(data, "\x20\x21\x22\x23\x24\x25\x26\x27", 8) == 0);
	ret2_file_close(file);
	CHECK(make_index_file(path, 40, 0) == 0);
	CHECK(ret2_file_open(&file, path) == RET2_OK);
	CHECK(ret2_file_read(file, 0, &t, &data, &len) == RET2_OK);
	CHECK(t == 7 && len == 0);
	CHECK(ret2_file_read(file, 1, &t, &data, &len) == RET2_END);
	CHECK(ret2_file_read(file, UINT64_MAX, &t, &data, &len) == RET2_END);
	ret2_file_close(file);
	free(path);
	return 0;
}

static int
test_corruption(const char *dir)
{
	static const item base_items[] = {
	    {1, "ab", 2}, {2, "", 0}, {3, "xyz", 3}};
	char *base_path = join_path(dir, "base");
	unsigned char *base = NULL;
	size_t len;
	ret2_file *file;
	int rc = 0;

	if (base_path == NULL)
		return fail(__LINE__, "join_path");
	if (write_items(base_path, base_items, 3) != RET2_OK ||
	    read_file(base_path, &base, &len) != 0) {
		rc = fail(__LINE__, "base fixture");
		goto out;
	}
	if (ret2_file_open(&file, base_path) != RET2_OK) {
		rc = fail(__LINE__, "open base fixture");
		goto out;
	}
	ret2_file_close(file);
	if (test_bad_header(dir, base, len) != 0)
		rc = 1;
	if (test_truncations(dir, base, len) != 0)
		rc = 1;
	if (test_bad_header_fields(dir) != 0)
		rc = 1;
	if (test_bad_entry_bounds(dir) != 0)
		rc = 1;
out:
	free(base);
	free(base_path);
	return rc;
}

static void
remove_tree(const char *dir)
{
	DIR *d = opendir(dir);
	const struct dirent *e;

	if (d == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		char *p;

		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		p = join_path(dir, e->d_name);
		if (p == NULL)
			continue;
		if (unlink(p) != 0)
			rmdir(p);
		free(p);
	}
	closedir(d);
	rmdir(dir);
}

int
main(void)
{
	char *dir = temp_dir();
	int rc = 0;

	if (dir == NULL)
		return fail(__LINE__, "temp_dir");
	if (test_writer_empty(dir) != 0)
		rc = 1;
	if (test_writer_entries(dir) != 0)
		rc = 1;
	if (test_writer_failure(dir) != 0)
		rc = 1;
	if (test_roundtrip_cases(dir) != 0)
		rc = 1;
	if (test_random(dir) != 0)
		rc = 1;
	if (test_digest_parity(dir) != 0)
		rc = 1;
	if (test_v2_files(dir) != 0)
		rc = 1;
	if (test_fork_file(dir) != 0)
		rc = 1;
	if (test_stable_pointer(dir) != 0)
		rc = 1;
	if (test_corruption(dir) != 0)
		rc = 1;
	remove_tree(dir);
	free(dir);
	if (rc == 0)
		puts("io ok");
	return rc;
}
