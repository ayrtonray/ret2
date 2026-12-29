# libret2

Deterministic, point-in-time replay of timestamped data, in ISO C99.

ret2 ("return to") feeds a model its historical inputs one event at a time, in
a fully specified order, so that it sees each item only once it was available.
The same inputs and the same model produce the same trace, byte for byte, and a
SHA-256 digest to prove it. The same model code can then run live, and its log
can be replayed and checked against what happened.

The library does not interpret payloads or time units. Prices, weather
observations and poker hands are all bytes with a timestamp.

- **No accidental lookahead.** Events are delivered in increasing
  `(t, round, src, seq)` order. The order in which inputs are added or arrive
  does not matter.
- **Defined feedback.** A reaction at the current time goes into a later
  *round*, after everything already due, like a delta cycle in VHDL.
- **Forks.** Copy a replay mid-run and try a different continuation.
- **Small.** The core is two C files, with no dependencies beyond the C library
  and no global state.

The behavior is defined by [SPEC.md](SPEC.md) (version 1, draft 2). The C
interface is not yet stable. libret2 is released under the [ISC License](LICENSE).

## Quick start

```sh
git clone https://github.com/ayrtonray/ret2
cd ret2
make
make test
```

This model emits a signal whenever a price reaches a new high. Save it as
`quick.c` in the repository root:

```c
#include <stdio.h>

#include "ret2.h"

enum { PRICE = 1, SIGNAL = 2 };

struct row {
	int64_t t;
	unsigned char v;
};

static struct row rows[] = {{10, 5}, {20, 7}, {20, 9}, {30, 4}};

/* Fetch entry seq of the input. */
static int
read_row(void *ctx, uint64_t seq, int64_t *t, const void **data, size_t *len)
{
	const struct row *r = ctx;

	if (seq >= sizeof(rows) / sizeof(rows[0]))
		return RET2_END;
	*t = r[seq].t;
	*data = &r[seq].v;
	*len = 1;
	return RET2_OK;
}

int
main(void)
{
	unsigned char digest[32], high = 0;
	ret2_event e;
	ret2 *r = ret2_new();
	size_t i;
	int rc;

	if (r == NULL)
		return 1;
	rc = ret2_input(r, PRICE, read_row, rows, RET2_STABLE);
	while (rc == RET2_OK && (rc = ret2_next(r, &e)) == RET2_OK) {
		unsigned char v = *(const unsigned char *)e.data;

		printf("t=%d round=%u src=%u seq=%d v=%u\n", (int)e.t,
		    (unsigned)e.round, (unsigned)e.src, (int)e.seq, v);
		if (e.src == PRICE && v > high) {
			high = v;
			rc = ret2_put(r, e.t, SIGNAL, &v, 1);
		}
	}
	if (rc != RET2_END) {
		fprintf(stderr, "replay: %s\n", ret2_strerror(rc));
		ret2_free(r);
		return 1;
	}
	ret2_digest(r, digest);
	for (i = 0; i < sizeof(digest); i++)
		printf("%02x", digest[i]);
	putchar('\n');
	ret2_free(r);
	return 0;
}
```

```sh
cc -std=c99 -I. -o quick quick.c libret2.a
./quick
```

```
t=10 round=0 src=1 seq=0 v=5
t=10 round=1 src=2 seq=0 v=5
t=20 round=0 src=1 seq=1 v=7
t=20 round=0 src=1 seq=2 v=9
t=20 round=1 src=2 seq=1 v=7
t=20 round=1 src=2 seq=2 v=9
t=30 round=0 src=1 seq=3 v=4
3575bfe5528a1208b654d257b3cf511ee02c0dce96477d2f80155f97985fe938
```

At `t=20` both prices arrive in round 0 before either signal in round 1. The
last line is the digest of the whole trace: change any event and it changes.

## Libraries

`make` builds three static libraries. Most programs need only the first.

| Library | Header | Requires | Purpose |
|---|---|---|---|
| `libret2.a` | `ret2.h` | ISO C99 | ordering, delivery, forks, digests |
| `libret2-io.a` | `io/ret2_io.h` | POSIX | memory-mapped input files and a writer |
| `libret2-live.a` | `live/ret2_live.h` | POSIX | live driver, durable log, verification |

Put `libret2.a` last when linking. There is no install target yet.

## Core API

| Function | Purpose |
|---|---|
| `ret2_new`, `ret2_free` | create and destroy a replay |
| `ret2_input` | add an input, before the first `ret2_next` |
| `ret2_next` | deliver the next event |
| `ret2_put` | emit an event at the current time or later |
| `ret2_pending` | time of the earliest pending emission |
| `ret2_fork` | copy the replay in its current state |
| `ret2_digest` | SHA-256 of the trace so far |
| `ret2_strerror` | describe a status code |

`ret2_next` returns `RET2_OK` with an event, `RET2_END` when nothing is left, or
`RET2_AGAIN` when an open input may still supply something earlier. Any other
value is an error; `RET2_EORDER` and `RET2_EREAD` are permanent for that replay.

Ownership rules:

- An event's `data` is valid until the next operation on the replay. With
  `RET2_STABLE` it is the pointer your read callback returned.
