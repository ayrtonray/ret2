#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ret2.h"

typedef struct {
	int64_t t;
	const void *data;
	size_t len;
} item;

typedef struct {
	const item *items;
	size_t n;
	int fail;
} input;

typedef struct {
	int calls;
} huge_input;

/* Open inputs: may return AGAIN with a bound, and become available later. */
typedef struct {
	int64_t t;
	const void *data;
	size_t len;
	int ready;
} delayed_item;

typedef struct {
	const delayed_item *items;
	size_t n;
	int64_t bound;
} delayed_input;

typedef struct {
	int64_t t;
	uint32_t round, src;
	uint64_t seq;
	const void *data;
	size_t len;
} expected;

#define CHECK(...)                                                             \
	do {                                                                   \
		if (!(__VA_ARGS__))                                            \
			return fail(__LINE__, #__VA_ARGS__);                   \
	} while (0)

static int
fail(int line, const char *condition)
{
	fprintf(stderr, "test.c:%d: check failed: %s\n", line, condition);
	return 1;
}

static void
set_bound(delayed_input *in, int64_t bound)
{
	in->bound = bound;
}

static void
release(delayed_item *it, delayed_input *in, int64_t bound)
{
	it->ready = 1;
	in->bound = bound;
}

static int
array_read(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	input *in = ctx;
	const item *it;

	if (seq >= in->n)
		return in->fail ? RET2_EREAD : RET2_END;
	it = &in->items[(size_t)seq];
	*t = it->t;
	*data = it->data;
	*len = it->len;
	return RET2_OK;
}

static int
delayed_read(
    void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	delayed_input *in = ctx;
	const delayed_item *it;

	if (seq >= in->n)
		return RET2_END;
	it = &in->items[(size_t)seq];
	if (!it->ready) {
		*t = in->bound;
		return RET2_AGAIN;
	}
	*t = it->t;
	*data = it->data;
	*len = it->len;
	return RET2_OK;
}

static int
always_fail(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	(void)ctx;
	(void)seq;
	(void)t;
	(void)data;
	(void)len;
	return RET2_EREAD;
}

static int
huge_read(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	huge_input *in = ctx;

	in->calls++;
	if (seq != 0)
		return RET2_END;
	*t = 7;
	*data = "";
	*len = SIZE_MAX;
	return RET2_OK;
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
event_is(const ret2_event *got, const expected *e)
{
	if (got->t != e->t || got->round != e->round || got->src != e->src ||
	    got->seq != e->seq || got->len != e->len ||
	    (e->len != 0 && memcmp(got->data, e->data, e->len) != 0)) {
		fprintf(stderr, "event: got (%" PRId64 ",%u,%u,%" PRIu64 ")\n",
		    got->t, got->round, got->src, got->seq);
		return 0;
	}
	return 1;
}

static int
next_is(ret2 *r, const expected *e)
{
	ret2_event got;
	int status;

	status = ret2_next(r, &got);
	if (status != RET2_OK)
		return fail(__LINE__, ret2_strerror(status));
	return event_is(&got, e);
}

static int
next_are(ret2 *r, const expected *events, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		CHECK(next_is(r, &events[i]));
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_END);
	return 0;
}

static int
test_empty(void)
{
	ret2 *r = ret2_new();
	ret2_event event;

	CHECK(r != NULL);
	CHECK(ret2_next(r, &event) == RET2_END);
	CHECK(digest_is(r, "abf2f88fa77f4c8cb20a2a36003fc91251c70d5db07283e3fc9"
			   "a36d035b99380"));
	CHECK(ret2_put(r, 4, 8, "x", 1) == RET2_OK);
	CHECK(next_is(r, &(expected){4, 0, 8, 0, "x", 1}));
	ret2_free(r);
	return 0;
}

static int
run_ties(int reverse, char digest[65])
{
	static const item seven[] = {
	    {10, "\x61", 1}, {10, "\x62", 1}, {20, "\x63", 1}};
	static const item three[] = {{10, "\x64", 1}, {20, "\x65", 1}};
	static const expected events[] = {{10, 0, 3, 0, "\x64", 1},
	    {10, 0, 7, 0, "\x61", 1}, {10, 0, 7, 1, "\x62", 1},
	    {20, 0, 3, 1, "\x65", 1}, {20, 0, 7, 2, "\x63", 1}};
	static const char want[] =
	    "809e6fdf3f5c53e46faeb271d360e1ff8a6dd2bf1a5dd7beae341db3bacb3e57";
	input in7 = {seven, 3, 0}, in3 = {three, 2, 0};
	unsigned char raw[32];
	ret2 *r = ret2_new();
	char *p;
	size_t i;

	CHECK(r != NULL);
	CHECK(ret2_input(r, reverse ? 3 : 7, array_read, reverse ? &in3 : &in7,
		  0) == RET2_OK);
	CHECK(ret2_input(r, reverse ? 7 : 3, array_read, reverse ? &in7 : &in3,
		  0) == RET2_OK);
	CHECK(next_are(r, events, 5) == 0);
	CHECK(digest_is(r, want));
	ret2_digest(r, raw);
	for (i = 0; i < 32; i++) {
		CHECK(snprintf(digest + 2 * i, 3, "%02x", raw[i]) == 2);
	}
	p = digest + 64;
	*p = '\0';
	ret2_free(r);
	return 0;
}

static int
test_ties(void)
{
	char a[65], b[65];

	CHECK(run_ties(0, a) == 0);
	CHECK(run_ties(1, b) == 0);
	CHECK(strcmp(a, b) == 0);
	return 0;
}

static int
test_rounds(void)
{
	static const item items[] = {
	    {1, "\x01", 1}, {1, "\x02", 1}, {2, "\x03", 1}};
	static const expected events[] = {{1, 0, 5, 0, "\x01", 1},
	    {1, 0, 5, 1, "\x02", 1}, {1, 1, 2, 0, "\x01", 1},
	    {1, 1, 2, 1, "\x02", 1}, {1, 2, 1, 0, "\x01", 1},
	    {1, 2, 1, 1, "\x02", 1}, {2, 0, 5, 2, "\x03", 1},
	    {2, 0, 9, 0, "\x01", 1}, {2, 0, 9, 1, "\x02", 1},
	    {2, 1, 2, 2, "\x03", 1}, {2, 2, 1, 2, "\x03", 1},
	    {3, 0, 9, 2, "\x03", 1}};
	input in = {items, 3, 0};
	ret2_event event;
	ret2 *r = ret2_new();
	size_t n = 0;
	int status;

	CHECK(r != NULL);
	CHECK(ret2_input(r, 5, array_read, &in, 0) == RET2_OK);
	while ((status = ret2_next(r, &event)) == RET2_OK) {
		CHECK(n < 12);
		CHECK(event_is(&event, &events[n]));
		if (event.src == 5) {
			CHECK(ret2_put(r, event.t, 2, event.data, event.len) ==
			      RET2_OK);
		} else if (event.round == 1) {
			CHECK(ret2_put(r, event.t, 1, event.data, event.len) ==
			      RET2_OK);
			CHECK(ret2_put(r, event.t + 1, 9, event.data,
				  event.len) == RET2_OK);
		}
		n++;
	}
	CHECK(status == RET2_END && n == 12);
	CHECK(digest_is(r, "806a35ccee18c0f2ebdb57cf41d01442e3b4bbcafc0120f7e3b"
			   "4bce73e7661eb"));
	ret2_free(r);
	return 0;
}

static int
test_extremes(void)
{
	static const expected events[] = {{INT64_MIN, 0, 0, 1, "\x00\xff", 2},
	    {-1, 0, 0, 2, NULL, 0}, {0, 0, 0, 0, NULL, 0},
	    {INT64_MAX, 0, UINT32_MAX, 0, NULL, 0}};
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_put(r, INT64_MAX, UINT32_MAX, NULL, 0) == RET2_OK);
	CHECK(ret2_put(r, 0, 0, NULL, 0) == RET2_OK);
	CHECK(ret2_put(r, INT64_MIN, 0, "\x00\xff", 2) == RET2_OK);
	CHECK(ret2_put(r, -1, 0, NULL, 0) == RET2_OK);
	CHECK(next_are(r, events, 4) == 0);
	CHECK(digest_is(r, "af2c342975fd5c5732708eb0d8d4b752c5bc27e7dffde8d2677"
			   "a4fb46fd4175c"));
	ret2_free(r);
	return 0;
}

