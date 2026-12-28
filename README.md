# libret2

`libret2` implements version 1 of [`SPEC.md`](SPEC.md): deterministic timestamped
replay, feedback rounds, payload copying, independent forks, permanent input
errors, and SHA-256 digests of the canonical trace encoding.

It is ISO C99 and has no external dependencies or mutable global state. A
separate POSIX memory-mapped file reader and streaming writer live in
`libret2-io.a` (`io/ret2_io.h`, format in [`io/FORMAT.md`](io/FORMAT.md)).

## Build and test

```sh
make
make test
make check       # also runs lint, CBMC and HOL4 checks
make bench       # runs bench_io with the default 64 MB payload
```

Link `libret2.a` and include `ret2.h`. The public API is the interface in
Appendix A of the specification. Link `libret2-io.a` as well to use the file
reader/writer.

```c
ret2 *r = ret2_new();
ret2_event e;
int status;

/* Add all inputs here, then emit any events due before the replay starts. */
while ((status = ret2_next(r, &e)) == RET2_OK) {
	/* React to e with ret2_put as needed. */
}
if (status != RET2_END)
	fprintf(stderr, "replay: %s\n", ret2_strerror(status));
ret2_free(r);
```

Inputs must be added before the first `next` call. Unknown input flags fail
with `RET2_EINVALID`. Event pointers returned by `next` are owned by the replay
and remain valid until its next operation, unless the input was added with
`RET2_STABLE`: those payloads are not copied, and their pointers must stay
valid for the replay and all its forks. Every pointer passed to `put` is
copied before it returns. When `len` is nonzero, its payload pointer and a read
callback's returned data must be valid. Callbacks, output pointers, and replay
pointers must be non-null.

`fork` copies all replay-owned data, including pending payloads and the digest
state. Input callback contexts are not objects owned by the library; as in the
specification, copying process state and providing independent external context
where needed remains the caller's responsibility.

## Memory-mapped files

A `ret2_file` maps a completed file read-only and can be shared by replays,
forks, and threads while it remains open. Close it only after freeing every
replay and fork using it. Do not modify or truncate a mapped file: access may
then raise `SIGBUS`, which the library does not catch. Prefer local disks;
network filesystems can also raise `SIGBUS` on I/O errors. The mapping exposes
the whole file, including any future data, to the process; it is not isolation.

`ret2_file_read` returns pointers into the mapping, so add inputs that use it
with `RET2_STABLE` to avoid copying payloads. The writer streams payloads to a
temporary file in the destination directory, spills the index to a second
temporary file, fsyncs the completed file, and renames it into place; failure
removes the temporaries and leaves any existing destination unchanged.

`./bench_io [MB]` generates a file with the requested payload size (default 64)
and reports measured events/s and payload MB/s for an in-memory array reader and
the mmap reader. Both use `RET2_STABLE` and the core digest remains enabled,
since the core has no digest-disable option.

## Audit

Section 8 deliberately leaves the audit C interface open. Callers can implement
its five verdict steps by running base and alternative inputs through this API
and comparing events and their full keys and payloads. A `CLEAN` verdict is not
proof that a process cannot access future data.
