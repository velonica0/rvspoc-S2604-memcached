#!/bin/bash
# RVSPOC S2604 benchmark harness.
# Usage: bench.sh <memcached-binary> <label> [hash_algorithm]
set -u
BIN="$1"; LABEL="$2"; HASH="${3:-jenkins}"
PORT=11280
MT=/home/openkylin/nvme/github/memtier_benchmark/memtier_benchmark
# ~240-byte key prefix; with the numeric id keys stay just under the 250B cap.
PREFIX=$(printf 'k%.0s' $(seq 1 240))
DS=1024            # value size in bytes
KMAX=50000         # key space

pkill -f "memcached -p $PORT" 2>/dev/null; sleep 1
taskset -c 0-3 "$BIN" -p $PORT -U 0 -t 4 -m 6144 -c 8192 \
        -o hash_algorithm=$HASH -d -P /tmp/bm.pid
sleep 1
"$BIN" --version | head -1

COMMON="-s 127.0.0.1 -p $PORT -P memcache_text --hide-histogram \
        --key-prefix=$PREFIX --key-maximum=$KMAX --key-pattern=R:R \
        --threads=4 --clients=32 --pipeline=16 --distinct-client-seed -d $DS"

# Populate the whole key space first so GETs hit.
taskset -c 4-7 $MT $COMMON --ratio=1:0 --key-pattern=S:S -n 500 >/dev/null 2>&1

echo "============================================================"
echo " $LABEL  (hash=$HASH, key~245B, value=${DS}B, pipeline=16)"
echo "============================================================"
echo "---- SET (ratio 1:0) ----"
taskset -c 4-7 $MT $COMMON --ratio=1:0 --test-time=15 2>&1 \
    | grep -E "^(Sets|Totals|Type)"
echo "---- GET (ratio 0:1) ----"
taskset -c 4-7 $MT $COMMON --ratio=0:1 --test-time=15 2>&1 \
    | grep -E "^(Gets|Totals|Type)"

kill "$(cat /tmp/bm.pid)" 2>/dev/null
sleep 1