static int
test_errors(void)
{
	static const item items[] = {{5, NULL, 0}, {4, NULL, 0}};
	input in = {items, 2, 0}, other = {NULL, 0, 0};
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, array_read, &other, 2) == RET2_EINVALID);
	CHECK(ret2_input(r, 4, array_read, &other, ~0U) == RET2_EINVALID);
	CHECK(ret2_input(r, 1, array_read, &in, 0) == RET2_OK);
	CHECK(ret2_input(r, 1, array_read, &in, 0) == RET2_ESRC);
	CHECK(ret2_put(r, 0, 1, NULL, 0) == RET2_ESRC);
	CHECK(ret2_put(r, 0, 2, NULL, 0) == RET2_OK);
	CHECK(ret2_input(r, 2, array_read, &other, 0) == RET2_ESRC);
	CHECK(next_is(r, &(expected){0, 0, 2, 0, NULL, 0}));
	CHECK(ret2_input(r, 3, array_read, &other, 0) == RET2_ESTATE);
	CHECK(next_is(r, &(expected){5, 0, 1, 0, NULL, 0}));
	CHECK(ret2_put(r, 4, 2, NULL, 0) == RET2_EPAST);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EORDER);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EORDER);
	ret2_free(r);
	return 0;
}

static int
test_read_failure(void)
{
	static const item good[] = {{1, "a", 1}};
	input later = {good, 1, 1}, absent = {NULL, 0, 1};
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_put(r, -10, 8, "e", 1) == RET2_OK);
	CHECK(ret2_input(r, 1, array_read, &absent, 0) == RET2_OK);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EREAD);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EREAD);
	ret2_free(r);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_put(r, 10, 8, "e", 1) == RET2_OK);
	CHECK(ret2_input(r, 1, array_read, &later, 0) == RET2_OK);
	CHECK(next_is(r, &(expected){1, 0, 1, 0, "a", 1}));
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EREAD);
	ret2_free(r);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 9, always_fail, NULL, 0) == RET2_OK);
	CHECK(ret2_input(r, 2, always_fail, NULL, 0) == RET2_OK);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EREAD);
	ret2_free(r);
	return 0;
}

