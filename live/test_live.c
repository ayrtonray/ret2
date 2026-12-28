#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ret2_live.h"
#include "ret2_live_log.h"

#define CHECK(...)                                                             \
	do {                                                                   \
		if (!(__VA_ARGS__))                                            \
			return fail(__LINE__, #__VA_ARGS__);                   \
	} while (0)

#define BASE 1000000000LL
#define MS 1000000LL
#define TIMER (50 * MS)
#define MAXREC 128

static const uint32_t in_src[] = {1, 4};
static const uint32_t act_src[] = {2};

typedef struct {
	int64_t t;
	uint32_t round, src;
	uint64_t seq;
} key;

typedef struct {
	int64_t t;
	uint32_t round, src;
	uint64_t seq;
	int repeat;
} actcall;

typedef struct {
	key item[64];
	size_t n;
	int64_t sum, count;
	int timer, bad;
} model;

typedef struct {
	actcall item[64];
	size_t n;
} actlog;

typedef struct {
	int64_t now;
} fclock;

static int
fail(int line, const char *what)
{
	fprintf(stderr, "live/test_live.c:%d: check failed: %s\n", line, what);
	return 1;
}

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
bad_salt(const model *m)
{
	struct timespec ts;

	if (!m->bad)
		return 0;
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void
model_init(model *m, int timer, int bad)
{
	memset(m, 0, sizeof(*m));
	m->timer = timer;
	m->bad = bad;
}

static void
record_key(model *m, const ret2_event *e)
{
	key *k;

	if (m->n >= sizeof(m->item) / sizeof(m->item[0]))
		return;
	k = &m->item[m->n++];
	k->t = e->t;
	k->round = e->round;
	k->src = e->src;
	k->seq = e->seq;
}

static int
step_put(ret2 *r, int64_t t, uint32_t src, const unsigned char p[8])
{
	return ret2_put(r, t, src, p, 8) == RET2_OK ? RET2_OK : RET2_EREAD;
}

static int
step_input(model *m, const ret2_event *e, ret2 *r)
{
	unsigned char p[8];
	int64_t v;

	if (e->len != 8)
		return RET2_EREAD;
	v = get_i64(e->data);
	m->sum += v;
	m->count++;
	put_i64(p, m->sum ^ (int64_t)bad_salt(m));
	if (step_put(r, e->t, 2, p) != RET2_OK)
		return RET2_EREAD;
	if (m->timer) {
		if (e->t > INT64_MAX - TIMER)
			return RET2_EROUND;
		if (step_put(r, e->t + TIMER, 3, p) != RET2_OK)
			return RET2_EREAD;
	}
	return RET2_OK;
}

static int
test_step(void *ctx, const ret2_event *e, ret2 *r)
{
	model *m = ctx;

	record_key(m, e);
	if (e->src == 1 || e->src == 4)
		return step_input(m, e, r);
	if (e->src == 3) {
		if (e->len != 8)
			return RET2_EREAD;
		return step_put(r, e->t, 2, e->data);
	}
	return RET2_OK;
}

static int
test_act(void *ctx, const ret2_event *e, int repeat)
{
	actlog *a = ctx;
	actcall *c;

	if (a->n >= sizeof(a->item) / sizeof(a->item[0]))
		return -1;
	c = &a->item[a->n++];
	c->t = e->t;
	c->round = e->round;
	c->src = e->src;
	c->seq = e->seq;
	c->repeat = repeat;
	return 0;
}

static int64_t
fake_clock(void *ctx)
{
	return ((fclock *)ctx)->now;
}

static void
clock_set(fclock *fc, int64_t now)
{
	fc->now = now;
}

static char *
temp_name(void)
{
	const char *base = getenv("TMPDIR");
	char *p;
	size_t n;
	int fd, slash;

	if (base == NULL || *base == '\0')
		base = "/tmp";
	n = strlen(base);
	slash = base[n - 1] == '/';
	p = malloc(n + (slash ? 0 : 1) + sizeof("ret2live.XXXXXX"));
	if (p == NULL)
		return NULL;
	snprintf(p, n + (slash ? 0 : 1) + sizeof("ret2live.XXXXXX"), "%s%s%s",
	    base, slash ? "" : "/", "ret2live.XXXXXX");
	fd = mkstemp(p);
	if (fd < 0) {
		free(p);
		return NULL;
	}
	close(fd);
	return p;
}

static int
write_prefix(const char *path, const unsigned char *buf, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	int rc;

	if (fd < 0)
		return -1;
	rc = live_write_all(fd, buf, len);
	if (close(fd) != 0)
		rc = -1;
	return rc;
}

static int
open_live(ret2_live **out, const char *path, fclock *fc, model *m, actlog *al,
    unsigned flags)
{
	memset(al, 0, sizeof(*al));
	return ret2_live_open(out, path, fake_clock, fc, m, test_step, test_act,
	    al, in_src, sizeof(in_src) / sizeof(in_src[0]), act_src,
	    sizeof(act_src) / sizeof(act_src[0]), flags);
}

static int
feed_num(ret2_live *live, uint32_t src, int64_t v)
{
	unsigned char p[8];

	put_i64(p, v);
	return ret2_live_feed(live, src, p, sizeof(p));
}

static int
run_full(const char *path, int bad, model *mout, actlog *alout)
{
	fclock fc;
	model m;
	actlog al;
	ret2_live *live = NULL;
	size_t i;
	int rc;

	clock_set(&fc, BASE);
	model_init(&m, 1, bad);
	rc = open_live(&live, path, &fc, &m, &al, RET2_LIVE_FSYNC);
	if (rc != RET2_OK)
		return 1;
	if (feed_num(live, 1, 10) != RET2_OK ||
	    feed_num(live, 4, 20) != RET2_OK || ret2_live_run(live) != RET2_OK)
		goto out;
	if (ret2_live_timeout(live) != 50)
		goto out;
	clock_set(&fc, BASE + 60 * MS);
	if (ret2_live_run(live) != RET2_OK || ret2_live_timeout(live) != -1)
		goto out;
	clock_set(&fc, BASE);
	if (feed_num(live, 1, 30) != RET2_OK || ret2_live_run(live) != RET2_OK)
		goto out;
	if (ret2_live_timeout(live) != 111)
		goto out;
	clock_set(&fc, BASE + 200 * MS);
	if (ret2_live_run(live) != RET2_OK || ret2_live_close(live) != RET2_OK)
		return 1;
	live = NULL;
	if (m.n != 12 || m.sum != 60 || al.n != 6)
		goto out;
	for (i = 0; i < al.n; i++)
		if (al.item[i].repeat != 0)
			goto out;
	*mout = m;
	*alout = al;
	return 0;
out:
	if (live != NULL)
		ret2_live_close(live);
	return 1;
}

static int
read_log(const char *path, unsigned char **buf, size_t *len, size_t *good)
{
	if (live_read_file(path, buf, len) != 0)
		return -1;
	if (live_validate_header(*buf, *len, good) != 0) {
		free(*buf);
		*buf = NULL;
		return -1;
	}
	return 0;
}

static int
find_last_checkpoint(const unsigned char *buf, size_t good, uint64_t *count,
    unsigned char digest[32])
{
	size_t off;
	int found = 0;

	for (off = LIVE_HEADER_SIZE; off < good;) {
		size_t rlen = live_get32(buf + off);

		if (buf[off + 4] == LIVE_REC_CHECKPOINT) {
			const unsigned char *p = buf + off + LIVE_REC_HEADER;

			*count = live_get64(p);
			memcpy(digest, p + 8, 32);
			found = 1;
		}
		off += rlen;
	}
	return found ? 0 : -1;
}

static int
collect_offsets(const unsigned char *buf, size_t good, size_t *off, size_t *n)
{
	size_t pos = LIVE_HEADER_SIZE, k = 0;

	if (k >= MAXREC)
		return -1;
	off[k++] = pos;
	while (pos < good) {
		size_t rlen = live_get32(buf + pos);

		pos += rlen;
		if (k >= MAXREC)
			return -1;
		off[k++] = pos;
	}
	*n = k;
	return pos == good ? 0 : -1;
}

static int
record_at(const unsigned char *buf, size_t off, unsigned char *kind, int64_t *t,
    uint32_t *src, const unsigned char **payload, uint64_t *plen)
{
	size_t rlen = live_get32(buf + off);

	if (rlen < LIVE_REC_MIN)
		return -1;
	*kind = buf[off + 4];
	*t = (int64_t)live_get64(buf + off + 5);
	*src = live_get32(buf + off + 13);
	*plen = live_get64(buf + off + 17);
	*payload = buf + off + LIVE_REC_HEADER;
	return 0;
}

static int
action_state(const unsigned char *buf, size_t cut, const key *k)
{
	size_t off = LIVE_HEADER_SIZE;
	int seen = 0, done = 0;

	while (off < cut) {
		unsigned char kind;
		int64_t t;
		uint32_t src;
		const unsigned char *p;
		uint64_t plen;

		if (record_at(buf, off, &kind, &t, &src, &p, &plen) != 0)
			return -1;
		if (kind == LIVE_REC_ACT_START || kind == LIVE_REC_ACT_DONE) {
			key a;

			if (plen != LIVE_ACT_SIZE)
				return -1;
			a.t = get_i64(p);
			a.round = live_get32(p + 8);
			a.src = live_get32(p + 12);
			a.seq = live_get64(p + 16);
			if (a.t == k->t && a.round == k->round &&
			    a.src == k->src && a.seq == k->seq) {
				if (kind == LIVE_REC_ACT_START && seen)
					return -1;
				if (kind == LIVE_REC_ACT_DONE && done)
					return -1;
				if (kind == LIVE_REC_ACT_START)
					seen = 1;
				else if (!seen)
					return -1;
				else
					done = 1;
			}
		}
		off += live_get32(buf + off);
	}
	return done ? 2 : seen ? 1 : 0;
}

static int
same_key(const key *a, const key *b)
{
	return a->t == b->t && a->round == b->round && a->src == b->src &&
	       a->seq == b->seq;
}

static int
check_calls(const actlog *al, const unsigned char *buf, size_t cut)
{
	size_t i, j;

	for (i = 0; i < al->n; i++) {
		key k;
		int state;

		k.t = al->item[i].t;
		k.round = al->item[i].round;
		k.src = al->item[i].src;
		k.seq = al->item[i].seq;
		state = action_state(buf, cut, &k);
		if (state < 0)
			return -1;
		if (state == 0 && al->item[i].repeat != 0)
			return -1;
		if (state == 1 && al->item[i].repeat != 1)
			return -1;
		if (state == 2)
			return -1;
		for (j = 0; j < i; j++) {
			key p;

			p.t = al->item[j].t;
			p.round = al->item[j].round;
			p.src = al->item[j].src;
			p.seq = al->item[j].seq;
			if (same_key(&k, &p))
				return -1;
		}
	}
	return 0;
}

static int
feed_future(ret2_live *live, fclock *fc, const unsigned char *full,
    size_t full_len, size_t cut)
{
	size_t off = cut;

	while (off < full_len) {
		unsigned char kind;
		int64_t t;
		uint32_t src;
		const unsigned char *p;
		uint64_t plen;
		size_t rlen = live_get32(full + off);

		if (record_at(full, off, &kind, &t, &src, &p, &plen) != 0)
			return -1;
		if (kind == LIVE_REC_INPUT) {
			clock_set(fc, t);
			if (ret2_live_feed(live, src, p, (size_t)plen) !=
			    RET2_OK)
				return -1;
		}
		off += rlen;
	}
	return 0;
}

static int
check_recovered(const char *path, const actlog *al, const unsigned char *full,
    size_t cut, uint64_t want_count, const unsigned char want_digest[32],
    const model *m)
{
	unsigned char *check = NULL, d[32];
	size_t len, good;
	uint64_t count;

	if (check_calls(al, full, cut) != 0 || m->n != 12 || m->sum != 60)
		return -1;
	if (read_log(path, &check, &len, &good) != 0)
		return -1;
	if (find_last_checkpoint(check, good, &count, d) != 0) {
		free(check);
		return -1;
	}
	free(check);
	if (count != want_count || memcmp(d, want_digest, 32) != 0)
		return -1;
	return 0;
}

static int
recover_prefix(const unsigned char *full, size_t full_len, size_t cut,
    uint64_t want_count, const unsigned char want_digest[32], model *mout)
{
	char *tmp = temp_name();
	fclock fc;
	model m;
	actlog al;
	ret2_live *live = NULL;
	int rc = 1;

	if (tmp == NULL || write_prefix(tmp, full, cut) != 0)
		goto out;
	clock_set(&fc, BASE);
	model_init(&m, 1, 0);
	rc = open_live(&live, tmp, &fc, &m, &al, 0);
	if (rc != RET2_OK || feed_future(live, &fc, full, full_len, cut) != 0)
		goto out;
	clock_set(&fc, BASE + 1000 * MS);
	if (ret2_live_run(live) != RET2_OK || ret2_live_close(live) != RET2_OK)
		goto out;
	live = NULL;
	if (check_recovered(tmp, &al, full, cut, want_count, want_digest, &m) !=
	    0)
		goto out;
	*mout = m;
	rc = 0;
out:
	if (live != NULL)
		ret2_live_close(live);
	free(tmp);
	return rc;
}

/* A complete record prefix is the durable state after fsync-on-record, so
 * reopening every record boundary simulates a kill after each log write. */
static int
test_recover_every_write(const char *full_path)
{
	unsigned char *full = NULL, digest[32];
	size_t len, good, off[MAXREC], n = 0, i;
	uint64_t count;
	model m;

	CHECK(read_log(full_path, &full, &len, &good) == 0);
	CHECK(good == len);
	CHECK(find_last_checkpoint(full, good, &count, digest) == 0);
	CHECK(count == 12);
	CHECK(collect_offsets(full, good, off, &n) == 0);
	for (i = 0; i < n; i++)
		CHECK(
		    recover_prefix(full, len, off[i], count, digest, &m) == 0);
	free(full);
	return 0;
}

static int
test_truncate_every_byte(const char *full_path)
{
	unsigned char *full = NULL;
	size_t len, good, cut;
	char *tmp = temp_name();

	if (tmp == NULL)
		return 1;
	CHECK(read_log(full_path, &full, &len, &good) == 0);
	CHECK(good == len);
	for (cut = 0; cut < len; cut++) {
		fclock fc;
		model m;
		actlog al;
		ret2_live *live = NULL;
		int rc;

		CHECK(write_prefix(tmp, full, cut) == 0);
		clock_set(&fc, BASE);
		model_init(&m, 1, 0);
		rc = open_live(&live, tmp, &fc, &m, &al, 0);
		if (cut == 0 || cut >= LIVE_HEADER_SIZE) {
			CHECK(rc == RET2_OK);
			CHECK(ret2_live_close(live) == RET2_OK);
		} else {
			CHECK(rc == RET2_EREAD);
		}
	}
	free(tmp);
	free(full);
	return 0;
}

static int
test_corrupt_middle(const char *full_path)
{
	unsigned char *full = NULL;
	size_t len, good, off;
	char *tmp = temp_name();

	if (tmp == NULL)
		return 1;
	CHECK(read_log(full_path, &full, &len, &good) == 0);
	CHECK(good == len && len > LIVE_HEADER_SIZE + LIVE_REC_MIN * 3);
	off = LIVE_HEADER_SIZE;
	off += live_get32(full + off);
	full[off + live_get32(full + off) - 1] ^= 0x80U;
	CHECK(write_prefix(tmp, full, len) == 0);
	{
		fclock fc;
		model m;
		actlog al;
		ret2_live *live = NULL;

		clock_set(&fc, BASE);
		model_init(&m, 1, 0);
		CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_EREAD);
		CHECK(live == NULL);
	}
	free(tmp);
	free(full);
	return 0;
}

static int
test_same_tick(void)
{
	char *tmp = temp_name();
	fclock fc;
	model m;
	actlog al;
	ret2_live *live = NULL;

	CHECK(tmp != NULL);
	clock_set(&fc, BASE);
	model_init(&m, 1, 0);
	CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_OK);
	CHECK(feed_num(live, 1, 10) == RET2_OK);
	CHECK(feed_num(live, 4, 20) == RET2_OK);
	CHECK(ret2_live_run(live) == RET2_OK);
	CHECK(m.n == 4);
	CHECK(
	    m.item[0].t == BASE && m.item[0].src == 1 && m.item[0].round == 0);
	CHECK(
	    m.item[1].t == BASE && m.item[1].src == 2 && m.item[1].round == 1);
	CHECK(m.item[2].t == BASE + 1 && m.item[2].src == 4 &&
	      m.item[2].round == 0);
	CHECK(m.item[3].t == BASE + 1 && m.item[3].src == 2 &&
	      m.item[3].round == 1);
	CHECK(al.n == 2);
	CHECK(ret2_live_timeout(live) == 50);
	clock_set(&fc, BASE + 50 * MS);
	CHECK(ret2_live_run(live) == RET2_OK);
	CHECK(m.n == 6);
	CHECK(m.item[4].t == BASE + TIMER && m.item[4].src == 3);
	CHECK(m.item[5].t == BASE + TIMER && m.item[5].src == 2 &&
	      m.item[5].round == 1);
	CHECK(ret2_live_timeout(live) == 1);
	clock_set(&fc, BASE + 60 * MS);
	CHECK(ret2_live_run(live) == RET2_OK);
	CHECK(m.n == 8 && al.n == 4);
	CHECK(ret2_live_timeout(live) == -1);
	CHECK(ret2_live_close(live) == RET2_OK);
	unlink(tmp);
	free(tmp);
	return 0;
}

