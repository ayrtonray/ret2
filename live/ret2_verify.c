#define _POSIX_C_SOURCE 200809L

#include "ret2_live.h"
#include "ret2_live_log.h"

#include <fcntl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
	uint64_t count;
	unsigned char digest[32];
} checkpoint;

typedef struct {
	int64_t t;
	const void *data;
	size_t len;
} verify_item;

typedef struct {
	uint32_t src;
	verify_item *item;
	size_t n, cap;
} verify_input;

static int
verify_read(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	verify_input *in = ctx;

	if (seq >= in->n)
		return RET2_END;
	*t = in->item[seq].t;
	*data = in->item[seq].data;
	*len = in->item[seq].len;
	return RET2_OK;
}

static verify_input *
verify_find(verify_input *ins, size_t n, uint32_t src)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (ins[i].src == src)
			return &ins[i];
	return NULL;
}

static int
verify_add(verify_input *in, int64_t t, const void *data, size_t len)
{
	verify_item *p;

	if (in->n == in->cap) {
		size_t cap = in->cap ? in->cap * 2 : 8;

		if (cap > SIZE_MAX / sizeof(*p))
			return RET2_ENOMEM;
		p = realloc(in->item, cap * sizeof(*p));
		if (p == NULL)
			return RET2_ENOMEM;
		in->item = p;
		in->cap = cap;
	}
	in->item[in->n].t = t;
	in->item[in->n].data = data;
	in->item[in->n].len = len;
	in->n++;
	return RET2_OK;
}

static void
verify_free(verify_input *ins, size_t n)
{
	size_t i;

	if (ins == NULL)
		return;
	for (i = 0; i < n; i++)
		free(ins[i].item);
	free(ins);
}

static int
verify_fill(const unsigned char *log, size_t good, verify_input *vin,
    size_t ninputs, checkpoint **out, size_t *outn)
{
	size_t off, nck = 0, idx = 0;
	checkpoint *ck;

	for (off = LIVE_HEADER_SIZE; off < good;) {
		size_t rlen = live_get32(log + off);

		if (log[off + 4] == LIVE_REC_CHECKPOINT)
			nck++;
		off += rlen;
	}
	ck = calloc(nck ? nck : 1, sizeof(*ck));
	if (ck == NULL)
		return RET2_ENOMEM;
	for (off = LIVE_HEADER_SIZE; off < good;) {
		size_t rlen = live_get32(log + off);
		unsigned char kind = log[off + 4];
		int64_t t = (int64_t)live_get64(log + off + 5);
		uint32_t src = live_get32(log + off + 13);
		uint64_t plen = live_get64(log + off + 17);
		const unsigned char *payload = log + off + LIVE_REC_HEADER;

		if (kind == LIVE_REC_INPUT) {
			verify_input *vi = verify_find(vin, ninputs, src);
			int rc;

			if (vi == NULL) {
				free(ck);
				return RET2_EREAD;
			}
			rc = verify_add(vi, t, payload, (size_t)plen);
			if (rc != RET2_OK) {
				free(ck);
				return rc;
			}
		} else if (kind == LIVE_REC_CHECKPOINT) {
			ck[idx].count = live_get64(payload);
			memcpy(ck[idx].digest, payload + 8, 32);
			idx++;
		}
		off += rlen;
	}
	*out = ck;
	*outn = idx;
	return RET2_OK;
}

static int
check_checkpoint(const ret2 *r, const checkpoint *ck, size_t nck, size_t *cki,
    uint64_t delivered)
{
	unsigned char d[32];

	while (*cki < nck && ck[*cki].count < delivered)
		return RET2_EREAD;
	if (*cki >= nck || ck[*cki].count != delivered)
		return RET2_OK;
	ret2_digest(r, d);
	while (*cki < nck && ck[*cki].count == delivered) {
		if (memcmp(d, ck[*cki].digest, 32) != 0)
			return RET2_EREAD;
		(*cki)++;
	}
	return RET2_OK;
}

static int
verify_walk(
    ret2 *r, ret2_step step, void *model, const checkpoint *ck, size_t nck)
{
	ret2_event event;
	uint64_t delivered = 0;
	size_t cki = 0;
	int rc;

	rc = check_checkpoint(r, ck, nck, &cki, delivered);
	if (rc != RET2_OK || cki == nck)
		return rc;
	for (;;) {
		int status = ret2_next(r, &event);

		if (status == RET2_OK) {
			if (step != NULL) {
				rc = step(model, &event, r);
				if (rc != RET2_OK)
					return rc;
			}
			delivered++;
			rc = check_checkpoint(r, ck, nck, &cki, delivered);
			if (rc != RET2_OK || cki == nck)
				return rc;
			continue;
		}
		if (status == RET2_AGAIN || status == RET2_END)
			return cki == nck ? RET2_OK : RET2_EREAD;
		return status;
	}
}

int
ret2_live_verify(const char *path, ret2_step step, void *model,
    const uint32_t *inputs, size_t ninputs)
{
	unsigned char *log = NULL;
	size_t len, good, i, nck = 0;
	checkpoint *ck = NULL;
	verify_input *vin = NULL;
	ret2 *r = NULL;
	int rc;

	if (path == NULL || (ninputs != 0 && inputs == NULL))
		return RET2_EINVALID;
	if (live_read_file(path, &log, &len) != 0)
		return RET2_EREAD;
	if (live_validate_header(log, len, &good) != 0) {
		rc = RET2_EREAD;
		goto out;
	}
	vin = calloc(ninputs ? ninputs : 1, sizeof(*vin));
	r = ret2_new();
	if (vin == NULL || r == NULL) {
		rc = RET2_ENOMEM;
		goto out;
	}
	for (i = 0; i < ninputs; i++)
		vin[i].src = inputs[i];
	rc = verify_fill(log, good, vin, ninputs, &ck, &nck);
	if (rc != RET2_OK)
		goto out;
	if (nck == 0) {
		rc = RET2_EREAD;
		goto out;
	}
	for (i = 0; i < ninputs; i++) {
		rc = ret2_input(r, vin[i].src, verify_read, &vin[i], 0);
		if (rc != RET2_OK)
			goto out;
	}
	rc = verify_walk(r, step, model, ck, nck);
out:
	verify_free(vin, ninputs);
	free(ck);
	ret2_free(r);
	free(log);
	return rc;
}
