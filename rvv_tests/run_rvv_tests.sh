#!/bin/sh
# RVSPOC S2604 - build & run the RVV correctness self-test and microbenchmark
# locally on a RISC-V (RVV 1.0) host such as the Spacemit K3.
#
# Self-contained: resolves the repo root from this script's own location, so it
# works from any directory and needs no SSH / preinstalled paths:
#   rvv_tests/run_rvv_tests.sh
#
# Environment overrides:
#   CC      compiler (default: gcc)
#   MARCH   target arch (default: auto-detect rv64gcv_zvbb, fall back rv64gcv)
#   OUTDIR  where to place the built test binaries (default: a temp dir)
set -eu

CC="${CC:-gcc}"
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)   # rvv_tests/
REPO=$(CDPATH= cd -- "$HERE/.." && pwd)             # repo root (rvv.c lives here)

# Pick the richest -march the toolchain accepts (Zvbb is used by the hash).
if [ -n "${MARCH:-}" ]; then
    :
elif echo 'int main(void){return 0;}' | "$CC" -march=rv64gcv_zvbb -x c - -o /dev/null 2>/dev/null; then
    MARCH=rv64gcv_zvbb
elif echo 'int main(void){return 0;}' | "$CC" -march=rv64gcv -x c - -o /dev/null 2>/dev/null; then
    MARCH=rv64gcv
else
    echo "error: $CC does not accept -march=rv64gcv (need an RVV 1.0 toolchain)" >&2
    exit 1
fi

OUTDIR="${OUTDIR:-$(mktemp -d)}"
mkdir -p "$OUTDIR"
# kernels + scalar MurmurHash fallback live in the repo root; -I"$REPO" lets the
# test sources find rvv.h / murmur3_hash.h.
KSRC="$REPO/rvv.c $REPO/murmur3_hash.c"

echo "## CC=$CC  -march=$MARCH  repo=$REPO  outdir=$OUTDIR"
echo
echo "== correctness self-test =="
# shellcheck disable=SC2086
"$CC" -O3 -march="$MARCH" -I"$REPO" "$HERE/rvv_selftest.c" $KSRC -o "$OUTDIR/rvv_selftest"
"$OUTDIR/rvv_selftest"

echo
echo "== microbenchmark (kernel vs scalar/libc) =="
# shellcheck disable=SC2086
"$CC" -O3 -march="$MARCH" -I"$REPO" "$HERE/rvv_bench.c" $KSRC -o "$OUTDIR/rvv_bench"
"$OUTDIR/rvv_bench"
