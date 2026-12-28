# libret2 specification

Version: 1, draft 2 (2026-12-29)
Author: Ayrton Ray King

libret2 replays timestamped data in a fully specified order, so that a process
under test receives each item only when it became available. This document
defines that order, the trace it produces, and a test for access to the future.

Two implementations that follow this document produce the same trace, byte for
byte, for the same inputs and the same process.

MUST, MUST NOT, SHOULD and MAY are used as in RFC 2119. Sections marked
*informative* impose no requirements.

## 1. Scope

The library orders, delivers and records events, and compares recorded runs. It
does not interpret payloads or define models, scores, time units, calendars,
file formats or trading rules.

## 2. Definitions

- **Time**: a signed 64-bit integer. Its unit and epoch belong to the caller.
  An event's time is when it becomes *visible*, not when the fact it describes
  occurred. The latter, if needed, belongs in the payload.
- **Source**: an unsigned 32-bit identifier. In one replay a source is either an
  *input* or an *emitter*, never both.
- **Input**: a finite, ordered sequence of (time, payload) entries supplied from
  outside the replay.
- **Emission**: an event the caller adds with `put`.
- **Process**: everything that reacts to delivered events by calling `put`:
  models, environments and scorers alike.
- **Payload**: zero or more bytes, opaque to the library.
- **Current event**: the event most recently delivered, if any.
- **Trace**: the sequence of all events delivered so far.

## 3. Order

### 3.1 Key

Every event has a key `(t, round, src, seq)`:

| Field | Type | Meaning |
|---|---|---|
| `t` | int64 | visibility time |
| `round` | uint32 | feedback step within one time |
| `src` | uint32 | source |
| `seq` | uint64 | position within the source, from 0 |

Keys compare lexicographically, field by field, as integers. Events MUST be
delivered in increasing key order.

### 3.2 Assigning keys

For an input entry, `round` is 0 and `seq` is its index in the input.

For an emission at time `t`:

- if there is no current event, or `t` is later than the current event's time,
  `round` is 0;
- if `t` equals the current event's time, `round` is the current event's round
  plus 1;
- if `t` is earlier than the current event's time, `put` fails with `EPAST`.

`seq` is the number of earlier successful emissions by that source.

*Informative.* Rounds work like delta cycles in VHDL. Everything already due at
a time is delivered before any same-time reaction to it. Without rounds, a
reaction from a low-numbered source would have to be placed before the event
that caused it.

### 3.3 Inputs

Times within an input MUST NOT decrease. Inputs MUST be added before the first
call to `next`. The order in which inputs are added MUST NOT affect the trace.

An input is read through a function from index to entry. It MUST return the same
entry each time it is asked for the same index. The library MAY read ahead, but
MUST NOT expose what it read to the process before delivery.

An input MAY be open rather than finite. Its read function may return `AGAIN`
with a bound B, meaning entry `seq` does not exist yet and no later entry of
that input will have a time earlier than B. Once an entry has been returned for
an index, that index MUST keep returning the same entry. Bounds given by one
input MUST NOT decrease. An entry earlier than a bound the same input already
gave is `EORDER`; a decreasing bound is also `EORDER`.

An input may be added with the `RET2_STABLE` flag. In that case, every payload
pointer returned by the read function MUST remain valid and unchanged for the
life of the replay and all its forks. The library MUST NOT copy such payloads.
Without `RET2_STABLE`, a returned pointer need only remain valid until the next
call to the read function with the same context, and the library copies the
payload before delivery. Unknown input flags fail with `EINVALID`.

## 4. Operations

- **input(src, read, flags)** adds an input. `flags` is zero or `RET2_STABLE`.
- **put(t, src, payload)** adds an emission. The library copies the payload.
- **next()** delivers the pending event with the smallest key and appends it to
  the trace. It MUST NOT deliver an event at time t unless t < B for every
  input currently returning `AGAIN`. If events may exist but none qualifies, it
  returns `AGAIN` and changes nothing. It returns `END` only when every input
  has ended and nothing is pending. `END` is not final: `put` MAY follow it,
  using the current event as usual.
- **pending()** returns the time of the earliest pending EMISSION, or `END` if
  there is none. It MUST never expose undelivered input entries.
- **fork()** returns an independent replay in the same state. The same later
  operations on either one MUST give the same results, and operations on one
  MUST NOT affect the other. Copying the process's own state is the caller's job.
- **digest()** returns the digest of the trace so far (section 6).

## 5. Errors