static int
test_lowest_src_error(void)
{
	static const item low[] = {{1, "x", 1}};
	static const item high[] = {{1, "a", 1}, {0, "b", 1}};
	input low_in = {low, 1, 1}, high_in = {high, 2, 0};
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 5, array_read, &high_in, 0) == RET2_OK);
	CHECK(ret2_input(r, 2, array_read, &low_in, 0) == RET2_OK);
	CHECK(next_is(r, &(expected){1, 0, 2, 0, "x", 1}));
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EREAD);
	ret2_free(r);
	return 0;
}

static int
test_causality(void)
{
	static const item base[] = {
	    {1, "\x01", 1}, {1, "\x02", 1}, {2, "\x03", 1}};
	static const item alt[] = {
	    {1, "\x01", 1}, {1, "\x02", 1}, {2, "\x09", 1}};
	input a = {base, 3, 0}, b = {alt, 3, 0};
	ret2 *r = ret2_new(), *s = ret2_new();
	unsigned char da[32], db[32];
	int i;

	CHECK(r != NULL && s != NULL);
	CHECK(ret2_input(r, 5, array_read, &a, 0) == RET2_OK);
	CHECK(ret2_input(s, 5, array_read, &b, 0) == RET2_OK);
	for (i = 0; i < 2; i++) {
		CHECK(next_is(r, &(expected){1, 0, 5, (uint64_t)i,
				     i == 0 ? "\x01" : "\x02", 1}));
		CHECK(next_is(s, &(expected){1, 0, 5, (uint64_t)i,
				     i == 0 ? "\x01" : "\x02", 1}));
	}
	ret2_digest(r, da);
	ret2_digest(s, db);
	CHECK(memcmp(da, db, sizeof(da)) == 0);
	ret2_free(r);
	ret2_free(s);
	return 0;
}

