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

./examples/weather | grep -qx 'digest 1f7ef4d35bfa84cb601f1f92eadbfa55f6d3a94393f8d55b7951e85b4cecc98a'
printf '# available,valid,temperature\n86410,86400,1000\n172810,172800,900\n' >"$tmp/obs.csv"
printf '20000,86400,1100\n100000,172800,1200\n' >"$tmp/gfs.csv"
printf '30000,86400,1000\n110000,172800,1000\n' >"$tmp/ecmwf.csv"
./examples/weather -p "$tmp/obs.csv" "$tmp/gfs.csv" "$tmp/ecmwf.csv" >"$tmp/blend"
# Changing data that arrives at the end must not change any earlier blend.
sed 's/,900$/,-900/' "$tmp/obs.csv" >"$tmp/obs2.csv"
./examples/weather -p "$tmp/obs2.csv" "$tmp/gfs.csv" "$tmp/ecmwf.csv" |
	cmp - "$tmp/blend"
test "$(wc -l <"$tmp/blend")" -eq 4
if ./examples/weather "$tmp/gfs.csv" "$tmp/blend" /dev/null/none >/dev/null 2>&1; then
	echo "weather accepted a missing file" >&2
	exit 1
fi
