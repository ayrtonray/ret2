#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../live/ret2_live.h"
#include "../live/ret2_live_log.h"

#define SRC_NUM 1
#define SRC_ACT 2
#define SRC_TIMER 3
#define TICK_NS 100000000LL

static const uint32_t inputs[] = {SRC_NUM};
static const uint32_t actions[] = {SRC_ACT};

typedef struct {
	int64_t win[3];
	size_t len;
	int64_t sum;
	int bad;
} model;

typedef struct {
	int calls;
} actlog;

static void
put_i64(unsigned char p[8], int64_t x)
{
	live_put64(p, (uint64_t)x);
}

static int64_t
get_i64(const unsigned char *p)
{
	return (int64_t)live_get64(p);
}

static uint64_t
salt(const model *m)
{
	struct timespec ts;

	if (!m->bad)
		return 0;
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
put_payload(ret2 *r, int64_t t, uint32_t src, char tag, int64_t avg, uint64_t s)
{
	unsigned char p[13];
	int rc;

	p[0] = (unsigned char)tag;
	put_i64(p + 1, avg);
	live_put32(p + 9, (uint32_t)(s ^ (s >> 32)));
	rc = ret2_put(r, t, src, p, sizeof(p));
	return rc == RET2_OK ? RET2_OK : RET2_EREAD;
}

static int
parse_num(const ret2_event *e, int64_t *out)
{
	char buf[64];
	char *end;
	long long v;

	if (e->len == 0 || e->len >= sizeof(buf))
		return -1;
	memcpy(buf, e->data, e->len);
	buf[e->len] = '\0';
	errno = 0;
	v = strtoll(buf, &end, 10);
	if (errno != 0 || end != buf + e->len || v < -1000000000000LL ||
	    v > 1000000000000LL)
		return -1;
	*out = (int64_t)v;
	return 0;
}

static int
step_input(model *m, const ret2_event *e, ret2 *r)
{
	int64_t v, avg;
	uint64_t s;

	if (parse_num(e, &v) != 0)
		return RET2_EREAD;
	if (m->len < 3) {
		m->win[m->len++] = v;
		m->sum += v;
	} else {
		m->sum += v - m->win[0];
		m->win[0] = m->win[1];
		m->win[1] = m->win[2];
		m->win[2] = v;
	}
	avg = m->sum / (int64_t)m->len;
	s = salt(m);
	if (put_payload(r, e->t, SRC_ACT, 'A', avg, s) != RET2_OK)
		return RET2_EREAD;
	if (e->t > INT64_MAX - TICK_NS)
		return RET2_EROUND;
	return put_payload(r, e->t + TICK_NS, SRC_TIMER, 'T', avg, s);
}

static int
example_step(void *ctx, const ret2_event *e, ret2 *r)
{
	model *m = ctx;
	const unsigned char *p = e->data;

	if (e->src == SRC_NUM)
		return step_input(m, e, r);
	if (e->src == SRC_TIMER) {
		int64_t avg;
		uint32_t s32;

		if (e->len != 13)
			return RET2_EREAD;
		avg = get_i64(p + 1);
		s32 = live_get32(p + 9);
		return put_payload(r, e->t, SRC_ACT, 'T', avg, s32);
	}
	return RET2_OK;
}

static int
example_act(void *ctx, const ret2_event *e, int maybe_repeat)
{
	actlog *a = ctx;
	const unsigned char *p = e->data;
	size_t i;

	a->calls++;
	printf("action t=%" PRId64 " round=%" PRIu32 " src=%" PRIu32
	       " seq=%" PRIu64 " repeat=%d payload=",
	    e->t, e->round, e->src, e->seq, maybe_repeat);
	for (i = 0; i < e->len; i++)
		printf("%02x", p[i]);
	putchar('\n');
	return 0;
}

typedef struct {
	char tok[64];
	size_t n;
} tokbuf;

static int
flush_tok(ret2_live *live, tokbuf *tb)
{
	int rc;

	if (tb->n == 0)
		return RET2_OK;
	rc = ret2_live_feed(live, SRC_NUM, tb->tok, tb->n);
	tb->n = 0;
	return rc;
}

static int
consume(ret2_live *live, tokbuf *tb, const char *buf, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (buf[i] == ' ' || buf[i] == '\n' || buf[i] == '\t' ||
		    buf[i] == '\r') {
			int rc = flush_tok(live, tb);

			if (rc != RET2_OK)
				return rc;
		} else if (tb->n + 1 < sizeof(tb->tok)) {
			tb->tok[tb->n++] = buf[i];
		} else {
			return RET2_EINVALID;
		}
	}
	return RET2_OK;
}

