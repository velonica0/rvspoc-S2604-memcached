/* -*- Mode: C; tab-width: 4; c-basic-offset: 4; indent-tabs-mode: nil -*- */
/*
 * RVSPOC S2604 - RISC-V Vector (RVV 1.0) acceleration for memcached.
 *
 * This module provides VLEN-adaptive vectorized implementations of the
 * memory and hashing primitives that dominate memcached's hot paths, behind
 * small runtime-dispatching wrappers:
 *
 *   vec_memcpy / vec_memset / vec_memcmp  - memory copy / bulk zero / compare
 *   vec_hash_murmur3                      - streaming-vectorized MurmurHash3
 *   vec_gather64                          - indexed gather for batched lookup
 *
 * The vec_* functions are tiny `static inline` dispatchers: they test
 * rvv_enabled and a size threshold and, only when worthwhile, call the
 * out-of-line rvv_*_impl vector routine; otherwise the libc/scalar path is
 * inlined directly at the call site (so small/fallback cases pay no extra
 * call). The rvv_*_impl routines are the real RVV 1.0 intrinsic kernels,
 * written with vsetvl loops so the SAME binary adapts to VLEN =
 * 128/256/512 (and any other vlen). rvv_init() probes the 'V' (and Zvbb)
 * extensions via AT_HWCAP / riscv_hwprobe and sets rvv_enabled.
 *
 * Original work for the RVSPOC S2604 challenge. See RVSPOC_S2604_REPORT.md.
 */
#ifndef RVV_H
#define RVV_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "murmur3_hash.h"   /* MurmurHash3_x86_32 - scalar fallback for the hash */

#ifdef __cplusplus
extern "C" {
#endif

/* Runtime state, populated by rvv_init(). Read-only after init. */
extern int      rvv_enabled;   /* 1 if the 'V' extension is usable        */
extern int      rvv_have_zvbb; /* 1 if the Zvbb (vector bit-manip) ext is usable */
extern size_t   rvv_vlenb;     /* VLEN in bytes (0 if unknown / disabled) */

/*
 * Probe for RVV support and initialise the runtime dispatch state.
 * Safe to call multiple times; idempotent.  Returns 1 if RVV is enabled.
 */
int rvv_init(void);

/* Human readable description of the active backend, e.g.
 * "RVV 1.0 (VLEN=256 bits, +Zvbb)" or "scalar". Valid after rvv_init(). */
const char *rvv_backend_string(void);

/*
 * Empirically measured crossover points on Spacemit K3 (VLEN=256, GCC 15.2):
 * below these sizes the scalar / libc path wins, so the dispatchers fall back
 * to avoid regressing memcached's many tiny keys/values. See the report.
 */
#define VEC_MEMCPY_MIN  96
#define VEC_MEMSET_MIN  96
#define VEC_MEMCMP_MIN  40
#define VEC_MURMUR_MIN  256

/*
 * Out-of-line RVV kernels (the real vector loops). Call them through the
 * vec_* inline dispatchers below rather than directly; they assume RVV is
 * available (callers guarantee rvv_enabled).
 */
void    *rvv_memcpy_impl(void *dst, const void *src, size_t n);
void    *rvv_memset_impl(void *dst, int c, size_t n);
int      rvv_memcmp_impl(const void *a, const void *b, size_t n);
uint32_t rvv_murmur3_impl(const void *key, size_t length);
void     rvv_gather64_impl(uint64_t *out, const uint64_t *addrs, size_t n);

/* ---- inline runtime-dispatching wrappers (the public API) ---- */

/* Vectorized memory copy (non-overlapping), else libc memcpy. */
static inline void *vec_memcpy(void *dst, const void *src, size_t n) {
    if (rvv_enabled && n >= VEC_MEMCPY_MIN)
        return rvv_memcpy_impl(dst, src, n);
    return memcpy(dst, src, n);
}

/* Vectorized bulk fill/zero, else libc memset. */
static inline void *vec_memset(void *dst, int c, size_t n) {
    if (rvv_enabled && n >= VEC_MEMSET_MIN)
        return rvv_memset_impl(dst, c, n);
    return memset(dst, c, n);
}

/* Vectorized comparison (libc-memcmp semantics), else libc memcmp. */
static inline int vec_memcmp(const void *a, const void *b, size_t n) {
    if (rvv_enabled && n >= VEC_MEMCMP_MIN)
        return rvv_memcmp_impl(a, b, n);
    return memcmp(a, b, n);
}

/*
 * Streaming-vectorized MurmurHash3 (x86_32, seedless), bit-for-bit identical
 * to MurmurHash3_x86_32(); vector path only above VEC_MURMUR_MIN where it pays
 * off, scalar upstream hash otherwise.
 */
static inline uint32_t vec_hash_murmur3(const void *key, size_t length) {
    if (rvv_enabled && length >= VEC_MURMUR_MIN)
        return rvv_murmur3_impl(key, length);
    return MurmurHash3_x86_32(key, length);
}

/*
 * Indexed gather: out[i] = *(uint64_t *)addrs[i]. Uses RVV unordered indexed
 * loads (vluxei) to fetch the (cache-cold) first 8 key bytes of many
 * collision-chain nodes in one vector pass; scalar loop otherwise.
 */
static inline void vec_gather64(uint64_t *out, const uint64_t *addrs, size_t n) {
    if (rvv_enabled) {
        rvv_gather64_impl(out, addrs, n);
        return;
    }
    for (size_t i = 0; i < n; i++)
        memcpy(&out[i], (const void *)(uintptr_t)addrs[i], sizeof(uint64_t));
}

#ifdef __cplusplus
}
#endif

#endif /* RVV_H */