static int
test_enomem_rollback(void)
{
	huge_input h = {0};
	ret2 *forked = NULL, *r = ret2_new();
	ret2_event event;
	unsigned char before[32], after[32];
	int status;

	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, huge_read, &h, 0) == RET2_OK);
	CHECK(ret2_put(r, 3, 2, "ok", 2) == RET2_OK);
	ret2_digest(r, before);
	status = ret2_next(r, &event);
	CHECK(status == RET2_ENOMEM);
	CHECK(h.calls == 1);
	ret2_digest(r, after);
	CHECK(memcmp(before, after, sizeof(before)) == 0);
	CHECK(ret2_fork(r, &forked) == RET2_OK);
	status = ret2_next(r, &event);
	CHECK(status == RET2_ENOMEM);
	CHECK(h.calls == 2);
	ret2_free(forked);
	ret2_free(r);
	return 0;
}

static int
test_input_fork(void)
{
	static const item items[] = {{1, "a", 1}, {4, "b", 1}, {7, "c", 1}};
	input in = {items, 3, 0};
	ret2 *q, *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 3, array_read, &in, 0) == RET2_OK);
	CHECK(next_is(r, &(expected){1, 0, 3, 0, "a", 1}));
	CHECK(ret2_fork(r, &q) == RET2_OK);
	CHECK(next_is(r, &(expected){4, 0, 3, 1, "b", 1}));
	CHECK(next_is(q, &(expected){4, 0, 3, 1, "b", 1}));
	CHECK(next_is(r, &(expected){7, 0, 3, 2, "c", 1}));
	CHECK(next_is(q, &(expected){7, 0, 3, 2, "c", 1}));
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_END);
	CHECK(ret2_next(q, &(ret2_event){0}) == RET2_END);
	ret2_free(q);
	ret2_free(r);
	return 0;
}

static int
test_fork(void)
{
	ret2 *q, *r = ret2_new();
	char payload[] = "copy";

	CHECK(r != NULL);
	CHECK(ret2_put(r, 10, 4, payload, 4) == RET2_OK);
	payload[0] = 'X';
	CHECK(payload[0] == 'X');
	CHECK(next_is(r, &(expected){10, 0, 4, 0, "copy", 4}));
	CHECK(ret2_put(r, 10, 3, "c", 1) == RET2_OK);
	CHECK(ret2_fork(r, &q) == RET2_OK);
	CHECK(next_is(r, &(expected){10, 1, 3, 0, "c", 1}));
	CHECK(next_is(q, &(expected){10, 1, 3, 0, "c", 1}));
	CHECK(ret2_put(r, 10, 1, "d", 1) == RET2_OK);
	CHECK(ret2_next(q, &(ret2_event){0}) == RET2_END);
	CHECK(next_is(r, &(expected){10, 2, 1, 0, "d", 1}));
	CHECK(ret2_put(q, 10, 1, "d", 1) == RET2_OK);
	CHECK(next_is(q, &(expected){10, 2, 1, 0, "d", 1}));
	{
		unsigned char a[32], b[32];

		ret2_digest(r, a);
		ret2_digest(q, b);
		CHECK(memcmp(a, b, sizeof(a)) == 0);
	}
	ret2_free(q);
	ret2_free(r);
	return 0;
}

static int
test_stable(void)
{
	static const unsigned char payload[] = "stable";
	static const item items[] = {{1, payload, sizeof(payload) - 1},
	    {2, payload, sizeof(payload) - 1}};
	input in = {items, 2, 0};
	ret2_event event;
	ret2 *q, *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, array_read, &in, RET2_STABLE) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.data == payload);
	CHECK(event.len == sizeof(payload) - 1);
	CHECK(ret2_fork(r, &q) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.data == payload);
	CHECK(ret2_next(q, &event) == RET2_OK);
	CHECK(event.data == payload);
	ret2_free(q);
	ret2_free(r);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, array_read, &in, 0) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.data != payload);
	CHECK(event.len == sizeof(payload) - 1);
	CHECK(memcmp(event.data, payload, event.len) == 0);
	ret2_free(r);
	return 0;
}

static int
pending_end(const ret2 *r, int64_t *t)
{
	(void)t;
	return ret2_pending(r, t) == RET2_END;
}

