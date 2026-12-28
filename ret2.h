#ifndef RET2_H
#define RET2_H

#include <stddef.h>
#include <stdint.h>

typedef struct ret2 ret2;

typedef struct {
	int64_t t;
	uint32_t round, src;
	uint64_t seq;
	const void *data;
	size_t len;
} ret2_event;

enum {
	RET2_OK = 0,
	RET2_END,
	RET2_AGAIN,
	RET2_ESTATE,
	RET2_ESRC,
	RET2_EPAST,
	RET2_EROUND,
	RET2_EORDER,
	RET2_EREAD,
	RET2_ENOMEM,
	RET2_EINVALID,
	RET2_EVENT_BYTES = sizeof(ret2_event)
};

enum { RET2_STABLE = 1 };

/* Fetch entry seq. Return RET2_OK, RET2_END, RET2_AGAIN or RET2_EREAD.
 * Without RET2_STABLE, *data need only stay valid until the next call with
 * the same ctx. With RET2_STABLE, it must stay valid for the replay's life.
 * On RET2_AGAIN, *t is the bound B: entry seq does not exist yet and no later
 * entry of this input will have time earlier than B. Bounds must not decrease.
 */
typedef int (*ret2_read)(
    void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len);

ret2 *ret2_new(void);
void ret2_free(ret2 *r);
int ret2_input(
    ret2 *r, uint32_t src, ret2_read read, void *ctx, unsigned flags);
int ret2_put(ret2 *r, int64_t t, uint32_t src, const void *data, size_t len);
int ret2_next(ret2 *r, ret2_event *event);
int ret2_pending(const ret2 *r, int64_t *t);
int ret2_fork(const ret2 *r, ret2 **out);
void ret2_digest(const ret2 *r, unsigned char out[32]);
const char *ret2_strerror(int error);

#endif
