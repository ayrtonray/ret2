/* Blend two weather forecasts, learning from observations as they arrive.
 *
 * Each input has its own src. An event's time is when the data became
 * available; the time it describes is in the payload, which is an int64 valid
 * time followed by an int32 temperature in 0.01 C, both little-endian. Times
 * are Unix seconds. All arithmetic is on integers, so that the digest is the
 * same on every machine. */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ret2.h"

#define HOUR 3600
#define DAY (24 * HOUR)
#define MAX_TIME 253402300799LL /* end of year 9999 */
#define MAX_TEMP 10000
#define PAYLOAD 12
#define NSLOTS 1024
#define SCALE 256 /* fixed-point scale of learned values */
#define RATE 8    /* larger learns more slowly */

/* Synthetic data */
#define START 1767225600LL /* 2026-01-01 00:00 UTC */
#define STEPS 360          /* 90 days, every 6 hours */

enum { OBS = 1, GFS = 2, ECMWF = 3, BLEND = 10 };
enum { NMODELS = 2, NINPUTS = 3 };
enum { S_GFS, S_ECMWF, S_BLEND, S_YESTERDAY, NSCORES };

typedef struct {
	int64_t t;
	unsigned char p[PAYLOAD];
} row;

typedef struct {
	row *item;
	size_t n, cap;
} rows;

/* What is known about one valid time */
typedef struct {
	int64_t valid;
	int32_t obs, blend, fc[NMODELS];
	int used, have_obs, have_fc[NMODELS];
} slot;

typedef struct {
	slot slots[NSLOTS];
	int64_t bias[NMODELS], err[NMODELS]; /* times SCALE */
	int64_t total[NSCORES], nscored;     /* sums of absolute error */
} model;

static void
encode(unsigned char p[PAYLOAD], int64_t valid, int32_t temp)
{
	uint64_t v = (uint64_t)valid;
	uint32_t x = (uint32_t)temp;
	int i;

	for (i = 0; i < 8; i++)
		p[i] = (unsigned char)(v >> (8 * i));
	for (i = 0; i < 4; i++)
		p[8 + i] = (unsigned char)(x >> (8 * i));
}

static void
decode(const unsigned char *p, int64_t *valid, int32_t *temp)
{
	uint64_t v = 0;
	uint32_t x = 0;
	int i;

	for (i = 0; i < 8; i++)
		v |= (uint64_t)p[i] << (8 * i);
	for (i = 0; i < 4; i++)
		x |= (uint32_t)p[8 + i] << (8 * i);
	*valid = (int64_t)v;
	*temp = (int32_t)x;
}

static int64_t
magnitude(int64_t x)
{
	return x < 0 ? -x : x;
}

static slot *
slot_find(model *m, int64_t valid)
{
	size_t i;

	for (i = 0; i < NSLOTS; i++)
		if (m->slots[i].used && m->slots[i].valid == valid)
			return &m->slots[i];
	return NULL;
}

/* Find or create a slot, replacing the oldest when all are in use. */
static slot *
slot_get(model *m, int64_t valid)
{
	slot *s = slot_find(m, valid);
	size_t i;

	if (s != NULL)
		return s;
	s = &m->slots[0];
	for (i = 0; i < NSLOTS && s->used; i++)
		if (!m->slots[i].used || m->slots[i].valid < s->valid)
			s = &m->slots[i];
	memset(s, 0, sizeof(*s));
	s->valid = valid;
	s->used = 1;
	return s;
}

/* Remove each model's bias, then weight it by 1 / recent error. */
static int32_t
make_blend(const model *m, const slot *s)
{
	int64_t sum = 0, weights = 0, w;
	int i;

	for (i = 0; i < NMODELS; i++) {
		if (!s->have_fc[i])
			continue;
		w = (1 << 24) / (m->err[i] + SCALE);
		sum += w * ((int64_t)s->fc[i] * SCALE - m->bias[i]);
		weights += w;
	}
	return (int32_t)(sum / weights / SCALE);
}

static int
on_forecast(model *m, const ret2_event *e, ret2 *r)
{
	unsigned char p[PAYLOAD];
	int64_t valid;
	int32_t temp;
	slot *s;
	int i = e->src == GFS ? 0 : 1;

	decode(e->data, &valid, &temp);
	if (e->t >= valid)
		return RET2_OK; /* too late to be a forecast */
	s = slot_get(m, valid);
	s->fc[i] = temp;
	s->have_fc[i] = 1;
	s->blend = make_blend(m, s);
	encode(p, valid, s->blend);
	return ret2_put(r, e->t, BLEND, p, sizeof(p));
}

