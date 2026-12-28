#define _POSIX_C_SOURCE 200809L

#include "ret2_live.h"
#include "ret2_live_log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
	int64_t t;
	const unsigned char *data;
	size_t len;
} qentry;

typedef struct {
	uint32_t src;
	qentry *item;
	size_t n, cap;
	int have_bound;
	int64_t bound;
	uint64_t consumed;
	struct ret2_live *live;
} live_input;

typedef struct {
	int64_t t;
	uint32_t round, src;
	uint64_t seq;
	int done;
} action_rec;

struct ret2_live {
	int fd, flags;
	char *path;
	ret2_clock clock;
	void *clock_ctx;
	ret2 *r;
	void *model;
	ret2_step step;
	ret2_act act;
	void *act_ctx;
	live_input *ins;
	size_t nins;
	uint32_t *acts;
	size_t nacts;
	action_rec *alist;
	size_t nalist, acap;
	uint64_t delivered;
	int recovering;
	int64_t recover_bound;
	int have_stamp;
	int64_t last_stamp;
	int have_fed;
	int64_t last_fed;
	int have_max;
	int64_t max_t;
	int have_highest;
	int64_t highest_bound;
	int64_t last_log_time;
	int failed;
};

static int
sync_fd(int fd, int flags)
{
	return (flags & RET2_LIVE_FSYNC) ? fsync(fd) : 0;
}

static int
queue_push(live_input *in, int64_t t, const void *data, size_t len)
{
	qentry *p;
	unsigned char *copy = NULL;

	if (in->n == in->cap) {
		size_t cap = in->cap ? in->cap * 2 : 8;

		if (cap > SIZE_MAX / sizeof(*p))
			return RET2_ENOMEM;
		p = malloc(cap * sizeof(*p));
		if (p == NULL)
			return RET2_ENOMEM;
		if (in->n != 0)
			memcpy(p, in->item, in->n * sizeof(*p));
		free(in->item);
		in->item = p;
		in->cap = cap;
	}
	if (len != 0) {
		copy = malloc(len);
		if (copy == NULL)
			return RET2_ENOMEM;
		memcpy(copy, data, len);
	}
	in->item[in->n].t = t;
	in->item[in->n].data = copy;
	in->item[in->n].len = len;
	in->n++;
	return RET2_OK;
}

static int
is_action_source(const ret2_live *live, uint32_t src)
{
	size_t i;

	for (i = 0; i < live->nacts; i++)
		if (live->acts[i] == src)
			return 1;
	return 0;
}

static live_input *
find_input(ret2_live *live, uint32_t src)
{
	size_t i;

	for (i = 0; i < live->nins; i++)
		if (live->ins[i].src == src)
			return &live->ins[i];
	return NULL;
}

static int
write_record(const ret2_live *live, unsigned char kind, int64_t t, uint32_t src,
    const void *payload, size_t len)
{
	unsigned char *rec;
	uint32_t crc;
	int rc = RET2_OK;

	if (len > (size_t)UINT32_MAX - LIVE_REC_MIN)
		return RET2_ENOMEM;
	rec = malloc(LIVE_REC_MIN + len);
	if (rec == NULL)
		return RET2_ENOMEM;
	live_put32(rec, (uint32_t)(LIVE_REC_MIN + len));
	rec[4] = kind;
	live_put64(rec + 5, (uint64_t)t);
	live_put32(rec + 13, src);
	live_put64(rec + 17, (uint64_t)len);
	if (len != 0)
		memcpy(rec + LIVE_REC_HEADER, payload, len);
	crc = live_crc32(rec, LIVE_REC_HEADER + len);
	live_put32(rec + LIVE_REC_HEADER + len, crc);
	if (live_write_all(live->fd, rec, LIVE_REC_MIN + len) != 0 ||
	    sync_fd(live->fd, live->flags) != 0)
		rc = RET2_EREAD;
	free(rec);
	return rc;
}

