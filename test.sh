#!/bin/sh
# Run the specification, behavior, I/O and live tests.
set -eu

./test_ret2
./test_io
./live/test_live

tmp=$(mktemp -d "${TMPDIR:-/tmp}/ret2live.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
printf '1 2\n3\n4\n' | ./examples/live live "$tmp/live.log" >"$tmp/actions"
./examples/live verify "$tmp/live.log" | grep -qx 'verify ok'
./examples/live replay "$tmp/live.log" >/dev/null
if ./examples/live verify "$tmp/live.log" --bad >/dev/null 2>&1; then
	echo "verify --bad unexpectedly passed" >&2
	exit 1
fi
printf '10\n20\n' | ./examples/live live "$tmp/bad.log" --bad >/dev/null
if ./examples/live verify "$tmp/bad.log" >/dev/null 2>&1; then
	echo "bad log unexpectedly verified" >&2
	exit 1
fi
