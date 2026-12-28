#ifndef RET2_LIVE_H
#define RET2_LIVE_H

#include <stddef.h>
#include <stdint.h>

#include "../ret2.h"

typedef int64_t (*ret2_clock)(void *ctx);
typedef int (*ret2_step)(void *model, const ret2_event *, ret2 *);
typedef int (*ret2_act)(void *ctx, const ret2_event *, int maybe_repeat);

typedef struct ret2_live ret2_live;

enum { RET2_LIVE_FSYNC = 1 };

/* Open or create a log, accept inputs whose src is in inputs[0..ninputs), and
 * deliver events from sources in actions[0..nactions) to act(). */
int ret2_live_open(ret2_live **out, const char *path, ret2_clock clock,
    void *clock_ctx, void *model, ret2_step step, ret2_act act, void *act_ctx,
    const uint32_t *inputs, size_t ninputs, const uint32_t *actions,
    size_t nactions, unsigned flags);
/* Stamp and log an input at max(clock, last_stamp + 1, highest bound). */
int ret2_live_feed(ret2_live *live, uint32_t src, const void *data, size_t len);
/* Deliver every event allowed by current bounds and timeouts. */
int ret2_live_run(ret2_live *live);
/* Milliseconds until the next timer, 0 if work is ready, or -1 if none. */
int ret2_live_timeout(const ret2_live *live);
/* Append a checkpoint and fsync the log. */
int ret2_live_close(ret2_live *live);

/* Replay an existing log with actions disabled and compare the digest at each
 * checkpoint's event count. Returns RET2_OK on parity. */
int ret2_live_verify(const char *path, ret2_step step, void *model,
    const uint32_t *inputs, size_t ninputs);

#endif