static int
live_io(ret2_live *live, tokbuf *tb, int *stdin_open)
{
	char buf[256];
	ssize_t n;

	if (!*stdin_open)
		return RET2_OK;
	n = read(STDIN_FILENO, buf, sizeof(buf));
	if (n < 0) {
		if (errno == EINTR)
			return RET2_OK;
		return RET2_EREAD;
	}
	if (n == 0) {
		int rc = flush_tok(live, tb);

		*stdin_open = 0;
		return rc;
	}
	return consume(live, tb, buf, (size_t)n);
}

static int
live_step_poll(ret2_live *live, tokbuf *tb, int *stdin_open)
{
	struct pollfd pfd;
	int timeout = ret2_live_timeout(live);
	int prc;

	if (!*stdin_open) {
		prc = poll(NULL, 0, timeout < 0 ? -1 : timeout);
	} else {
		pfd.fd = STDIN_FILENO;
		pfd.events = POLLIN;
		pfd.revents = 0;
		prc = poll(&pfd, 1, timeout < 0 ? -1 : timeout);
	}
	if (prc < 0) {
		if (errno == EINTR)
			return RET2_OK;
		return RET2_EREAD;
	}
	if (*stdin_open && prc > 0 &&
	    (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
		int rc = live_io(live, tb, stdin_open);

		if (rc != RET2_OK)
			return rc;
	}
	return ret2_live_run(live);
}

static int
live_mode(const char *path, int bad, int fsync_flag)
{
	model m;
	actlog al;
	ret2_live *live = NULL;
	tokbuf tb;
	int rc, stdin_open = 1;
	unsigned flags = fsync_flag ? RET2_LIVE_FSYNC : 0;

	memset(&m, 0, sizeof(m));
	m.bad = bad;
	memset(&al, 0, sizeof(al));
	memset(&tb, 0, sizeof(tb));
	rc = ret2_live_open(&live, path, NULL, NULL, &m, example_step,
	    example_act, &al, inputs, 1, actions, 1, flags);
	if (rc != RET2_OK)
		return rc;
	while (stdin_open || ret2_live_timeout(live) >= 0) {
		rc = live_step_poll(live, &tb, &stdin_open);
		if (rc != RET2_OK)
			goto out;
	}
	rc = ret2_live_close(live);
	live = NULL;
	return rc;
out:
	if (live != NULL)
		ret2_live_close(live);
	return rc;
}

static int
verify_mode(const char *path, int bad)
{
	model m;
	int rc;

	memset(&m, 0, sizeof(m));
	m.bad = bad;
	rc = ret2_live_verify(path, example_step, &m, inputs, 1);
	if (rc == RET2_OK) {
		puts("verify ok");
		return 0;
	}
	fprintf(stderr, "verify: %s\n", ret2_strerror(rc));
	return 1;
}

typedef struct {
	int64_t t;
	unsigned char *data;
	size_t len;
} qitem;

typedef struct {
	qitem *item;
	size_t n, cap;
} replay_items;

static void
free_items(replay_items *r)
{
	size_t i;

	for (i = 0; i < r->n; i++)
		free(r->item[i].data);
	free(r->item);
}

static int
add_item(replay_items *r, int64_t t, const unsigned char *p, size_t len)
{
	qitem *q;

	if (r->n == r->cap) {
		size_t cap = r->cap ? r->cap * 2 : 8;

		if (cap > 100000)
			return RET2_ENOMEM;
		q = realloc(r->item, cap * sizeof(*q));
		if (q == NULL)
			return RET2_ENOMEM;
		r->item = q;
		r->cap = cap;
	}
	q = &r->item[r->n];
	q->t = t;
	q->len = len;
	q->data = len == 0 ? NULL : malloc(len);
	if (len != 0 && q->data == NULL)
		return RET2_ENOMEM;
	if (len != 0)
		memcpy(q->data, p, len);
	r->n++;
	return RET2_OK;
}

static int
load_input_records(const char *path, replay_items *out)
{
	unsigned char *buf;
	size_t len, good, off = LIVE_HEADER_SIZE;

	if (live_read_file(path, &buf, &len) != 0)
		return RET2_EREAD;
	if (live_validate_header(buf, len, &good) != 0) {
		free(buf);
		return RET2_EREAD;
	}
	memset(out, 0, sizeof(*out));
	while (off < good) {
		size_t rlen = live_get32(buf + off);

		if (buf[off + 4] == LIVE_REC_INPUT) {
			const unsigned char *p = buf + off + LIVE_REC_HEADER;
			uint64_t plen = live_get64(buf + off + 17);
			int64_t t = (int64_t)live_get64(buf + off + 5);
			int rc = add_item(out, t, p, (size_t)plen);

			if (rc != RET2_OK) {
				free(buf);
				free_items(out);
				return rc;
			}
		}
		off += rlen;
	}
	free(buf);
	return RET2_OK;
}

static int
replay_read(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	replay_items *items = ctx;

	if (seq >= items->n)
		return RET2_END;
	*t = items->item[seq].t;
	*data = items->item[seq].data;
	*len = items->item[seq].len;
	return RET2_OK;
}

static int
replay_walk(ret2 *r, model *m, uint64_t *count)
{
	ret2_event e;

	*count = 0;
	for (;;) {
		int rc = ret2_next(r, &e);
		if (rc == RET2_OK) {
			(*count)++;
			rc = example_step(m, &e, r);
			if (rc != RET2_OK)
				return rc;
			continue;
		}
		if (rc == RET2_AGAIN || rc == RET2_END)
			return RET2_OK;
		return rc;
	}
}

static int
last_checkpoint(const char *path, uint64_t *count, unsigned char digest[32])
{
	unsigned char *buf;
	size_t len, good, off = LIVE_HEADER_SIZE;
	int found = 0;

	if (live_read_file(path, &buf, &len) != 0)
		return RET2_EREAD;
	if (live_validate_header(buf, len, &good) != 0) {
		free(buf);
		return RET2_EREAD;
	}
	while (off < good) {
		size_t rlen = live_get32(buf + off);

		if (buf[off + 4] == LIVE_REC_CHECKPOINT) {
			const unsigned char *p = buf + off + LIVE_REC_HEADER;

			*count = live_get64(p);
			memcpy(digest, p + 8, 32);
			found = 1;
		}
		off += rlen;
	}
	free(buf);
	return found ? RET2_OK : RET2_EREAD;
}

static int
replay_mode(const char *path, int bad)
{
	replay_items items;
	model m;
	ret2 *r = NULL;
	unsigned char digest[32], want[32];
	char hex[65];
	uint64_t count = 0, want_count = 0;
	size_t i;
	int rc;

	rc = load_input_records(path, &items);
	if (rc != RET2_OK)
		return rc;
	memset(&m, 0, sizeof(m));
	m.bad = bad;
	r = ret2_new();
	if (r == NULL) {
		free_items(&items);
		return RET2_ENOMEM;
	}
	rc = ret2_input(r, SRC_NUM, replay_read, &items, 0);
	if (rc == RET2_OK)
		rc = replay_walk(r, &m, &count);
	ret2_digest(r, digest);
	if (rc == RET2_OK)
		rc = last_checkpoint(path, &want_count, want);
	if (rc == RET2_OK &&
	    (count != want_count || memcmp(digest, want, sizeof(digest)) != 0))
		rc = RET2_EREAD;
	for (i = 0; i < sizeof(digest); i++)
		snprintf(hex + i * 2, 3, "%02x", digest[i]);
	ret2_free(r);
	free_items(&items);
	if (rc != RET2_OK) {
		fprintf(stderr, "replay: %s\n", ret2_strerror(rc));
		return 1;
	}
	puts(hex);
	return 0;
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: live MODE LOG [--bad] [--fsync]\n"
	    "  live live LOG     read numbers from stdin, append live log\n"
	    "  live replay LOG   replay logged inputs, actions disabled\n"
	    "  live verify LOG   verify checkpoints against fresh replay\n");
}

int
main(int argc, char **argv)
{
	const char *mode, *path;
	int bad = 0, fsync_flag = 0, i;

	if (argc < 3) {
		usage();
		return 2;
	}
	mode = argv[1];
	path = argv[2];
	for (i = 3; i < argc; i++) {
		if (strcmp(argv[i], "--bad") == 0)
			bad = 1;
		else if (strcmp(argv[i], "--fsync") == 0)
			fsync_flag = 1;
		else {
			usage();
			return 2;
		}
	}
	if (strcmp(mode, "live") == 0)
		return live_mode(path, bad, fsync_flag);
	if (strcmp(mode, "replay") == 0)
		return replay_mode(path, bad);
	if (strcmp(mode, "verify") == 0)
		return verify_mode(path, bad);
	fprintf(stderr, "unknown mode: %s\n", mode);
	usage();
	return 2;
}