| Code | Raised by | Condition |
|---|---|---|
| `ESTATE` | input | `next` has already been called |
| `ESRC` | input | `src` is already an input or an emitter |
| `EINVALID` | input | unknown flags are set |
| `ESRC` | put | `src` is an input |
| `EPAST` | put | `t` is earlier than the current event's time |
| `EROUND` | put | `round` would exceed 2^32 - 1 |
| `EORDER` | next | an input's time or bound decreased, or an entry precedes a bound |
| `EREAD` | next | an input's read function failed |
| `AGAIN` | next | no event qualifies while an input is waiting for its bound |
| `ENOMEM` | any | memory could not be allocated |

If several conditions hold, the one listed first is reported. A failed operation
MUST leave the replay unchanged, except as stated below.

`EORDER` and `EREAD` are reported by the first `next` after the last good entry
of that input was delivered, or by the first `next` of all if there was none.
They are permanent: every later `next` MUST return the same error. If several
inputs fail at once, the one with the lowest `src` is reported.

`ENOMEM` is not permanent, and the operation MAY be retried.

## 6. Trace encoding

All integers are little-endian; `t` is two's complement. There is no padding.

Header, 16 bytes:

| Offset | Size | Value |
|---|---|---|
| 0 | 8 | `72 65 74 32 74 72 63 00` ("ret2trc", NUL) |
| 8 | 4 | version, 1 |
| 12 | 4 | reserved, 0 |

One record per delivered event, 32 bytes plus the payload:

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `t` |
| 8 | 4 | `round` |
| 12 | 4 | `src` |
| 16 | 8 | `seq` |
| 24 | 8 | payload length, *n* |
| 32 | *n* | payload |

The digest is the SHA-256 of the header followed by every record in order. A
trace saved to a file can therefore be checked with `sha256sum`.

Payload bytes are hashed as given. A caller who wants digests to match across
machines MUST encode payloads portably: fixed byte order, no struct padding.

## 7. Guarantees

A process is **closed** if each `put` it makes depends only on the events
delivered to it so far. Reading a clock, an unseeded random generator, or the
data set directly makes a process not closed.

1. **Order.** Keys in a trace strictly increase.
2. **Determinism.** The same inputs and the same closed process give the same
   trace.
3. **Causality.** Take two sets of inputs that agree on every entry with
   time < T. With the same closed process, their traces agree on every event
   with time < T.
4. **Arrival independence.** The trace depends on the entries of each input,
   not on when they became available or which bounds were given.

Guarantee 1 is unconditional. Guarantees 2, 3 and 4 require a closed process,
which the library cannot enforce. Audits require finite inputs so that every
entry is eventually available and a complete trace exists.

*Informative: why arrival independence holds.* Bounds only defer delivery; no
event is delivered while its time is at or beyond a current bound. The next
delivered event is therefore always the smallest-key event among those whose
entire input prefix has arrived, which is the same event an always-ready replay
would choose once all delayed entries exist. Induct on delivered keys: delayed
availability and changed bounds can postpone a choice or return `AGAIN`, but
cannot skip or reorder a smaller ready event, and cannot alter the emissions a
closed process makes from the same delivered trace.

*Informative: why causality holds.* Suppose both runs have delivered the same
events so far, all before T. A closed process has then made the same emissions.
The pending events before T are the same in both, so the smallest is too, and
the next delivery before T matches. By induction, all of them do.

### 7.1 Not guaranteed

- **Correct timestamps.** Data stamped earlier than it was really available
  leaks, and no part of this library can detect it.
- **Valid counterfactuals.** If the process's actions would have changed later
  inputs, replaying recorded inputs is not a valid experiment. The caller must
  supply an environment that simulates the response.
- **Clean models.** A model trained on data from after the replay period already
  contains the future.
- **Numerical reproducibility.** Floating-point results may differ between
  machines and compilers, and so may payloads built from them.

## 8. Audit

An audit looks for violations of guarantee 3. It takes a procedure that performs
a complete run on given inputs, a base set of inputs, an alternative set, and a
cut time T. Both sets MUST use the same sources.

Steps, stopping at the first verdict:

1. If the two sets differ on any entry with time < T, the verdict is `INVALID`.
2. Run the base inputs twice. If the traces differ, `NONDETERMINISTIC`.
3. Run the alternative inputs. If the traces differ on events with time < T,
   including in how many there are, `LEAK`. Report the zero-based index of the
   first difference.
4. If the emissions in the two complete traces are identical, `VACUOUS`: the
   change had no effect on the process, so nothing was tested.
5. Otherwise, `CLEAN`.

`CLEAN` means that this alternative at this cut exposed no leak. It is not proof
that none exists. Implementations MUST NOT describe it as proof, and SHOULD make
it easy to audit many cuts and alternatives.

The alternative data must reach every path by which the process could see the
future. A process that reads the original file directly, while only the replay
inputs are altered, will not be caught.

## 9. Test vectors

Events are written `t round src seq payload`, with the payload in hex and `-`
for empty. A conforming implementation MUST reproduce every trace and digest.

