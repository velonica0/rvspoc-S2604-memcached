#!/bin/sh
# RVSPOC S2604 - CPU-bound benchmark (run locally on the K3 / RVV host).
#
# Pins the memcached server to a small number of cores so server CPU is the
# bottleneck, then reports GET/SET QPS, p99, and a transport-neutral metric:
# server CPU-time per million ops (lower is better). This isolates the effect
# of the vectorized server code from network/loopback limits.
#
# Run once per binary (scalar baseline vs optimized) and compare. No SSH.
#
# Usage:
#   rvv_tests/rvv_bench_cpubound.sh [memcached-bin] [label] [sthreads] \
#                                 [pipeline] [dsize] [clients] [hash]
#   defaults: ./memcached  <bin>  1  64  2  64  jenkins
#
# Environment overrides:
#   MEMTIER  path to memtier_benchmark (else from $PATH)
#   PORT=11281  KMAX=50000  TIME=15
#
# Example (key-dominated GET, isolates hash+compare cost):
#   rvv_tests/rvv_bench_cpubound.sh ./memcached optimized 1 64 2 64 jenkins
set -u

# Resolve repo root from this script's location (for the default memcached bin).
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)   # rvv_tests/
REPO=$(CDPATH= cd -- "$HERE/.." && pwd)             # repo root

BIN="${1:-$REPO/memcached}"
LABEL="${2:-$BIN}"
ST="${3:-1}"          # server worker threads (== server cores pinned)
PL="${4:-64}"         # pipeline depth
DS="${5:-2}"          # value size (bytes); small -> key/hash dominated
CL="${6:-64}"         # memtier clients per thread
HASH="${7:-jenkins}"

MT="${MEMTIER:-$(command -v memtier_benchmark 2>/dev/null || true)}"
if [ -z "$MT" ] || [ ! -x "$MT" ]; then
    echo "error: memtier_benchmark not found; set MEMTIER=/path/to/it" >&2; exit 1
fi
if [ ! -x "$BIN" ]; then
    echo "error: memcached binary not found/executable: $BIN" >&2; exit 1
fi

PORT="${PORT:-11281}"
KMAX="${KMAX:-50000}"
TIME="${TIME:-15}"
PIDFILE="/tmp/rvv_bench_mc_${PORT}.pid"
PREFIX=$(printf 'k%.0s' $(seq 1 240))

NCPU=$(nproc 2>/dev/null || echo 1)
HAVE_TASKSET=0
command -v taskset >/dev/null 2>&1 && [ "$NCPU" -gt "$ST" ] && HAVE_TASKSET=1

if [ "$HAVE_TASKSET" -eq 1 ]; then
    SC=$(seq -s, 0 $((ST - 1)))                       # server cores: 0..ST-1
    CC=$(seq -s, "$ST" $((NCPU - 1)))                 # client cores: rest
    SRV="taskset -c $SC"; CLI="taskset -c $CC"
else
    SRV=""; CLI=""
fi

cleanup() { [ -f "$PIDFILE" ] && kill "$(cat "$PIDFILE")" 2>/dev/null; rm -f "$PIDFILE"; }
trap cleanup EXIT INT TERM

pkill -f "memcached -p $PORT" 2>/dev/null || true
sleep 1
# shellcheck disable=SC2086
$SRV "$BIN" -p "$PORT" -U 0 -t "$ST" -m 6144 -c 8192 \
        -o hash_algorithm="$HASH" -d -P "$PIDFILE"
sleep 1
PID=$(cat "$PIDFILE")

COMMON="-s 127.0.0.1 -p $PORT -P memcache_text --hide-histogram \
        --key-prefix=$PREFIX --key-maximum=$KMAX --key-pattern=R:R \
        --threads=6 --clients=$CL --pipeline=$PL --distinct-client-seed -d $DS"
# shellcheck disable=SC2086
$CLI "$MT" $COMMON --ratio=1:0 --key-pattern=S:S -n 500 >/dev/null 2>&1

cpu_of() { awk '{print $14+$15}' "/proc/$PID/stat"; }   # utime+stime (jiffies)

run() { # $1=ratio $2=tag
    c0=$(cpu_of)
    # shellcheck disable=SC2086
    out=$($CLI "$MT" $COMMON --ratio="$1" --test-time="$TIME" 2>&1)
    c1=$(cpu_of)
    ops=$(echo "$out" | awk '/^Totals/{print $2}')
    echo "$out" | awk -v t="$2" -v dc=$((c1 - c0)) -v ops="$ops" -v T="$TIME" \
        '/^Totals/{printf "  %-4s QPS=%12s  p50=%8s ms  p99=%8s ms  srvCPU=%dj  CPU/Mops=%.1f\n", \
                   t, $2, $5, $6, dc, (ops>0 ? dc/(ops*T/1e6) : 0)}'
}

echo "== $LABEL  st=$ST pipe=$PL dsize=$DS clients=$CL hash=$HASH (taskset=$HAVE_TASKSET) =="
run "1:0" SET
run "0:1" GET