static int
test_again_bounds(void)
{
	static const item items[] = {{10, "late", 4}, {25, "end", 3}};
	delayed_item d[2] = {{10, "late", 4, 0}, {25, "end", 3, 0}};
	delayed_input din = {d, 2, 8};
	input in = {items, 2, 0};
	ret2_event event;
	int64_t t = 0;
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, delayed_read, &din, 0) == RET2_OK);
	CHECK(ret2_put(r, 10, 7, "x", 1) == RET2_OK);
	CHECK(ret2_pending(r, &t) == RET2_OK && t == 10);
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	CHECK(ret2_pending(r, &t) == RET2_OK && t == 10);
	release(&d[0], &din, 8);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.t == 10 && event.src == 4);
	set_bound(&din, 25);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.t == 10 && event.src == 7);
	CHECK(pending_end(r, &t));
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	CHECK(pending_end(r, &t));
	release(&d[1], &din, 26);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 4);
	CHECK(event.t == 25 && event.src == 4);
	CHECK(pending_end(r, &t));
	CHECK(ret2_next(r, &event) == RET2_END);
	ret2_free(r);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, array_read, &in, 0) == RET2_OK);
	CHECK(pending_end(r, &t));
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.t == 10 && event.src == 1);
	CHECK(ret2_next(r, &event) == RET2_OK);
	CHECK(event.t == 25 && event.src == 1);
	CHECK(pending_end(r, &t));
	CHECK(ret2_next(r, &event) == RET2_END);
	ret2_free(r);
	return 0;
}

static int
test_again_errors(void)
{
	delayed_item bad[1] = {{10, "x", 1, 0}};
	delayed_item early[1] = {{9, "x", 1, 0}};
	delayed_input d1 = {bad, 1, 10};
	delayed_input d2 = {early, 1, 10};
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, delayed_read, &d1, 0) == RET2_OK);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_AGAIN);
	d1.bound = 9;
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EORDER);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EORDER);
	ret2_free(r);
	r = ret2_new();
	CHECK(r != NULL);
	CHECK(ret2_input(r, 4, delayed_read, &d2, 0) == RET2_OK);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_AGAIN);
	release(&early[0], &d2, 10);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EORDER);
	CHECK(ret2_next(r, &(ret2_event){0}) == RET2_EORDER);
	ret2_free(r);
	return 0;
}

static int
test_bounds_and_reaction(void)
{
	delayed_item d1[2] = {{5, "x", 1, 1}, {8, "y", 1, 0}};
	delayed_item d2[1] = {{7, "r", 1, 1}};
	delayed_input din1 = {d1, 2, 8};
	delayed_input din2 = {d2, 1, INT64_MAX};
	ret2_event event;
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, delayed_read, &din1, RET2_STABLE) == RET2_OK);
	CHECK(ret2_input(r, 2, delayed_read, &din2, RET2_STABLE) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 1);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 2);
	CHECK(event.t == 7);
	CHECK(ret2_put(r, 7, 3, "q", 1) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 3);
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	release(&d1[1], &din1, 9);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 1);
	CHECK(event.t == 8);
	CHECK(ret2_next(r, &event) == RET2_END);
	ret2_free(r);
	return 0;
}

static int
test_bounds_immutable(void)
{
	delayed_item d[2] = {{1, "a", 1, 1}, {2, "b", 1, 0}};
	delayed_input din = {d, 2, 5};
	ret2_event event;
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, delayed_read, &din, 0) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 1);
	CHECK(memcmp(event.data, "a", 1) == 0);
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	CHECK(ret2_pending(r, &(int64_t){0}) == RET2_END);
	set_bound(&din, 4);
	CHECK(ret2_next(r, &event) == RET2_EORDER);
	CHECK(ret2_next(r, &event) == RET2_EORDER);
	ret2_free(r);
	return 0;
}