static int
inspect_times(const char *path, int64_t *times, size_t max, size_t *n)
{
	unsigned char *buf;
	size_t len, good, off = LIVE_HEADER_SIZE, count = 0;

	if (read_log(path, &buf, &len, &good) != 0)
		return -1;
	while (off < good) {
		unsigned char kind;
		int64_t t;
		uint32_t src;
		const unsigned char *p;
		uint64_t plen;

		if (record_at(buf, off, &kind, &t, &src, &p, &plen) != 0) {
			free(buf);
			return -1;
		}
		if (kind == LIVE_REC_INPUT) {
			if (count >= max) {
				free(buf);
				return -1;
			}
			times[count++] = t;
		}
		off += live_get32(buf + off);
	}
	free(buf);
	*n = count;
	return 0;
}

static int
test_clock_stall_jump(const char *full_path)
{
	char *tmp = temp_name();
	fclock fc;
	model m;
	actlog al;
	ret2_live *live = NULL;
	int64_t times[8];
	size_t n;

	CHECK(tmp != NULL);
	clock_set(&fc, 500);
	model_init(&m, 0, 0);
	CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_OK);
	CHECK(feed_num(live, 1, 1) == RET2_OK);
	CHECK(feed_num(live, 4, 2) == RET2_OK);
	CHECK(ret2_live_close(live) == RET2_OK);
	CHECK(inspect_times(tmp, times, 8, &n) == 0 && n == 2);
	CHECK(times[0] == 500 && times[1] == 501);
	CHECK(write_prefix(tmp, NULL, 0) == 0);

	clock_set(&fc, 500);
	model_init(&m, 0, 0);
	CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_OK);
	CHECK(feed_num(live, 1, 1) == RET2_OK);
	clock_set(&fc, 1000000000000LL);
	CHECK(feed_num(live, 4, 2) == RET2_OK);
	CHECK(ret2_live_close(live) == RET2_OK);
	CHECK(inspect_times(tmp, times, 8, &n) == 0 && n == 2);
	CHECK(times[0] == 500 && times[1] == 1000000000000LL);

	clock_set(&fc, INT64_MAX);
	model_init(&m, 0, 0);
	free(tmp);
	tmp = temp_name();
	CHECK(tmp != NULL);
	CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_OK);
	CHECK(feed_num(live, 1, 1) == RET2_EROUND);
	clock_set(&fc, INT64_MAX - 1);
	CHECK(feed_num(live, 1, 1) == RET2_OK);
	CHECK(feed_num(live, 4, 2) == RET2_EROUND);
	CHECK(ret2_live_close(live) == RET2_OK);
	unlink(tmp);
	free(tmp);
	(void)full_path;
	return 0;
}