static int64_t
default_clock(void *ctx)
{
	struct timespec ts;

	(void)ctx;
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	if (ts.tv_sec > INT64_MAX / 1000000000LL)
		return INT64_MAX;
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int64_t
clock_value(ret2_live *live)
{
	if (live->clock != NULL)
		return live->clock(live->clock_ctx);
	return default_clock(NULL);
}

static int
inc64(int64_t x, int64_t *out)
{
	if (x == INT64_MAX)
		return RET2_EROUND;
	*out = x + 1;
	return RET2_OK;
}

static int
next_tick(ret2_live *live, int64_t *out)
{
	int64_t t = clock_value(live), next;

	if (live->have_stamp) {
		if (inc64(live->last_stamp, &next) != RET2_OK)
			return RET2_EROUND;
		if (t < next)
			t = next;
	}
	if (live->have_highest && t < live->highest_bound)
		t = live->highest_bound;
	if (t == INT64_MAX)
		return RET2_EROUND;
	*out = t;
	return RET2_OK;
}

static int
live_bound(ret2_live *live, int64_t *out)
{
	int64_t t = clock_value(live), next, b;

	if (inc64(t, &b) != RET2_OK)
		return RET2_EROUND;
	if (live->have_stamp) {
		if (inc64(live->last_stamp, &next) != RET2_OK)
			return RET2_EROUND;
		if (b < next)
			b = next;
	}
	if (live->have_fed) {
		if (inc64(live->last_fed, &next) != RET2_OK)
			return RET2_EROUND;
		if (b < next)
			b = next;
	}
	if (live->have_highest && b < live->highest_bound)
		b = live->highest_bound;
	*out = b;
	return RET2_OK;
}

static int
log_bound(ret2_live *live, uint32_t src, int64_t bound)
{
	int64_t pending;
	int rc = ret2_pending(live->r, &pending);

	if (rc == RET2_OK && pending > live->last_log_time && pending < bound) {
		rc = write_record(live, LIVE_REC_BOUND, bound, src, NULL, 0);
		if (rc != RET2_OK)
			return rc;
		live->last_log_time = bound;
	}
	if (!live->have_highest || bound > live->highest_bound) {
		live->highest_bound = bound;
		live->have_highest = 1;
	}
	return RET2_OK;
}

static int
input_read(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	live_input *in = ctx;
	ret2_live *live = in->live;
	int64_t bound;
	int rc;

	if (seq < in->n) {
		*t = in->item[seq].t;
		*data = in->item[seq].data;
		*len = in->item[seq].len;
		return RET2_OK;
	}
	if (live->recovering) {
		*t = live->recover_bound;
		return RET2_AGAIN;
	}
	rc = live_bound(live, &bound);
	if (rc != RET2_OK) {
		live->failed = rc;
		return RET2_EREAD;
	}
	rc = log_bound(live, in->src, bound);
	if (rc != RET2_OK) {
		live->failed = rc;
		return RET2_EREAD;
	}
	*t = bound;
	return RET2_AGAIN;
}

static int
action_find(const ret2_live *live, const ret2_event *e)
{
	size_t i;

	for (i = 0; i < live->nalist; i++) {
		const action_rec *a = &live->alist[i];

		if (a->t == e->t && a->round == e->round && a->src == e->src &&
		    a->seq == e->seq)
			return (int)i;
	}
	return -1;
}

static int
action_add(ret2_live *live, const ret2_event *e, int idx)
{
	action_rec *p;

	if (idx >= 0) {
		live->alist[idx].done = 1;
		return RET2_OK;
	}
	if (live->nalist == live->acap) {
		size_t cap = live->acap ? live->acap * 2 : 16;

		if (cap > SIZE_MAX / sizeof(*p))
			return RET2_ENOMEM;
		p = realloc(live->alist, cap * sizeof(*p));
		if (p == NULL)
			return RET2_ENOMEM;
		live->alist = p;
		live->acap = cap;
	}
	p = &live->alist[live->nalist++];
	p->t = e->t;
	p->round = e->round;
	p->src = e->src;
	p->seq = e->seq;
	p->done = 0;
	return RET2_OK;
}

static void
encode_act(unsigned char id[LIVE_ACT_SIZE], const ret2_event *e)
{
	live_put64(id, (uint64_t)e->t);
	live_put32(id + 8, e->round);
	live_put32(id + 12, e->src);
	live_put64(id + 16, e->seq);
}

static int
action_log_start(ret2_live *live, const ret2_event *e)
{
	unsigned char id[LIVE_ACT_SIZE];
	int rc;

	encode_act(id, e);
	rc = write_record(
	    live, LIVE_REC_ACT_START, e->t, e->src, id, LIVE_ACT_SIZE);
	if (rc == RET2_OK && e->t > live->last_log_time)
		live->last_log_time = e->t;
	return rc;
}

static int
action_log_done(ret2_live *live, const ret2_event *e)
{
	unsigned char id[LIVE_ACT_SIZE];
	int rc;

	encode_act(id, e);
	rc = write_record(
	    live, LIVE_REC_ACT_DONE, e->t, e->src, id, LIVE_ACT_SIZE);
	if (rc == RET2_OK && e->t > live->last_log_time)
		live->last_log_time = e->t;
	return rc;
}

static int
handle_action(ret2_live *live, const ret2_event *e)
{
	int idx = action_find(live, e);
	int repeat = 0, rc;

	if (live->recovering) {
		if (idx >= 0 && live->alist[idx].done)
			return RET2_OK;
		repeat = idx >= 0;
		if (idx < 0) {
			rc = action_log_start(live, e);
			if (rc != RET2_OK)
				return rc;
		}
	} else {
		rc = action_log_start(live, e);
		if (rc != RET2_OK)
			return rc;
	}
	if (live->act != NULL) {
		rc = live->act(live->act_ctx, e, repeat);
		if (rc != 0)
			return RET2_EREAD;
	}
	rc = action_log_done(live, e);
	if (rc != RET2_OK)
		return rc;
	return action_add(live, e, idx);
}

static int
process_event(ret2_live *live, const ret2_event *e)
{
	live_input *in = find_input(live, e->src);

	if (!live->have_stamp || e->t > live->last_stamp) {
		live->last_stamp = e->t;
		live->have_stamp = 1;
	}
	if (in != NULL && e->seq >= in->consumed)
		in->consumed = e->seq + 1;
	if (live->step != NULL) {
		int rc = live->step(live->model, e, live->r);

		if (rc != RET2_OK)
			return rc;
	}
	if (is_action_source(live, e->src))
		return handle_action(live, e);
	return RET2_OK;
}

static void
free_inputs(live_input *ins, size_t n)
{
	size_t i, j;

	if (ins == NULL)
		return;
	for (i = 0; i < n; i++) {
		for (j = 0; j < ins[i].n; j++)
			free((void *)ins[i].item[j].data);
		free(ins[i].item);
	}
	free(ins);
}

static void
live_free(ret2_live *live)
{
	if (live == NULL)
		return;
	if (live->fd >= 0)
		close(live->fd);
	free_inputs(live->ins, live->nins);
	free(live->acts);
	free(live->alist);
	free(live->path);
	ret2_free(live->r);
	free(live);
}

static int
parse_action(ret2_live *live, const unsigned char *rec)
{
	ret2_event e;
	unsigned char kind = rec[4];
	const unsigned char *p = rec + LIVE_REC_HEADER;
	int idx;

	e.t = (int64_t)live_get64(p);
	e.round = live_get32(p + 8);
	e.src = live_get32(p + 12);
	e.seq = live_get64(p + 16);
	e.data = NULL;
	e.len = 0;
	idx = action_find(live, &e);
	if (kind == LIVE_REC_ACT_START) {
		if (idx >= 0)
			return -1;
		return action_add(live, &e, -1);
	}
	if (idx < 0 || live->alist[idx].done)
		return -1;
	live->alist[idx].done = 1;
	return 0;
}

static int
parse_record(ret2_live *live, const unsigned char *rec)
{
	unsigned char kind = rec[4];
	int64_t t = (int64_t)live_get64(rec + 5);
	uint32_t src = live_get32(rec + 13);
	uint64_t plen = live_get64(rec + 17);
	live_input *in;

	if (kind == LIVE_REC_INPUT) {
		const unsigned char *payload = rec + LIVE_REC_HEADER;
		int rc;

		in = find_input(live, src);
		if (in == NULL)
			return -1;
		rc = queue_push(in, t, payload, (size_t)plen);
		if (rc != RET2_OK)
			return rc;
		if (!live->have_fed || t > live->last_fed) {
			live->last_fed = t;
			live->have_fed = 1;
		}
		if (!live->have_max || t > live->max_t) {
			live->max_t = t;
			live->have_max = 1;
		}
		if (t > live->last_log_time)
			live->last_log_time = t;
		return RET2_OK;
	}
	if (kind == LIVE_REC_BOUND) {
		in = find_input(live, src);
		if (in == NULL || (in->have_bound && t < in->bound))
			return -1;
		in->bound = t;
		in->have_bound = 1;
		if (!live->have_highest || t > live->highest_bound) {
			live->highest_bound = t;
			live->have_highest = 1;
		}
		if (t > live->last_log_time)
			live->last_log_time = t;
		return RET2_OK;
	}
	if (kind == LIVE_REC_ACT_START || kind == LIVE_REC_ACT_DONE) {
		if (parse_action(live, rec) != 0)
			return -1;
		if (!live->have_max || t > live->max_t) {
			live->max_t = t;
			live->have_max = 1;
		}
		if (t > live->last_log_time)
			live->last_log_time = t;
		return RET2_OK;
	}
	return RET2_OK;
}

static int
scan_log(ret2_live *live)
{
	unsigned char *buf;
	size_t len, good, off;
	int rc = RET2_OK;

	if (live_read_file(live->path, &buf, &len) != 0)
		return RET2_EREAD;
	if (len == 0) {
		unsigned char header[LIVE_HEADER_SIZE];

		live_encode_header(header);
		if (live_write_all(live->fd, header, sizeof(header)) != 0 ||
		    sync_fd(live->fd, live->flags) != 0)
			rc = RET2_EREAD;
		free(buf);
		return rc;
	}
	if (live_validate_header(buf, len, &good) != 0) {
		free(buf);
		return RET2_EREAD;
	}
	if (good < len && ftruncate(live->fd, (off_t)good) != 0) {
		free(buf);
		return RET2_EREAD;
	}
	off = LIVE_HEADER_SIZE;
	while (off < good) {
		size_t rlen = live_get32(buf + off);
		int prc = parse_record(live, buf + off);

		if (prc == RET2_ENOMEM) {
			rc = RET2_ENOMEM;
			break;
		}
		if (prc != RET2_OK) {
			rc = RET2_EREAD;
			break;
		}
		off += rlen;
	}
	free(buf);
	return rc;
}

static int
recover_events(ret2_live *live)
{
	ret2_event event;

	for (;;) {
		int status = ret2_next(live->r, &event);
		if (status == RET2_OK) {
			live->delivered++;
			status = process_event(live, &event);
			if (status != RET2_OK)
				return status;
			continue;
		}
		if (status == RET2_AGAIN || status == RET2_END)
			return RET2_OK;
		if (status == RET2_EREAD && live->failed != RET2_OK)
			return live->failed;
		return status;
	}
}

static int
live_inputs_register(ret2_live *live)
{
	size_t i;

	for (i = 0; i < live->nins; i++) {
		int rc;

		live->ins[i].live = live;
		rc = ret2_input(
		    live->r, live->ins[i].src, input_read, &live->ins[i], 0);
		if (rc != RET2_OK)
			return rc;
	}
	return RET2_OK;
}

static int
setup_recovery(ret2_live *live)
{
	int64_t boundary;

	if (!(live->have_max || live->have_highest || live->nalist != 0))
		return 0;
	if (live->have_max && live->max_t != INT64_MAX)
		boundary = live->max_t + 1;
	else
		boundary = live->have_max ? INT64_MAX : 0;
	if (live->have_highest && live->highest_bound > boundary)
		boundary = live->highest_bound;
	live->recover_bound = boundary;
	live->recovering = 1;
	return 1;
}

static int
live_alloc(ret2_live **out, const char *path, ret2_clock clock, void *clock_ctx,
    void *model, ret2_step step, ret2_act act, void *act_ctx,
    const uint32_t *inputs, size_t ninputs, const uint32_t *actions,
    size_t nactions, unsigned flags)
{
	ret2_live *live;
	size_t i;

	live = calloc(1, sizeof(*live));
	if (live == NULL)
		return RET2_ENOMEM;
	live->fd = -1;
	live->last_log_time = INT64_MIN;
	live->flags = (int)flags;
	live->clock = clock;
	live->clock_ctx = clock_ctx;
	live->model = model;
	live->step = step;
	live->act = act;
	live->act_ctx = act_ctx;
	live->path = malloc(strlen(path) + 1);
	live->ins = calloc(ninputs ? ninputs : 1, sizeof(*live->ins));
	live->acts = calloc(nactions ? nactions : 1, sizeof(*live->acts));
	live->r = ret2_new();
	if (live->path == NULL || live->ins == NULL || live->acts == NULL ||
	    live->r == NULL) {
		live_free(live);
		return RET2_ENOMEM;
	}
	memcpy(live->path, path, strlen(path) + 1);
	live->nins = ninputs;
	live->nacts = nactions;
	for (i = 0; i < ninputs; i++) {
		size_t j;

		live->ins[i].src = inputs[i];
		for (j = 0; j < i; j++)
			if (inputs[j] == inputs[i]) {
				live_free(live);
				return RET2_ESRC;
			}
	}
	for (i = 0; i < nactions; i++) {
		size_t j;

		live->acts[i] = actions[i];
		for (j = 0; j < i; j++)
			if (actions[j] == actions[i]) {
				live_free(live);
				return RET2_EINVALID;
			}
		for (j = 0; j < ninputs; j++)
			if (inputs[j] == actions[i]) {
				live_free(live);
				return RET2_ESRC;
			}
	}
	*out = live;
	return RET2_OK;
}

int
ret2_live_open(ret2_live **out, const char *path, ret2_clock clock,
    void *clock_ctx, void *model, ret2_step step, ret2_act act, void *act_ctx,
    const uint32_t *inputs, size_t ninputs, const uint32_t *actions,
    size_t nactions, unsigned flags)
{
	ret2_live *live;
	int rc;

	if (out == NULL || path == NULL || (ninputs != 0 && inputs == NULL) ||
	    (nactions != 0 && actions == NULL) ||
	    (flags & ~(unsigned)RET2_LIVE_FSYNC) != 0)
		return RET2_EINVALID;
	rc = live_alloc(&live, path, clock, clock_ctx, model, step, act,
	    act_ctx, inputs, ninputs, actions, nactions, flags);
	if (rc != RET2_OK)
		return rc;
	live->fd = open(path, O_RDWR | O_CREAT | O_APPEND, 0666);
	if (live->fd < 0) {
		live_free(live);
		return RET2_EREAD;
	}
	rc = scan_log(live);
	if (rc != RET2_OK) {
		live_free(live);
		return rc;
	}
	setup_recovery(live);
	rc = live_inputs_register(live);
	if (rc != RET2_OK) {
		live_free(live);
		return rc;
	}
	if (live->recovering) {
		rc = recover_events(live);
		if (rc != RET2_OK) {
			live_free(live);
			return rc;
		}
		live->recovering = 0;
		if (!live->have_highest ||
		    live->recover_bound > live->highest_bound) {
			live->highest_bound = live->recover_bound;
			live->have_highest = 1;
		}
	}
	*out = live;
	return RET2_OK;
}

int
ret2_live_feed(ret2_live *live, uint32_t src, const void *data, size_t len)
{
	live_input *in;
	int64_t t;
	int rc;

	if (live == NULL || (len != 0 && data == NULL))
		return RET2_EINVALID;
	in = find_input(live, src);
	if (in == NULL)
		return RET2_ESRC;
	if (live->failed != RET2_OK)
		return live->failed;
	rc = next_tick(live, &t);
	if (rc != RET2_OK)
		return rc;
	if (in->n != 0 && t < in->item[in->n - 1].t)
		t = in->item[in->n - 1].t;
	if (in->have_bound && t < in->bound)
		return RET2_EORDER;
	rc = queue_push(in, t, data, len);
	if (rc != RET2_OK)
		return rc;
	rc = write_record(live, LIVE_REC_INPUT, t, src, data, len);
	if (rc != RET2_OK) {
		in->n--;
		free((void *)in->item[in->n].data);
		return rc;
	}
	if (!live->have_fed || t > live->last_fed) {
		live->last_fed = t;
		live->have_fed = 1;
	}
	if (!live->have_stamp || t > live->last_stamp) {
		live->last_stamp = t;
		live->have_stamp = 1;
	}
	if (t > live->last_log_time)
		live->last_log_time = t;
	return RET2_OK;
}

int
ret2_live_run(ret2_live *live)
{
	ret2_event event;

	if (live == NULL)
		return RET2_EINVALID;
	if (live->failed != RET2_OK)
		return live->failed;
	for (;;) {
		int status = ret2_next(live->r, &event);
		if (status == RET2_OK) {
			live->delivered++;
			status = process_event(live, &event);
			if (status != RET2_OK) {
				live->failed = status;
				return status;
			}
			continue;
		}
		if (status == RET2_AGAIN || status == RET2_END)
			return RET2_OK;
		if (status == RET2_EREAD && live->failed != RET2_OK)
			return live->failed;
		return status;
	}
}

int
ret2_live_timeout(const ret2_live *live)
{
	ret2_live *mutable;
	int64_t now, t, delta;
	uint64_t ms;
	size_t i;

	if (live == NULL)
		return -1;
	for (i = 0; i < live->nins; i++)
		if (live->ins[i].consumed < live->ins[i].n)
			return 0;
	if (ret2_pending(live->r, &t) != RET2_OK)
		return -1;
	mutable = (ret2_live *)live;
	now = clock_value(mutable);
	if (now == INT64_MAX || t <= now)
		return 0;
	delta = t - now;
	ms = ((uint64_t)delta + 999999ULL) / 1000000ULL;
	if (ms > (uint64_t)INT_MAX)
		return INT_MAX;
	return (int)ms;
}

int
ret2_live_close(ret2_live *live)
{
	unsigned char payload[LIVE_CKPT_SIZE];
	unsigned char digest[32];
	int rc;

	if (live == NULL)
		return RET2_EINVALID;
	ret2_digest(live->r, digest);
	live_put64(payload, live->delivered);
	memcpy(payload + 8, digest, sizeof(digest));
	rc = write_record(
	    live, LIVE_REC_CHECKPOINT, 0, 0, payload, sizeof(payload));
	if (rc == RET2_OK && fsync(live->fd) != 0)
		rc = RET2_EREAD;
	live_free(live);
	return rc;
}
