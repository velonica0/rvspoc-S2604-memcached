/* -*- Mode: C; tab-width: 4; c-basic-offset: 4; indent-tabs-mode: nil -*- */
/*
 * RVSPOC S2604 - RISC-V Vector (RVV 1.0) acceleration for memcached.
 *
 * This module provides VLEN-adaptive vectorized implementations of the
 * memory and hashing primitives that dominate memcached's hot paths:
 *
 *   - rvv_memcpy   : vectorized memory copy        (Slab / item paths)
 *   - rvv_memset   : vectorized bulk zeroing       (Slab allocation)
 *   - rvv_memcmp   : vectorized comparison         (key lookup)
 *   - rvv_murmur3_x86_32 : streaming-vectorized MurmurHash3
 *   - rvv_assoc_find_chain : batched collision-chain key comparison
 *
 * All routines are written with RVV 1.0 intrinsics using vsetvl-based
 * loops, so the SAME binary adapts to VLEN = 128 / 256 / 512 (and any
 * other vlen) at runtime.  A runtime dispatch layer (see rvv_init())
 * selects the vector path only when the kernel advertises the 'V'
 * extension via the AT_HWCAP auxiliary vector, otherwise it transparently
 * falls back to the scalar / libc implementation.
 *
 * Original work for the RVSPOC S2604 challenge.  See VALIDATION.md.
 */
#ifndef RVV_H
#define RVV_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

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
 * "RVV 1.0 (VLEN=256)" or "scalar". Valid after rvv_init(). */
const char *rvv_backend_string(void);

/*
 * Vectorized primitives.  Each has identical semantics to its libc
 * counterpart and dispatches to scalar code when RVV is unavailable.
 */
void *rvv_memcpy(void *dst, const void *src, size_t n);
void *rvv_memset(void *dst, int c, size_t n);
int   rvv_memcmp(const void *a, const void *b, size_t n);

/*
 * Indexed-gather helper: out[i] = *(uint64_t *)addrs[i] for i in [0,n).
 * Uses RVV unordered indexed loads (vluxei) so the (cache-cold) first 8 key
 * bytes of many collision-chain nodes are fetched in one vector pass; used by
 * the batched assoc lookup. n is expected small (<= chain batch window).
 */
void  rvv_gather64(uint64_t *out, const uint64_t *addrs, size_t n);

/*
 * Streaming-vectorized MurmurHash3 (x86_32 variant, no seed) matching
 * memcached's MurmurHash3_x86_32() bit-for-bit.
 */
uint32_t rvv_murmur3_x86_32(const void *key, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* RVV_H */
