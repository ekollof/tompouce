#!/bin/sh
# End-to-end latency matrix (docs/multiplayer.md §17.3): drives
# test_collab_flow through netem_proxy.py, one row per impairment, with
# the soak gate asserting the row target. Manual/nightly only: five rows
# at 120 s soak each plus the base suite take about a quarter of an hour.
# Not part of ctest (compare scripts/compare-audio.mjs).
#
# Usage: scripts/netem-matrix.sh [--seconds S] [--binary PATH]
#   S defaults to 120. Rows: lan, broadband, long, asymmetric, burst.
set -eu

root=$(CDPATH=; cd -- "$(dirname -- "$0")/.." && pwd)
seconds=120
binary="$root/build/tests/test_collab_flow"
while [ $# -gt 0 ]; do
    case "$1" in
        --seconds) seconds="$2"; shift 2;;
        --binary) binary="$2"; shift 2;;
        -h|--help)
            sed -n '2,10p' "$0"; exit 0;;
        *) echo "unknown argument $1" >&2; exit 1;;
    esac
done
case "$seconds" in
    ''|*[!0-9]*|"0") echo "seconds must be a positive integer" >&2; exit 1;;
esac
if [ ! -x "$binary" ]; then
    echo "no test binary at $binary" >&2; exit 1
fi

report=$(mktemp "${TMPDIR:-/tmp}/tompouce-matrix.XXXXXX")
status=$(mktemp "${TMPDIR:-/tmp}/tompouce-matrix-status.XXXXXX")
cleanup() { rm -f "$report" "$status"; }
trap cleanup EXIT INT TERM HUP

# name|netem|soak_max_off_us|soak_max_reanchors|min_off_us|notes
run_row() {
    log=$(mktemp "${TMPDIR:-/tmp}/tompouce-matrix-row.XXXXXX")
    if TOMPOUCE_NETEM="$2" TOMPOUCE_SOAK_SECONDS="$seconds" \
        TOMPOUCE_SOAK_MAX_OFF_US="$3" TOMPOUCE_SOAK_MAX_REANCHORS="$4" \
        "$binary" >"$log" 2>&1; then
        line=$(grep -h "flow: soak max" "$log" | tail -1)
        got=$(printf '%s' "$line" | sed -n 's/.*max off \([0-9][0-9]*\) us.*/\1/p')
        if [ -z "$got" ]; then
            printf 'FAIL %s: no soak report (%s)\n' "$1" "$6" | tee -a "$report"
            echo "FAIL $1" >>"$status"
        elif [ "$got" -lt "$5" ]; then
            printf 'FAIL %s: max off %s us below %s us (%s)\n' "$1" "$got" "$5" "$6" | tee -a "$report"
            echo "FAIL $1" >>"$status"
            printf '      report: %s\n' "$line" | tee -a "$report"
        else
            printf 'PASS %s: max off %s us (%s)\n' "$1" "$got" "$6" | tee -a "$report"
            printf '      report: %s\n' "$line" | tee -a "$report"
        fi
    else
        printf 'FAIL %s: gate tripped (%s)\n' "$1" "$6" | tee -a "$report"
        echo "FAIL $1" >>"$status"
        tail -5 "$log" | sed 's/^/      /' | tee -a "$report"
    fi
    rm -f "$log"
}

echo "netem end-to-end matrix: $seconds s soak per row"
run_row lan "0.5,0.5,0.2" 2000 1 0 "loopback baseline"
run_row broadband "20,20,5" 5000 1 0 "symmetric WAN legs"
run_row long "75,75,15" 10000 1 0 "intercontinental legs"
run_row asymmetric "30,60,5" 25000 1 5000 "bias near asym/2, never zero"
run_row burst "20,20,5,0,200,20,500" 5000 6 0 "500 ms stalls every 20 s"
echo "--- matrix report ---"
cat "$report"
if [ -s "$status" ]; then
    fails=$(grep -c . "$status")
    echo "$fails row(s) failed"
    exit 1
fi
echo "all rows passed"
