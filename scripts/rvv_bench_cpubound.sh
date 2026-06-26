#!/bin/bash
# Parametric CPU-bound benchmark: server pinned to 1 core so server CPU is the
# bottleneck; also reports server CPU-time per million ops (transport-neutral).
# Usage: bench2.sh <bin> <label> <sthreads> <pipeline> <dsize> <clients> <hash>
set -u
BIN="$1"; LABEL="$2"; ST="$3"; PL="$4"; DS="$5"; CL="$6"; HASH="${7:-jenkins}"
PORT=11281
MT=/home/openkylin/nvme/github/memtier_benchmark/memtier_benchmark
PREFIX=$(printf 'k%.0s' $(seq 1 240))
KMAX=50000

pkill -f "memcached -p $PORT" 2>/dev/null; sleep 1
# Server gets cores 0..(ST-1); memtier gets the remaining cores.
SC=$(seq -s, 0 $((ST-1)))
taskset -c $SC "$BIN" -p $PORT -U 0 -t $ST -m 6144 -c 8192 \
        -o hash_algorithm=$HASH -d -P /tmp/bm2.pid
sleep 1
PID=$(cat /tmp/bm2.pid)

COMMON="-s 127.0.0.1 -p $PORT -P memcache_text --hide-histogram \
        --key-prefix=$PREFIX --key-maximum=$KMAX --key-pattern=R:R \
        --threads=6 --clients=$CL --pipeline=$PL --distinct-client-seed -d $DS"
taskset -c 2-7 $MT $COMMON --ratio=1:0 --key-pattern=S:S -n 500 >/dev/null 2>&1

cpu_of(){ awk '{print $14+$15}' /proc/$PID/stat; }   # utime+stime (jiffies)

run(){ # $1=ratio $2=tag
  local c0 c1 out ops
  c0=$(cpu_of)
  out=$(taskset -c 2-7 $MT $COMMON --ratio=$1 --test-time=15 2>&1)
  c1=$(cpu_of)
  ops=$(echo "$out" | awk '/^Totals/{print $2}')
  echo "$out" | awk -v t="$2" -v dc=$((c1-c0)) -v ops="$ops" \
    '/^Totals/{printf "  %-4s QPS=%12s  p50=%8s ms  p99=%8s ms  srvCPU=%d jiffies  CPU/Mops=%.1f\n", t, $2, $5, $6, dc, (ops>0? dc/(ops*15/1e6):0)}'
}
echo "== $LABEL  st=$ST pipe=$PL dsize=$DS clients=$CL hash=$HASH =="
run "1:0" SET
run "0:1" GET
kill "$PID" 2>/dev/null; sleep 1
