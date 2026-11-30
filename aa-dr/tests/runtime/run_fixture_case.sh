#!/bin/sh
# An authored fixture can report exit 77 when its physical stimulus was
# inconclusive. Shared runs take one measurement. The reserved lane requires
# one conclusive attempt and retries only exit 77.
n=1
while :; do
    "$@"
    result=$?
    [ "$result" -eq 77 ] || exit "$result"
    [ "${MX5_PHYSICAL_LANE:-0}" = 1 ] || exit 0
    if [ "$n" -eq 3 ]; then
        echo "physical verdict undecided on all three attempts: $*" >&2
        exit 1
    fi
    echo "INCONCLUSIVE attempt $n/3: $*" >&2
    n=$((n + 1))
done
