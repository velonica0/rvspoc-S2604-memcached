#!/bin/sh
# RVSPOC S2604 - loopback GET/SET benchmark (run locally on the K3 / RVV host).
#
# Measures GET and SET QPS + p99 over loopback for one memcached build.
# Run it once for the scalar-baseline binary and once for the optimized binary
# and compare. No SSH, no hardcoded paths.
#
# Usage:
#   rvv_tests/rvv_bench_loopback.sh [memcached-binary] [label] [hash_algorithm]
#
#   memcached-binary  default: ./memcached
#   label             default: the binary path
#   hash_algorithm    default: jenkins   (or: murmur3, xxh3)
#
# Environment overrides:
#   MEMTIER   path to memtier_benchmark (else taken from $PATH)
#   PORT=11280  DS=1024  KMAX=50000  TIME=15  THREADS=4  CLIENTS=32  PIPELINE=16
#
# Example:
#   make                                   # build ./memcached
#   rvv_tests/rvv_bench_loopback.sh ./memcached "optimized" murmur3
set -u

# Resolve the repo root from this script's location so the default memcached
# binary is found regardless of the current directory.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)   # rvv_tests/
REPO=$(CDPATH= cd -- "$HERE/.." && pwd)             # repo root

BIN="${1:-$REPO/memcached}"
LABEL="${2:-$BIN}"
HASH="${3:-jenkins}"

# --- locate tools (portable, no hardcoded install path) ---
MT="${MEMTIER:-$(command -v memtier_benchmark 2>/dev/null || true)}"
if [ -z "$MT" ] || [ ! -x "$MT" ]; then
    echo "error: memtier_benchmark not found." >&2
    echo "       install it or set MEMTIER=/path/to/memtier_benchmark" >&2
    exit 1
fi
if [ ! -x "$BIN" ]; then
    echo "error: memcached binary not found/executable: $BIN" >&2
    echo "       build it first (./autogen.sh && ./configure && make)" >&2
    exit 1
fi

PORT="${PORT:-11280}"
DS="${DS:-1024}"
KMAX="${KMAX:-50000}"
TIME="${TIME:-15}"
THREADS="${THREADS:-4}"
CLIENTS="${CLIENTS:-32}"
PIPELINE="${PIPELINE:-16}"
PIDFILE="/tmp/rvv_bench_mc_${PORT}.pid"

# ~240-byte key prefix; with the numeric id keys stay just under the 250B cap,
# so the assoc key-compare path is exercised on long keys.
PREFIX=$(printf 'k%.0s' $(seq 1 240))

# Optional CPU pinning: only if taskset exists and there are enough cores.
NCPU=$(nproc 2>/dev/null || echo 1)
if command -v taskset >/dev/null 2>&1 && [ "$NCPU" -ge 8 ]; then
    SRV="taskset -c 0-3"; CLI="taskset -c 4-7"
else
    SRV=""; CLI=""
fi

cleanup() { [ -f "$PIDFILE" ] && kill "$(cat "$PIDFILE")" 2>/dev/null; rm -f "$PIDFILE"; }
trap cleanup EXIT INT TERM

pkill -f "memcached -p $PORT" 2>/dev/null || true
sleep 1
# shellcheck disable=SC2086
$SRV "$BIN" -p "$PORT" -U 0 -t "$THREADS" -m 6144 -c 8192 \
        -o hash_algorithm="$HASH" -d -P "$PIDFILE"
sleep 1

COMMON="-s 127.0.0.1 -p $PORT -P memcache_text --hide-histogram \
        --key-prefix=$PREFIX --key-maximum=$KMAX --key-pattern=R:R \
        --threads=$THREADS --clients=$CLIENTS --pipeline=$PIPELINE \
        --distinct-client-seed -d $DS"

# Populate the whole key space first so GETs hit.
# shellcheck disable=SC2086
$CLI "$MT" $COMMON --ratio=1:0 --key-pattern=S:S -n 500 >/dev/null 2>&1

echo "============================================================"
echo " $LABEL  (hash=$HASH, key~245B, value=${DS}B, pipeline=$PIPELINE)"
echo "============================================================"
echo "---- SET (ratio 1:0) ----"
# shellcheck disable=SC2086
$CLI "$MT" $COMMON --ratio=1:0 --test-time="$TIME" 2>&1 | grep -E "^(Type|Sets|Totals)"
echo "---- GET (ratio 0:1) ----"
# shellcheck disable=SC2086
$CLI "$MT" $COMMON --ratio=0:1 --test-time="$TIME" 2>&1 | grep -E "^(Type|Gets|Totals)"