static int
test_jump_backward(void)
{
	char *tmp = temp_name();
	fclock fc;
	model m;
	actlog al;
	ret2_live *live = NULL;
	int64_t times[8];
	size_t n;

	CHECK(tmp != NULL);
	clock_set(&fc, BASE);
	model_init(&m, 1, 0);
	CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_OK);
	CHECK(feed_num(live, 1, 10) == RET2_OK);
	CHECK(ret2_live_run(live) == RET2_OK);
	clock_set(&fc, 0);
	CHECK(feed_num(live, 4, 20) == RET2_OK);
	CHECK(ret2_live_run(live) == RET2_OK);
	CHECK(ret2_live_timeout(live) == 1050);
	clock_set(&fc, BASE + 100 * MS);
	CHECK(ret2_live_run(live) == RET2_OK);
	CHECK(ret2_live_close(live) == RET2_OK);
	CHECK(inspect_times(tmp, times, 8, &n) == 0 && n == 2);
	CHECK(times[0] == BASE && times[1] == BASE + 1);
	unlink(tmp);
	free(tmp);
	return 0;
}

static int
test_verify_bad(
    const char *closed_path, const char *bad_path, const model *full)
{
	model m;
	ret2_live *live = NULL;
	fclock fc;
	actlog al;
	char *tmp = temp_name();

	if (tmp == NULL)
		return 1;
	model_init(&m, 1, 0);
	CHECK(
	    ret2_live_verify(closed_path, test_step, &m, in_src, 2) == RET2_OK);
	CHECK(m.n == 12 && m.sum == 60 && full->sum == 60);
	model_init(&m, 1, 1);
	CHECK(ret2_live_verify(closed_path, test_step, &m, in_src, 2) ==
	      RET2_EREAD);
	model_init(&m, 1, 1);
	CHECK(
	    ret2_live_verify(bad_path, test_step, &m, in_src, 2) == RET2_EREAD);

	clock_set(&fc, BASE);
	model_init(&m, 1, 1);
	CHECK(open_live(&live, tmp, &fc, &m, &al, 0) == RET2_OK);
	CHECK(feed_num(live, 1, 10) == RET2_OK);
	CHECK(ret2_live_run(live) == RET2_OK);
	CHECK(ret2_live_close(live) == RET2_OK);
	model_init(&m, 1, 1);
	CHECK(ret2_live_verify(tmp, test_step, &m, in_src, 2) == RET2_EREAD);
	unlink(tmp);
	free(tmp);
	return 0;
}

