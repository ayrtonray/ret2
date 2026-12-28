#include "ret2.h"

#include <stdlib.h>
#include <string.h>

#include "sha256.h"

typedef struct {
	int64_t t, previous_t;
	uint32_t round, src;
	uint64_t seq;
	const void *data;
	unsigned char *owned;
	size_t len, source;
	int input;
} event;

typedef struct {
	uint32_t id;
	int64_t last_t, bound, pending_bound;
	ret2_read read;
	void *ctx;
	uint64_t seq;
	int input, active, ended, end_touched, stable;
	int have_bound, waiting, pending_have_bound, pending_waiting;
	int loaded;
} source;

typedef struct {
	uint32_t id;
	uint64_t seq;
} emitter;

typedef struct {
	event *item;
	size_t n, cap;
} event_list;

struct ret2 {
	source *inputs;
	size_t ninputs, inputs_cap;
	emitter *emitters;
	size_t nemitters, emitters_cap;
	event_list pending;
	event current;
	int have_current, started, error;
	sha256 hash;
};

static int
bytes_new(size_t len, unsigned char **out)
{
	if (len == 0) {
		*out = NULL;
		return RET2_OK;
	}
	*out = malloc(len);
	return *out == NULL ? RET2_ENOMEM : RET2_OK;
}

static size_t
next_cap(size_t cap)
{
	return cap == 0 ? 4 : cap * 2;
}

static int
inputs_grow(ret2 *r)
{
	source *p;
	size_t cap;

	if (r->ninputs < r->inputs_cap)
		return RET2_OK;
	if (r->inputs_cap > SIZE_MAX / 2)
		return RET2_ENOMEM;
	cap = next_cap(r->inputs_cap);
	if (cap > SIZE_MAX / sizeof(*p))
		return RET2_ENOMEM;
	p = malloc(cap * sizeof(*p));
	if (p == NULL)
		return RET2_ENOMEM;
	if (r->ninputs != 0)
		memcpy(p, r->inputs, r->ninputs * sizeof(*p));
	free(r->inputs);
	r->inputs = p;
	r->inputs_cap = cap;
	return RET2_OK;
}

static int
emitters_grow(ret2 *r)
{
	emitter *p;
	size_t cap;

	if (r->nemitters < r->emitters_cap)
		return RET2_OK;
	if (r->emitters_cap > SIZE_MAX / 2)
		return RET2_ENOMEM;
	cap = next_cap(r->emitters_cap);
	if (cap > SIZE_MAX / sizeof(*p))
		return RET2_ENOMEM;
	p = malloc(cap * sizeof(*p));
	if (p == NULL)
		return RET2_ENOMEM;
	if (r->nemitters != 0)
		memcpy(p, r->emitters, r->nemitters * sizeof(*p));
	free(r->emitters);
	r->emitters = p;
	r->emitters_cap = cap;
	return RET2_OK;
}

static int
pending_grow(ret2 *r)
{
	event *p;
	size_t cap;

	if (r->pending.n < r->pending.cap)
		return RET2_OK;
	if (r->pending.cap > SIZE_MAX / 2)
		return RET2_ENOMEM;
	cap = next_cap(r->pending.cap);
	if (cap > SIZE_MAX / sizeof(*p))
		return RET2_ENOMEM;
	p = malloc(cap * sizeof(*p));
	if (p == NULL)
		return RET2_ENOMEM;
	if (r->pending.n != 0)
		memcpy(p, r->pending.item, r->pending.n * sizeof(*p));
	free(r->pending.item);
	r->pending.item = p;
	r->pending.cap = cap;
	return RET2_OK;
}

static int
event_copy(event *to, const event *from)
{
	int error;

	*to = *from;
	to->owned = NULL;
	if (from->owned == NULL)
		return RET2_OK;
	error = bytes_new(from->len, &to->owned);
	if (error == RET2_OK) {
		memcpy(to->owned, from->data, from->len);
		to->data = to->owned;
	}
	return error;
}

static source *
input_find(ret2 *r, uint32_t id)
{
	size_t i;

	for (i = 0; i < r->ninputs; i++) {
		if (r->inputs[i].id == id)
			return &r->inputs[i];
	}
	return NULL;
}