static void
on_observation(model *m, const ret2_event *e)
{
	const slot *before;
	int64_t valid, d;
	int32_t temp;
	slot *s;
	int i;

	decode(e->data, &valid, &temp);
	s = slot_get(m, valid);
	if (s->have_obs)
		return;
	s->obs = temp;
	s->have_obs = 1;

	/* Compare only where every method made a forecast. */
	before = slot_find(m, valid - DAY);
	if (s->have_fc[0] && s->have_fc[1] && before != NULL &&
	    before->have_obs) {
		m->total[S_GFS] += magnitude((int64_t)s->fc[0] - temp);
		m->total[S_ECMWF] += magnitude((int64_t)s->fc[1] - temp);
		m->total[S_BLEND] += magnitude((int64_t)s->blend - temp);
		m->total[S_YESTERDAY] += magnitude((int64_t)before->obs - temp);
		m->nscored++;
	}
	for (i = 0; i < NMODELS; i++) {
		if (!s->have_fc[i])
			continue;
		d = ((int64_t)s->fc[i] - temp) * SCALE - m->bias[i];
		m->bias[i] += d / RATE;
		m->err[i] += (magnitude(d) - m->err[i]) / RATE;
	}
}

static int
replay(ret2 *r, model *m, int print)
{
	ret2_event e;
	int64_t valid;
	int32_t temp;
	int rc;

	while ((rc = ret2_next(r, &e)) == RET2_OK) {
		if (e.len != PAYLOAD)
			return RET2_EREAD;
		if (e.src == OBS) {
			on_observation(m, &e);
		} else if (e.src == GFS || e.src == ECMWF) {
			rc = on_forecast(m, &e, r);
			if (rc != RET2_OK)
				return rc;
		} else if (print) {
			decode(e.data, &valid, &temp);
			printf("%" PRId64 ",%" PRId64 ",%" PRId32 "\n", e.t,
			    valid, temp);
		}
	}
	return rc == RET2_END ? RET2_OK : rc;
}

static int
read_row(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	rows *in = ctx;

	if (seq >= in->n)
		return RET2_END;
	*t = in->item[seq].t;
	*data = in->item[seq].p;
	*len = PAYLOAD;
	return RET2_OK;
}

static int
add_row(rows *in, int64_t t, int64_t valid, int32_t temp)
{
	row *p;

	if (in->n == in->cap) {
		size_t cap = in->cap == 0 ? 256 : in->cap * 2;

		if (cap > SIZE_MAX / sizeof(*p))
			return -1;
		p = realloc(in->item, cap * sizeof(*p));
		if (p == NULL)
			return -1;
		in->item = p;
		in->cap = cap;
	}
	in->item[in->n].t = t;
	encode(in->item[in->n].p, valid, temp);
	in->n++;
	return 0;
}

/* Parse one integer in [min, max] followed by the character end. */
static int
parse_field(char **s, char end, int64_t min, int64_t max, int64_t *out)
{
	char *stop;
	long long v;

	errno = 0;
	v = strtoll(*s, &stop, 10);
	if (stop == *s || errno != 0 || *stop != end || v < min || v > max)
		return -1;
	*s = stop + 1;
	*out = v;
	return 0;
}

/* Skip a comment line that may be too long for the line buffer. */
static int
skip_comment(FILE *f, int long_line)
{
	char extra[128];

	while (long_line) {
		size_t len;

		if (fgets(extra, sizeof(extra), f) == NULL)
			return ferror(f) ? -1 : 1;
		len = strlen(extra);
		long_line = len > 0 && extra[len - 1] != '\n';
	}
	return 0;
}

/* Read "available,valid,temperature" lines; # starts a comment line. */
static int
load_csv(const char *path, rows *in)
{
	char line[128];
	int64_t t, valid, temp;
	char *s;
	unsigned long n = 0;
	int rc = 0;
	FILE *f = fopen(path, "r");

	if (f == NULL) {
		perror(path);
		return -1;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		size_t len = strlen(line);
		int long_line =
		    len == sizeof(line) - 1 && line[len - 1] != '\n';

		n++;
		if (line[0] == '#') {
			int done = skip_comment(f, long_line);

			if (done < 0) {
				perror(path);
				rc = -1;
				break;
			}
			if (done > 0)
				break;
			continue;
		}
		if (long_line) {
			fprintf(stderr, "%s:%lu: bad line\n", path, n);
			rc = -1;
			break;
		}
		line[strcspn(line, "\r\n")] = '\0';
		s = line;
		if (parse_field(&s, ',', 0, MAX_TIME, &t) != 0 ||
		    parse_field(&s, ',', 0, MAX_TIME, &valid) != 0 ||
		    parse_field(&s, '\0', -MAX_TEMP, MAX_TEMP, &temp) != 0) {
			fprintf(stderr, "%s:%lu: bad line\n", path, n);
			rc = -1;
		} else if (add_row(in, t, valid, (int32_t)temp) != 0) {
			fprintf(stderr, "%s: out of memory\n", path);
			rc = -1;
		}
		if (rc != 0)
			break;
	}
	if (rc == 0 && ferror(f)) {
		perror(path);
		rc = -1;
	}
	if (fclose(f) != 0) {
		perror(path);
		rc = -1;
	}
	return rc;
}