static int
test_records(const char *path, size_t *ninput, size_t *nbound, size_t *nact,
    size_t *ncheck)
{
	unsigned char *buf;
	size_t len, good, off = LIVE_HEADER_SIZE;

	if (read_log(path, &buf, &len, &good) != 0)
		return -1;
	*ninput = *nbound = *nact = *ncheck = 0;
	while (off < good) {
		switch (buf[off + 4]) {
		case LIVE_REC_INPUT:
			(*ninput)++;
			break;
		case LIVE_REC_BOUND:
			(*nbound)++;
			break;
		case LIVE_REC_ACT_START:
		case LIVE_REC_ACT_DONE:
			(*nact)++;
			break;
		case LIVE_REC_CHECKPOINT:
			(*ncheck)++;
			break;
		default:
			free(buf);
			return -1;
		}
		off += live_get32(buf + off);
	}
	free(buf);
	return 0;
}

int
main(void)
{
	char *closed = temp_name();
	char *bad = temp_name();
	char *copy = temp_name();
	model fullm, badm;
	actlog al;
	size_t ni, nb, na, nc;

	if (closed == NULL || bad == NULL || copy == NULL)
		return 1;
	CHECK(run_full(closed, 0, &fullm, &al) == 0);
	CHECK(run_full(bad, 1, &badm, &al) == 0);
	CHECK(test_records(closed, &ni, &nb, &na, &nc) == 0);
	CHECK(ni == 3 && nb >= 2 && na == 12 && nc == 1);
	CHECK(test_recover_every_write(closed) == 0);
	CHECK(test_truncate_every_byte(closed) == 0);
	CHECK(test_corrupt_middle(closed) == 0);
	CHECK(test_same_tick() == 0);
	CHECK(test_clock_stall_jump(closed) == 0);
	CHECK(test_jump_backward() == 0);
	CHECK(test_verify_bad(closed, bad, &fullm) == 0);
	unlink(closed);
	unlink(bad);
	unlink(copy);
	free(closed);
	free(bad);
	free(copy);
	puts("live ok");
	return 0;
}