static int
test_pending_inputs_hidden(void)
{
	static const item items[] = {{5, NULL, 0}};
	input in = {items, 1, 0};
	delayed_item d[1] = {{4, NULL, 0, 0}};
	delayed_input din = {d, 1, 10};
	int64_t t = 0;
	ret2_event event;
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, delayed_read, &din, 0) == RET2_OK);
	CHECK(ret2_input(r, 2, array_read, &in, 0) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 2);
	CHECK(din.bound == 10);
	CHECK(ret2_pending(r, &t) == RET2_END && t == 0);
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	CHECK(ret2_pending(r, &t) == RET2_END && t == 0);
	ret2_free(r);
	return 0;
}

static int
echo_step(ret2 *r, const ret2_event *e)
{
	unsigned char d = e->len ? ((const unsigned char *)e->data)[0] : 0;
	unsigned char payload;

	if (e->round < 3 && e->len != 0 && d % 3 == 0) {
		payload = (unsigned char)((d * 7 + 1) % 256);
		CHECK(ret2_put(r, e->t, 100, &payload, 1) == RET2_OK);
	}
	if (e->len != 0 && d % 4 == 1 && e->t < 20) {
		payload = (unsigned char)(d / 2);
		CHECK(ret2_put(r, e->t + d % 3, 50, &payload, 1) == RET2_OK);
	}
	return 0;
}

static uint64_t
rng_next(uint64_t *state)
{
	*state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
	return *state;
}

static void
make_case(uint64_t *state, delayed_item items[8][16], delayed_input ins[8],
    size_t sizes[8])
{
	size_t i, j;

	for (i = 0; i < 8; i++) {
		int64_t last = -5;

		sizes[i] = i < 3 ? (size_t)(rng_next(state) % 10) : 0;
		ins[i].items = items[i];
		ins[i].n = sizes[i];
		ins[i].bound = INT64_MAX;
		for (j = 0; j < sizes[i]; j++) {
			int64_t t = (int64_t)(rng_next(state) % 15) - 5;

			if (t < last)
				t = last;
			last = t;
			items[i][j].t = t;
			items[i][j].data =
			    (const unsigned char *)"0123456789abcdef" +
			    (rng_next(state) % 12);
			items[i][j].len = 1 + (size_t)(rng_next(state) % 3);
			items[i][j].ready = 0;
		}
	}
}

static int
step_replay(ret2 *r)
{
	ret2_event event;
	int status;

	while ((status = ret2_next(r, &event)) == RET2_OK) {
		if (echo_step(r, &event) != 0)
			return 1;
	}
	return status == RET2_END ? 0 : 1;
}

static int
run_all(delayed_item items[8][16], delayed_input ins[8], const size_t sizes[8],
    size_t count, unsigned char digest[32])
{
	ret2 *r = ret2_new();
	size_t i, j;

	CHECK(r != NULL);
	for (i = 0; i < count; i++) {
		ins[i].items = items[i];
		ins[i].n = sizes[i];
		ins[i].bound = INT64_MAX;
		for (j = 0; j < sizes[i]; j++)
			items[i][j].ready = 1;
		CHECK(ret2_input(r, (uint32_t)i, delayed_read, &ins[i], 0) ==
		      RET2_OK);
	}
	CHECK(step_replay(r) == 0);
	ret2_digest(r, digest);
	ret2_free(r);
	return 0;
}

static void
release_next(delayed_item items[8][16], delayed_input ins[8],
    const size_t sizes[8], uint64_t *state)
{
	size_t s = (size_t)(rng_next(state) % 8), k, j;

	for (k = 0; k < 8; k++) {
		size_t p = (s + k) % 8;

		for (j = 0; j < sizes[p]; j++) {
			int64_t t;

			if (items[p][j].ready)
				continue;
			t = items[p][j].t;
			while (j < sizes[p] && items[p][j].t == t) {
				items[p][j].ready = 1;
				j++;
			}
			{
				int64_t lo = ins[p].bound;
				int64_t hi =
				    j < sizes[p] ? items[p][j].t : INT64_MAX;
				uint64_t span = (uint64_t)(hi - lo);

				ins[p].bound =
				    span == 0 ? lo
				              : lo + (int64_t)(rng_next(state) %
							       (span + 1));
			}
			return;
		}
	}
}