/* Return a repeatable pseudo-random number in [-range, range]. */
static int32_t
noise(uint64_t *state, int32_t range)
{
	*state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
	return (int32_t)((*state >> 33) % (uint64_t)(2 * range + 1)) - range;
}

/* Invent weather, one forecaster that runs warm and one that is better.
 * Forecasts are made 24 hours ahead and published 5 or 7 hours later;
 * observations are reported after 10 minutes. */
static int
synthesize(rows in[NINPUTS])
{
	static const int32_t daily[4] = {-300, -450, 350, 200};
	uint64_t seed = 1;
	int32_t front = 0;
	int i;

	for (i = 0; i < STEPS; i++) {
		int64_t valid = START + (int64_t)i * 6 * HOUR;
		int32_t truth, gfs, ecmwf;

		front = front * 9 / 10 + noise(&seed, 250);
		truth = 500 + 2 * i + daily[i % 4] + front;
		gfs = truth + 120 + noise(&seed, 150) + noise(&seed, 150);
		ecmwf = truth - 40 + noise(&seed, 100) + noise(&seed, 100);
		if (add_row(&in[0], valid + 600, valid, truth) != 0 ||
		    add_row(&in[1], valid - 19 * HOUR, valid, gfs) != 0 ||
		    add_row(&in[2], valid - 17 * HOUR, valid, ecmwf) != 0) {
			fprintf(stderr, "weather: out of memory\n");
			return -1;
		}
	}
	return 0;
}

static void
report(const model *m, const ret2 *r)
{
	static const char *const names[NSCORES] = {
	    "gfs", "ecmwf", "blend", "yesterday"};
	unsigned char digest[32];
	size_t i;

	printf("forecasts scored: %" PRId64 "\n", m->nscored);
	for (i = 0; i < NSCORES; i++) {
		int64_t mean =
		    m->nscored == 0
		        ? 0
		        : (m->total[i] + m->nscored / 2) / m->nscored;

		printf("%-9s  mean error %" PRId64 ".%02" PRId64 " C\n",
		    names[i], mean / 100, mean % 100);
	}
	ret2_digest(r, digest);
	printf("digest ");
	for (i = 0; i < sizeof(digest); i++)
		printf("%02x", digest[i]);
	putchar('\n');
}

static int
run(rows in[NINPUTS], int print)
{
	static const uint32_t src[NINPUTS] = {OBS, GFS, ECMWF};
	static model m;
	ret2 *r = ret2_new();
	int i, rc = RET2_OK;

	if (r == NULL) {
		fprintf(stderr, "weather: out of memory\n");
		return 1;
	}
	for (i = 0; i < NMODELS; i++)
		m.err[i] = 200 * SCALE; /* assume 2 C until we know better */
	for (i = 0; i < NINPUTS && rc == RET2_OK; i++)
		rc = ret2_input(r, src[i], read_row, &in[i], RET2_STABLE);
	if (rc == RET2_OK)
		rc = replay(r, &m, print);
	if (rc != RET2_OK)
		fprintf(stderr, "weather: %s\n", ret2_strerror(rc));
	else if (!print)
		report(&m, r);
	ret2_free(r);
	return rc == RET2_OK ? 0 : 1;
}

int
main(int argc, char **argv)
{
	rows in[NINPUTS] = {{NULL, 0, 0}, {NULL, 0, 0}, {NULL, 0, 0}};
	int i, print, rc = 0;

	print = argc > 1 && strcmp(argv[1], "-p") == 0;
	argc -= print;
	argv += print;
	if (argc != 1 && argc != 1 + NINPUTS) {
		fprintf(stderr,
		    "usage: weather [-p] [OBS.csv GFS.csv ECMWF.csv]\n"
		    "  -p  print each blend as available,valid,temperature\n");
		return 2;
	}
	if (argc == 1)
		rc = synthesize(in);
	for (i = 0; i < NINPUTS && argc > 1 && rc == 0; i++)
		rc = load_csv(argv[i + 1], &in[i]);
	rc = rc == 0 ? run(in, print) : 1;
	for (i = 0; i < NINPUTS; i++)
		free(in[i].item);
	if (fflush(stdout) != 0) {
		perror("weather");
		rc = 1;
	}
	return rc;
}
