#!/bin/sh
# Compiles bytecode on several numbers of threads and checks that each makes what one thread makes, byte for byte: code,
# constants, function offsets, debug information, unwind table and static closures (HL_JIT_VERIFY, src/jit.c).
#
#   jit_threads.sh HL BYTECODE [ARGS...]    the program runs after each check, so give arguments with which it soon ends

set -eu

hl=$1
shift
output=$(mktemp "${TMPDIR:-/tmp}/hashlink-jit-threads.XXXXXX")
trap 'rm -f "$output"' EXIT HUP INT TERM

for threads in 1 2 3 8 32; do
	status=0
	HL_JIT_THREADS=$threads HL_JIT_VERIFY=1 "$hl" "$@" > "$output" 2>&1 || status=$?
	# The program's own exit code does not matter, but it has to get as far as running.
	if [ "$status" -ge 128 ] || ! grep 'HL_JIT_VERIFY: .* same as one thread' "$output"; then
		echo "$threads threads: failed ($status)" >&2
		cat "$output" >&2
		exit 1
	fi
done