**V1. Empty.** No inputs and no emissions.

```
abf2f88fa77f4c8cb20a2a36003fc91251c70d5db07283e3fc9a36d035b99380
```

**V2. Ties.** Input 7 is (10, 61), (10, 62), (20, 63). Input 3 is (10, 64),
(20, 65). Adding the inputs in either order gives the same result.

```
10 0 3 0 64
10 0 7 0 61
10 0 7 1 62
20 0 3 1 65
20 0 7 2 63
809e6fdf3f5c53e46faeb271d360e1ff8a6dd2bf1a5dd7beae341db3bacb3e57
```

**V3. Rounds.** Input 5 is (1, 01), (1, 02), (2, 03). On an event from source 5,
the process puts the same payload at the same time from source 2. On an event
from any other source whose round is 1, it puts the same payload at the same
time from source 1, then at the next time (t + 1) from source 9.

```
1 0 5 0 01
1 0 5 1 02
1 1 2 0 01
1 1 2 1 02
1 2 1 0 01
1 2 1 1 02
2 0 5 2 03
2 0 9 0 01
2 0 9 1 02
2 1 2 2 03
2 2 1 2 03
3 0 9 2 03
806a35ccee18c0f2ebdb57cf41d01442e3b4bbcafc0120f7e3b4bce73e7661eb
```

**V4. Extremes.** Before the first `next`, put in this order: (2^63 - 1, source
2^32 - 1, empty), (0, source 0, empty), (-2^63, source 0, 00ff), (-1, source 0,
empty).

```
-9223372036854775808 0 0 1 00ff
-1 0 0 2 -
0 0 0 0 -
9223372036854775807 0 4294967295 0 -
af2c342975fd5c5732708eb0d8d4b752c5bc27e7dffde8d2677a4fb46fd4175c
```

**V5. Errors.** Input 1 is (5, empty), (4, empty).

| Step | Operation | Result |
|---|---|---|
| 1 | input 1 again | `ESRC` |
| 2 | put(0, source 1) | `ESRC` |
| 3 | put(0, source 2) | ok |
| 4 | input 2 | `ESRC` |
| 5 | next | (0, 0, 2, 0) |
| 6 | input 3 | `ESTATE` |
| 7 | next | (5, 0, 1, 0) |
| 8 | put(4, source 2) | `EPAST` |
| 9 | next | `EORDER` |
| 10 | next | `EORDER` |

## 10. Versioning

The version in the trace header changes whenever the same inputs and process
could give a different trace or digest. Library releases are numbered separately.

## Appendix A. C interface (informative, not yet stable)

ISO C99. All types are opaque except `ret2_event`. The library keeps no global
state. Different replays MAY be used from different threads, provided they do not
share read contexts.

```c
typedef struct ret2 ret2;

typedef struct {
	int64_t t;
	uint32_t round, src;
	uint64_t seq;
	const void *data;   /* next call, or replay lifetime with RET2_STABLE */
	size_t len;
} ret2_event;

/* Fetch entry seq. Return RET2_OK, RET2_END, RET2_AGAIN or RET2_EREAD.
 * On RET2_AGAIN, *t is a bound B: entry seq does not exist yet and no later
 * entry of this input will have time earlier than B.
 * Without RET2_STABLE, *data need only stay valid until the next call with
 * the same ctx. With RET2_STABLE, it must stay valid for the replay's life. */
typedef int (*ret2_read)(void *ctx, uint64_t seq,
                         int64_t *t, const void **data, size_t *len);

enum { RET2_STABLE = 1 };

ret2 *ret2_new(void);
void ret2_free(ret2 *);
int ret2_input(ret2 *, uint32_t src, ret2_read, void *ctx, unsigned flags);
int ret2_put(ret2 *, int64_t t, uint32_t src, const void *data, size_t len);
int ret2_next(ret2 *, ret2_event *);
int ret2_pending(const ret2 *, int64_t *t);
int ret2_fork(const ret2 *, ret2 **);
void ret2_digest(const ret2 *, unsigned char out[32]);
const char *ret2_strerror(int);
```

## Appendix B. Open questions (informative)

1. **Isolation.** Should version 1 define a protocol for running the process
   separately, with access only to delivered events? That would block direct
   reads of future data instead of testing for them. It needs more than ISO C.
2. **Live inputs.** Inputs may now be open through `AGAIN` bounds, and the
   trace is arrival independent. A live driver still needs to choose
   watermarks, persist an input/action log, and recover suspended runs; those
   operational details remain outside this specification. Audits still require
   finite inputs.
3. **Audit interface.** The C interface for section 8, including whether it
   forks at each cut rather than rerunning.
4. **Cancellation.** Removing a pending emission can be done today by having the
   process ignore it. Is that enough?
