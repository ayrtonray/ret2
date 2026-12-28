# ret2 live log format

Version 1. All integers are little-endian, two's complement where signed, and
there is no padding.

## Header

The file starts with a 32-byte header:

| Offset | Size | Value |
|---|---|---|
| 0 | 8 | `72 65 74 32 6c 76 65 00` (`"ret2lve"`, NUL) |
| 8 | 4 | version, 1 |
| 12 | 4 | reserved, 0 |
| 16 | 8 | flags, 0 (durable fsync-on-record if bit 0 is added later) |
| 24 | 8 | reserved, 0 |

## Records

Each record is:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | record total length, including this field and CRC, little-endian |
| 4 | 1 | kind |
| 5 | 8 | `t` |
| 13 | 4 | `src` |
| 17 | 8 | payload length |
| 25 | n | payload |
| 25 + n | 4 | CRC-32 of bytes 0 through 24 + n, IEEE 802.3 polynomial, little-endian |

Record total length is `29 + n`, so the empty-payload record is 29 bytes.

Kinds:

- 1 `INPUT`: one input entry, payload bytes.
- 2 `BOUND`: a bound (`t`) for an input source.
- 3 `ACT_START`: an action ID `(t, round, src, seq)` in the payload, written
  before calling `act`.
- 4 `ACT_DONE`: the same ID payload, written after `act` succeeds.
- 5 `CHECKPOINT`: delivered event count (uint64) and trace digest (32 bytes) in
  the payload.

`ACT_START`/`ACT_DONE` payloads are 24 bytes: `t` (8), `round` (4), `src` (4),
`seq` (8).

## Stamping and timeouts

`feed` stamps an input with `max(clock, last_stamp + 1, highest bound)` in
nanoseconds, where `last_stamp` is the latest stamped or delivered input and
`highest bound` is the largest bound the driver has exposed. A value of
`INT64_MAX` overflows and fails with `EROUND`. The driver is event-loop
agnostic: `timeout` returns the milliseconds until the next pending emission
(or 0 when ready, -1 when none).

The driver passes action events to `step` first and then calls `act`; the event
key `(t, round, src, seq)` is the action ID. The action is logged with
`ACT_START` before the call and `ACT_DONE` after a successful call. Verification
replays inputs with actions disabled and compares the digest at every
checkpoint's delivered count, not only at the end.

## Recovery and durability

On open, an incomplete final record is discarded. A bad record anywhere else
is an error and is never skipped silently. Durations are not persisted in the
log; the driver reports action outcomes through `ACT_DONE`.

With fsync enabled, every record is synced before the operation it guards
(an `INPUT` before it can be delivered, `ACT_START` before the action call,
`ACT_DONE` after success). With fsync disabled, records are written to the
file but not synced except at checkpoints; a crash can lose any unsynced
records, so recovery may repeat actions or miss recent inputs. The receiving
system must deduplicate actions by ID; exactly-once execution is not claimed.

## Limits and out of scope

- Model compute time is zero in replay. Replay follows the recorded event and
  action log; if latency matters it must be represented by delaying emissions.
- Checkpoint parity proves that replay reproduces the logged trace. It does not
  prove that the live model was correct or realistic.
- Payloads are hashed as bytes. Different machines or compilers can produce
  different floating-point payload bytes and break parity; encode fixed,
  portable bytes.
- Recovery replays from the start of the log, so its cost grows with log
  length. Snapshots are out of scope.
- The driver is not a broker or network protocol stack. libuv, threads,
  distributed operation, snapshots and live audits are out of scope.