static int
run_delayed(delayed_item items[8][16], delayed_input ins[8],
    const size_t sizes[8], uint64_t *state, unsigned char digest[32])
{
	ret2 *r = ret2_new();
	ret2_event event;
	size_t i;
	int status, steps = 0;

	CHECK(r != NULL);
	for (i = 0; i < 8; i++) {
		ins[i].bound = sizes[i] ? items[i][0].t : INT64_MAX;
		CHECK(ret2_input(r, (uint32_t)i, delayed_read, &ins[i], 0) ==
		      RET2_OK);
	}
	do {
		status = ret2_next(r, &event);
		if (status == RET2_OK)
			CHECK(echo_step(r, &event) == 0);
		else if (status == RET2_AGAIN)
			release_next(items, ins, sizes, state);
		CHECK(++steps < 10000);
	} while (status != RET2_END);
	ret2_digest(r, digest);
	ret2_free(r);
	return 0;
}

static int
test_arrival_independence(void)
{
	delayed_item items[8][16];
	delayed_input ins[8];
	size_t sizes[8];
	uint64_t state = 123456789ULL;
	int c;

	for (c = 0; c < 3000; c++) {
		unsigned char got[32], want[32];

		make_case(&state, items, ins, sizes);
		CHECK(run_all(items, ins, sizes, 8, got) == 0);
		CHECK(run_delayed(items, ins, sizes, &state, want) == 0);
		CHECK(memcmp(got, want, sizeof(got)) == 0);
	}
	return 0;
}

static int
test_arrival_same_tick(void)
{
	delayed_item items[3][2] = {{{1, "a", 1, 1}, {5, "b", 1, 1}},
	    {{1, "c", 1, 1}, {5, "d", 1, 1}}, {{2, "e", 1, 0}, {3, "f", 1, 0}}};
	delayed_input ins[3] = {{items[0], 2, INT64_MAX},
	    {items[1], 2, INT64_MAX}, {items[2], 2, 2}};
	ret2_event event;
	int64_t t = 0;
	ret2 *r = ret2_new();

	CHECK(r != NULL);
	CHECK(ret2_input(r, 1, delayed_read, &ins[0], 0) == RET2_OK);
	CHECK(ret2_input(r, 2, delayed_read, &ins[1], 0) == RET2_OK);
	CHECK(ret2_input(r, 3, delayed_read, &ins[2], 0) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 1);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 1);
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	CHECK(pending_end(r, &t));
	release(&items[2][0], &ins[2], 3);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 2);
	CHECK(ret2_put(r, 2, 9, "r", 1) == RET2_OK);
	CHECK(ret2_next(r, &event) == RET2_OK && event.src == 9);
	CHECK(ret2_next(r, &event) == RET2_AGAIN);
	CHECK(pending_end(r, &t));
	release(&items[2][1], &ins[2], INT64_MAX);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 3);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 5);
	CHECK(ret2_next(r, &event) == RET2_OK && event.t == 5);
	CHECK(ret2_next(r, &event) == RET2_END);
	ret2_free(r);
	return 0;
}

static int
test_strings(void)
{
	int i;

	for (i = RET2_OK; i <= RET2_EINVALID; i++)
		CHECK(ret2_strerror(i) != NULL);
	CHECK(strcmp(ret2_strerror(-1), "unknown error") == 0);
	ret2_free(NULL);
	return 0;
}

int
main(void)
{
	CHECK(test_empty() == 0);
	CHECK(test_ties() == 0);
	CHECK(test_rounds() == 0);
	CHECK(test_extremes() == 0);
	CHECK(test_errors() == 0);
	CHECK(test_read_failure() == 0);
	CHECK(test_lowest_src_error() == 0);
	CHECK(test_causality() == 0);
	CHECK(test_enomem_rollback() == 0);
	CHECK(test_input_fork() == 0);
	CHECK(test_stable() == 0);
	CHECK(test_fork() == 0);
	CHECK(test_again_bounds() == 0);
	CHECK(test_again_errors() == 0);
	CHECK(test_bounds_and_reaction() == 0);
	CHECK(test_bounds_immutable() == 0);
	CHECK(test_pending_inputs_hidden() == 0);
	CHECK(test_arrival_independence() == 0);
	CHECK(test_arrival_same_tick() == 0);
	CHECK(test_strings() == 0);
	puts("ok");
	return 0;
}
