#!/bin/sh
set -eu

fencing=$1
scratch=$(mktemp -d "${TMPDIR:-/tmp}/gtrader-remote-fence.XXXXXX")
scratch=$(cd -P "$scratch" && pwd)
trap 'rm -rf "$scratch"' EXIT
authority="$scratch/authority"
request="$scratch/request"

expect() {
    expected_status=$1
    expected_reply=$2
    shift 2
    if reply=$("$@"); then
        status=0
    else
        status=$?
    fi
    if [ "$status" != "$expected_status" ] || [ "$reply" != "$expected_reply" ]; then
        printf 'Expected %s / %s, got %s / %s (%s)\n' \
            "$expected_status" "$expected_reply" "$status" "$reply" "$*" >&2
        exit 1
    fi
}

make_request() {
    # Both a NUL and a trailing newline must survive across the request pipe.
    printf '%s\000\n' "$4" | "$fencing" request "$1" 22 33 "$2" "$3" >"$request"
}

receive() {
    "$fencing" receive "$authority" 11 22 33 "$1" <"$request"
}

make_request 11 1 201 first
printf 'FENCE_SIM_V1 11 22 33 1 201\nfirst\000\n' >"$scratch/expected"
cmp "$request" "$scratch/expected"
expect 5 'UNAVAILABLE' receive 101
test ! -e "$authority"
expect 0 'READY' "$fencing" init "$authority" 11 22 33
expect 5 'UNAVAILABLE' "$fencing" init "$authority" 11 22 33
expect 0 'STATE 0 0 0' "$fencing" state "$authority" 11 22 33
expect 7 'TERM_MISMATCH' "$fencing" promote "$authority" 11 22 33 1 101
expect 0 'GRANTED 1 101' "$fencing" promote "$authority" 11 22 33 0 101
expect 0 'APPLIED' receive 101
expect 0 'REPLAY' receive 101
printf 'FENCE_SIM_V1 11 22 33 1 201\nfirst\000' >"$request"
expect 4 'CONFLICT' receive 101
make_request 11 1 201 first

expect 0 'GRANTED 2 102' "$fencing" promote "$authority" 11 22 33 1 102
expect 7 'TERM_MISMATCH' "$fencing" promote "$authority" 11 22 33 1 101
expect 3 'FENCED' receive 101
make_request 11 1 202 stale-attempt
expect 3 'FENCED' receive 101
make_request 11 2 202 current-term-wrong-owner
expect 3 'FENCED' receive 101
make_request 12 2 202 wrong-scope
expect 3 'FENCED' receive 102

make_request 11 2 201 first
expect 0 'REPLAY' receive 102
make_request 11 2 201 changed
expect 4 'CONFLICT' receive 102
make_request 11 2 202 successor
expect 0 'APPLIED' receive 102
expect 0 'STATE 2 102 2' "$fencing" state "$authority" 11 22 33

printf 'FENCE_SIM_V1 11 22 33 2 203\n' >"$request"
expect 6 'INVALID_REQUEST' receive 102
printf 'FENCE_SIM_V1 11 22 33 2 203' >"$request"
expect 6 'INVALID_REQUEST' receive 102
printf 'FENCE_SIM_V2 11 22 33 2 203\nx' >"$request"
expect 6 'INVALID_REQUEST' receive 102
printf 'FENCE_SIM_V1 11 22 33 18446744073709551616 203\nx' >"$request"
expect 6 'INVALID_REQUEST' receive 102
printf 'FENCE_SIM_V1 11 22 33 2 203 102\nx' >"$request"
expect 6 'INVALID_REQUEST' receive 102
printf 'FENCE_SIM_V1%0160d\nx' 0 >"$request"
expect 6 'INVALID_REQUEST' receive 102

printf 'FENCE_SIM_V1 11 22 33 2 203\n%01025d' 0 >"$request"
expect 6 'INVALID_REQUEST' receive 102
printf 'FENCE_SIM_V1 11 22 33 2 203\n%01024d' 0 >"$request"
expect 0 'APPLIED' receive 102
expect 0 'STATE 2 102 3' "$fencing" state "$authority" 11 22 33

# Concurrent administrative processes share the CAS and the on-disk lock.
race_promote() {
    if "$fencing" promote "$authority" 11 22 33 2 "$1" >"$scratch/result-$1"; then
        printf '0\n' >>"$scratch/result-$1"
    else
        printf '%s\n' "$?" >>"$scratch/result-$1"
    fi
}
race_promote 103 &
first_pid=$!
race_promote 104 &
second_pid=$!
wait "$first_pid"
wait "$second_pid"
case "$(cat "$scratch/result-103")|$(cat "$scratch/result-104")" in
    "$(printf 'GRANTED 3 103\n0|TERM_MISMATCH\n7')")
        expect 0 'STATE 3 103 3' "$fencing" state "$authority" 11 22 33 ;;
    "$(printf 'TERM_MISMATCH\n7|GRANTED 3 104\n0')")
        expect 0 'STATE 3 104 3' "$fencing" state "$authority" 11 22 33 ;;
    *)
        cat "$scratch/result-103" "$scratch/result-104" >&2
        exit 1 ;;
esac