static emitter *
emitter_find(ret2 *r, uint32_t id)
{
	size_t i;

	for (i = 0; i < r->nemitters; i++) {
		if (r->emitters[i].id == id)
			return &r->emitters[i];
	}
	return NULL;
}

static int
key_compare(const event *a, const event *b)
{
	if (a->t != b->t)
		return a->t < b->t ? -1 : 1;
	if (a->round != b->round)
		return a->round < b->round ? -1 : 1;
	if (a->src != b->src)
		return a->src < b->src ? -1 : 1;
	return a->seq < b->seq ? -1 : a->seq > b->seq;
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

static void
hash_event(ret2 *r, const event *e)
{
	unsigned char record[32];

	encode64(record, (uint64_t)e->t);
	encode32(record + 8, e->round);
	encode32(record + 12, e->src);
	encode64(record + 16, e->seq);
	encode64(record + 24, (uint64_t)e->len);
	sha256_update(&r->hash, record, sizeof(record));
	sha256_update(&r->hash, e->data, e->len);
}

ret2 *
ret2_new(void)
{
	static const unsigned char header[16] = {0x72, 0x65, 0x74, 0x32, 0x74,
	    0x72, 0x63, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
	ret2 *r = calloc(1, sizeof(*r));

	if (r == NULL)
		return NULL;
	sha256_init(&r->hash);
	sha256_update(&r->hash, header, sizeof(header));
	return r;
}

void
ret2_free(ret2 *r)
{
	size_t i;

	if (r == NULL)
		return;
	for (i = 0; i < r->pending.n; i++)
		free(r->pending.item[i].owned);
	free(r->pending.item);
	free(r->current.owned);
	free(r->inputs);
	free(r->emitters);
	free(r);
}

int
ret2_input(ret2 *r, uint32_t src, ret2_read read, void *ctx, unsigned flags)
{
	source *s;
	int error;

	if (r->started)
		return RET2_ESTATE;
	if (input_find(r, src) != NULL || emitter_find(r, src) != NULL)
		return RET2_ESRC;
	if ((flags & ~(unsigned)RET2_STABLE) != 0)
		return RET2_EINVALID;
	error = inputs_grow(r);
	if (error != RET2_OK)
		return error;
	s = &r->inputs[r->ninputs++];
	memset(s, 0, sizeof(*s));
	s->id = src;
	s->read = read;
	s->ctx = ctx;
	s->input = 1;
	s->stable = (flags & RET2_STABLE) != 0;
	return RET2_OK;
}

int
ret2_put(ret2 *r, int64_t t, uint32_t src, const void *data, size_t len)
{
	event *e;
	emitter *em;
	int error, is_new;

	if (input_find(r, src) != NULL)
		return RET2_ESRC;
	if (r->have_current && t < r->current.t)
		return RET2_EPAST;
	if (r->have_current && t == r->current.t &&
	    r->current.round == UINT32_MAX)
		return RET2_EROUND;
	em = emitter_find(r, src);
	is_new = em == NULL;
	if (is_new) {
		error = emitters_grow(r);
		if (error != RET2_OK)
			return error;
	}
	error = pending_grow(r);
	if (error != RET2_OK)
		return error;
	e = &r->pending.item[r->pending.n];
	memset(e, 0, sizeof(*e));
	error = bytes_new(len, &e->owned);
	if (error != RET2_OK)
		return error;
	if (len != 0)
		memcpy(e->owned, data, len);
	e->data = e->owned;
	e->t = t;
	e->len = len;
	e->src = src;
	e->seq = is_new ? 0 : em->seq;
	e->round =
	    r->have_current && t == r->current.t ? r->current.round + 1 : 0;
	r->pending.n++;
	if (is_new) {
		em = &r->emitters[r->nemitters++];
		em->id = src;
		em->seq = 1;
	} else {
		em->seq++;
	}
	return RET2_OK;
}

static int
load_input(ret2 *r, size_t i)
{
	source *s = &r->inputs[i];
	const void *data = NULL;
	int64_t t = 0;
	size_t len = 0;
	event *e;
	int error, status;

	if (s->active || s->ended)
		return RET2_OK;
	s->loaded = 1;
	s->pending_waiting = 0;
	s->pending_have_bound = s->have_bound;
	s->pending_bound = s->bound;
	status = s->read(s->ctx, s->seq, &t, &data, &len);
	if (status == RET2_END) {
		s->ended = 1;
		s->end_touched = 1;
		return RET2_OK;
	}
	if (status == RET2_AGAIN) {
		if (s->have_bound && t < s->bound)
			return RET2_EORDER;
		s->pending_bound = t;
		s->pending_have_bound = 1;
		s->pending_waiting = 1;
		return RET2_OK;
	}
	if (status != RET2_OK)
		return RET2_EREAD;
	if ((s->have_bound && t < s->bound) || (s->seq != 0 && t < s->last_t))
		return RET2_EORDER;
	error = pending_grow(r);
	if (error != RET2_OK)
		return error;
	e = &r->pending.item[r->pending.n];
	memset(e, 0, sizeof(*e));
	if (s->stable) {
		e->data = data;
	} else {
		error = bytes_new(len, &e->owned);
		if (error != RET2_OK)
			return error;
		if (len != 0)
			memcpy(e->owned, data, len);
		e->data = e->owned;
	}
	e->t = t;
	e->previous_t = s->last_t;
	e->src = s->id;
	e->seq = s->seq++;
	e->source = i;
	e->input = 1;
	e->len = len;
	r->pending.n++;
	s->last_t = t;
	s->active = 1;
	return RET2_OK;
}

static void
rollback_fill(ret2 *r, size_t original)
{
	event *e;
	size_t i;

	while (r->pending.n > original) {
		source *s;

		e = &r->pending.item[--r->pending.n];
		s = &r->inputs[e->source];
		s->seq = e->seq;
		s->last_t = e->previous_t;
		s->active = 0;
		free(e->owned);
	}
	for (i = 0; i < r->ninputs; i++) {
		source *s = &r->inputs[i];

		s->loaded = 0;
		s->pending_waiting = 0;
		if (s->end_touched) {
			s->ended = 0;
			s->end_touched = 0;
		}
	}
}

static void
commit_fill(ret2 *r)
{
	size_t i;

	for (i = 0; i < r->ninputs; i++) {
		source *s = &r->inputs[i];

		if (s->loaded) {
			s->bound = s->pending_bound;
			s->have_bound = s->pending_have_bound;
			s->waiting = s->pending_waiting;
			s->loaded = 0;
		}
		s->end_touched = 0;
	}
}

static int
fill_inputs(ret2 *r)
{
	size_t i, original = r->pending.n;
	uint32_t failed_src = UINT32_MAX;
	int failed = RET2_OK;

	for (i = 0; i < r->ninputs; i++) {
		int error = load_input(r, i);

		if (error == RET2_ENOMEM) {
			rollback_fill(r, original);
			return failed == RET2_OK ? error : failed;
		}
		if ((error == RET2_EORDER || error == RET2_EREAD) &&
		    (failed == RET2_OK || r->inputs[i].id < failed_src)) {
			failed = error;
			failed_src = r->inputs[i].id;
		}
	}
	return failed;
}

static int
sources_waiting(ret2 *r, int64_t *limit, int *any)
{
	size_t i;

	*any = 0;
	for (i = 0; i < r->ninputs; i++) {
		const source *s = &r->inputs[i];
		int waiting = s->loaded ? s->pending_waiting : s->waiting;
		int64_t bound = s->loaded ? s->pending_bound : s->bound;

		if (!waiting)
			continue;
		if (!*any || bound < *limit)
			*limit = bound;
		*any = 1;
	}
	return RET2_OK;
}

static size_t
pick_event(ret2 *r, int any, int64_t limit)
{
	size_t i, best = SIZE_MAX;

	for (i = 0; i < r->pending.n; i++) {
		const event *e = &r->pending.item[i];

		if (any && e->t >= limit)
			continue;
		if (best == SIZE_MAX ||
		    key_compare(e, &r->pending.item[best]) < 0)
			best = i;
	}
	return best;
}

static int
all_ended(const ret2 *r)
{
	size_t i;

	for (i = 0; i < r->ninputs; i++)
		if (!r->inputs[i].ended)
			return 0;
	return 1;
}

int
ret2_next(ret2 *r, ret2_event *out)
{
	size_t best;
	int error, any;
	int64_t limit = 0;

	if (r->error != RET2_OK)
		return r->error;
	error = fill_inputs(r);
	if (error != RET2_OK) {
		if (error != RET2_ENOMEM) {
			r->error = error;
			r->started = 1;
			commit_fill(r);
		}
		return error;
	}
	sources_waiting(r, &limit, &any);
	best = pick_event(r, any, limit);
	if (best == SIZE_MAX) {
		r->started = 1;
		commit_fill(r);
		if (r->pending.n != 0 || any || !all_ended(r))
			return RET2_AGAIN;
		return RET2_END;
	}
	free(r->current.owned);
	r->current = r->pending.item[best];
	r->pending.item[best] = r->pending.item[--r->pending.n];
	if (r->current.input)
		r->inputs[r->current.source].active = 0;
	r->started = 1;
	r->have_current = 1;
	hash_event(r, &r->current);
	commit_fill(r);
	out->t = r->current.t;
	out->round = r->current.round;
	out->src = r->current.src;
	out->seq = r->current.seq;
	out->data = r->current.data;
	out->len = r->current.len;
	return RET2_OK;
}

int
ret2_pending(const ret2 *r, int64_t *t)
{
	size_t i;
	int found = 0;
	int64_t best = 0;

	for (i = 0; i < r->pending.n; i++) {
		const event *e = &r->pending.item[i];

		if (e->input)
			continue;
		if (!found || e->t < best) {
			best = e->t;
			found = 1;
		}
	}
	if (!found)
		return RET2_END;
	*t = best;
	return RET2_OK;
}

int
ret2_fork(const ret2 *r, ret2 **out)
{
	ret2 *q;
	size_t i;
	int error;

	q = malloc(sizeof(*q));
	if (q == NULL)
		return RET2_ENOMEM;
	*q = *r;
	q->inputs = NULL;
	q->ninputs = q->inputs_cap = 0;
	q->emitters = NULL;
	q->nemitters = q->emitters_cap = 0;
	q->pending.item = NULL;
	q->pending.n = q->pending.cap = 0;
	q->current.data = NULL;
	q->current.owned = NULL;
	if (r->ninputs != 0) {
		q->inputs = malloc(r->ninputs * sizeof(*q->inputs));
		if (q->inputs == NULL)
			goto out;
		memcpy(q->inputs, r->inputs, r->ninputs * sizeof(*q->inputs));
		q->ninputs = q->inputs_cap = r->ninputs;
	}
	if (r->nemitters != 0) {
		q->emitters = malloc(r->nemitters * sizeof(*q->emitters));
		if (q->emitters == NULL)
			goto out;
		memcpy(q->emitters, r->emitters,
		    r->nemitters * sizeof(*q->emitters));
		q->nemitters = q->emitters_cap = r->nemitters;
	}
	if (r->pending.n != 0) {
		q->pending.item =
		    malloc(r->pending.n * sizeof(*q->pending.item));
		if (q->pending.item == NULL)
			goto out;
		q->pending.cap = r->pending.n;
	}
	for (i = 0; i < r->pending.n; i++) {
		error = event_copy(&q->pending.item[i], &r->pending.item[i]);
		if (error != RET2_OK)
			goto out;
		q->pending.n++;
	}
	if (r->have_current) {
		error = event_copy(&q->current, &r->current);
		if (error != RET2_OK)
			goto out;
	}
	*out = q;
	return RET2_OK;
out:
	ret2_free(q);
	return RET2_ENOMEM;
}

void
ret2_digest(const ret2 *r, unsigned char out[32])
{
	sha256 copy = r->hash;

	sha256_final(&copy, out);
}

const char *
ret2_strerror(int error)
{
	switch (error) {
	case RET2_OK:
		return "ok";
	case RET2_END:
		return "end";
	case RET2_AGAIN:
		return "no event ready";
	case RET2_ESTATE:
		return "input added after replay started";
	case RET2_ESRC:
		return "source already in use";
	case RET2_EPAST:
		return "emission precedes current event";
	case RET2_EROUND:
		return "feedback round overflow";
	case RET2_EORDER:
		return "input time decreased";
	case RET2_EREAD:
		return "input read failed";
	case RET2_ENOMEM:
		return "out of memory";
	case RET2_EINVALID:
		return "invalid flags";
	default:
		return "unknown error";
	}
}