- Input payloads are copied unless the input was added with `RET2_STABLE`. Those
  pointers must then stay valid for the life of the replay and all its forks.
- `ret2_put` always copies its payload.
- `ret2_fork` copies everything the replay owns. It does not copy your model's
  state or a read callback's context.
- Different replays may be used from different threads if they do not share
  read contexts.
- Replay, callback and output pointers must not be null.

For digests that match across machines, encode payloads portably: fixed byte
order and no struct padding.

## Input files

`libret2-io.a` stores one input per file, with O(1) lookup by index. The format
is in [io/FORMAT.md](io/FORMAT.md). This fragment writes a file and replays it
without copying payloads:

```c
ret2_writer *w;
ret2_file *f;

ret2_writer_open(&w, "prices.r2");
ret2_writer_add(w, t, data, len);       /* t must not decrease */
ret2_writer_close(w);                   /* fsync and rename into place */

ret2_file_open(&f, "prices.r2");
ret2_input(r, PRICE, ret2_file_read, f, RET2_STABLE);
/* ... replay ... */
ret2_free(r);
ret2_file_close(f);                     /* after every replay and fork */
```

Check every return value in real code. If `ret2_writer_add` fails, the output is
discarded, but still call `ret2_writer_close` to free the writer; it returns the
same error. A failed write leaves any existing destination untouched.

Do not modify or truncate a file while it is mapped: later access may raise
`SIGBUS`, which the library does not catch. Network filesystems can also raise
it on I/O errors, so prefer local disks.

## Running live

`libret2-live.a` runs a model on inputs as they arrive. You supply two
callbacks:

- `step` receives each event and may call `ret2_put`. It is your model.
- `act` receives events from the sources you name as actions, and does something
  about them in the outside world.

Call `ret2_live_feed` when data arrives, then `ret2_live_run`.
`ret2_live_timeout` gives the delay to pass to `poll`, so the driver fits into
an existing event loop. The default clock is `CLOCK_REALTIME`, in nanoseconds.

Every input and action is logged. After a crash, reopening the log replays it to
rebuild the model's state. An action that started but was not recorded as done
is run again with `maybe_repeat` set, so **the receiver must deduplicate actions
by their `(t, round, src, seq)` key**. Pass `RET2_LIVE_FSYNC` to sync every
record; without it, a crash can lose recent ones.

`ret2_live_verify` replays a log with actions disabled and compares digests at
each checkpoint, which `ret2_live_close` writes. [examples/live.c](examples/live.c)
is a complete program that computes a moving average of numbers on stdin:

```sh
printf '1 2\n3\n' | ./examples/live live run.log
./examples/live verify run.log          # prints "verify ok"
```

The log format and recovery rules are in [live/LOG.md](live/LOG.md).

## Several inputs: a weather example

[examples/weather.c](examples/weather.c) replays two weather forecasts and the
observations that later test them. It learns each forecaster's bias and recent
error, and emits a blend that favors the better one:

```sh
./examples/weather                      # built-in synthetic data
./examples/weather obs.csv gfs.csv ecmwf.csv
./examples/weather -p                   # print every blend
```

The synthetic data only shows the mechanism; its scores say nothing about real
forecasts. To use real data, write one `available,valid,temperature` line per
entry, sorted by the first field, with times in Unix seconds and temperatures in
whole hundredths of a degree Celsius. `available` is when the data was
published, not when the forecast run started or what time it describes. Getting
that wrong leaks the future, and ret2 cannot tell. Use one forecast lead time
per file, and observations at the same valid times.

## What it does not guarantee

ret2 controls what it delivers, not what your process does. Determinism and
causality hold only if the model depends on nothing but delivered events: no
clock, no unseeded randomness, no opening the data set directly.

It cannot detect:

- data stamped earlier than it was really available;
- a model trained on data from the period being replayed;
- recorded inputs that the model's own actions would have changed;
- floating-point differences between machines or compilers.

It is not a sandbox. A mapped input file, including its future, is readable by
the whole process. [Section 8](SPEC.md#8-audit) of the specification defines an
audit for leaks, which changes future inputs and compares traces. It has no C
interface yet, but can be built from the functions above. A `CLEAN` result is
not proof.

## Testing

| Command | Runs |
|---|---|
| `make test` | specification test vectors, behavior, file and live tests |
| `make bench` | event and payload throughput for array and mapped inputs |
| `make check` | lint, CBMC and HOL4 |

`./bench_io 256` benchmarks a 256 MB payload instead of the default 64 MB.

`make check` uses the `slint` and `sprove` scripts in [tools/](tools), along
with `tools/cstyle.awk` and `tools/clang-format`. They still expect `cc`,
`clang-format`, `cppcheck`, `cbmc` and, for the HOL4 theory, `Holmake` to be
installed. The proofs are partial. The CBMC harnesses in [proof/](proof) check
short API sequences and one SHA-256 test vector, and the HOL4 theory in
[hol/](hol) covers how rounds are assigned. Neither proves the whole library
correct.

## Documentation

- [SPEC.md](SPEC.md): ordering, errors, trace encoding, guarantees, test vectors
- [io/FORMAT.md](io/FORMAT.md): input file format
- [live/LOG.md](live/LOG.md): live log format, recovery and durability
