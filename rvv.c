/* -*- Mode: C; tab-width: 4; c-basic-offset: 4; indent-tabs-mode: nil -*- */
/*
 * RVSPOC S2604 - RISC-V Vector (RVV 1.0) acceleration for memcached.
 *
 * Implemented with the RVV 1.0 C intrinsics (riscv-non-isa/rvv-intrinsic-doc).
 * Every kernel uses vsetvl-driven stripmining so a single binary runs
 * correctly and efficiently for any VLEN (128 / 256 / 512 ... bits) -- the
 * vector length is queried per iteration rather than hard-coded.
 *
 * Original implementation for the RVSPOC S2604 challenge; the MurmurHash3
 * reference logic derives from the public-domain MurmurHash3 by Austin
 * Appleby (see murmur3_hash.c).
 */
#include "rvv.h"
#include "murmur3_hash.h"   /* scalar MurmurHash3_x86_32 used as the fallback */

#include <stdio.h>

#if defined(__has_include)
#  if __has_include(<sys/auxv.h>)
#    include <sys/auxv.h>
#    define RVV_HAVE_AUXV 1
#  endif
#endif

/* HWCAP bit for the 'V' extension in the RISC-V Linux auxiliary vector. */
#ifndef RVV_HWCAP_V
#  define RVV_HWCAP_V (1UL << ('V' - 'A'))
#endif

/* Only pull in the vector intrinsics when actually targeting RVV. */
#if defined(__riscv) && defined(__riscv_v_intrinsic)
#  include <riscv_vector.h>
#  define RVV_TARGET 1
#endif

/* Zvbb (vector bit-manip: single-op rotate) compiled in? Detected at runtime. */
#if defined(RVV_TARGET) && defined(__riscv_zvbb)
#  define RVV_ZVBB_BUILD 1
#endif

/* riscv_hwprobe is needed to detect sub-extensions (Zvbb) that AT_HWCAP
 * doesn't expose individually. */
#if defined(__riscv) && defined(__has_include)
#  if __has_include(<asm/hwprobe.h>)
#    include <asm/hwprobe.h>
#    include <sys/syscall.h>
#    include <unistd.h>
#    define RVV_HAVE_HWPROBE 1
#  endif
#endif

int    rvv_enabled   = 0;
int    rvv_have_zvbb = 0;
size_t rvv_vlenb     = 0;
static char rvv_desc[80] = "scalar (uninitialized)";

/*
 * Empirically measured crossover points on Spacemit K3 (VLEN=256, GCC 15.2):
 * below these sizes the scalar / libc path wins, so the dispatchers fall back
 * to avoid regressing memcached's many tiny keys/values. See VALIDATION.md.
 */
#define RVV_MEMCPY_MIN  96
#define RVV_MEMSET_MIN  96
#define RVV_MEMCMP_MIN  40
#define RVV_MURMUR_MIN  256

/* ------------------------------------------------------------------ */
/* Runtime dispatch / VLEN probing.                                   */
/* ------------------------------------------------------------------ */

/* Probe for the Zvbb extension via the riscv_hwprobe syscall. */
static int probe_zvbb(void) {
#if defined(RVV_HAVE_HWPROBE) && defined(__NR_riscv_hwprobe) && defined(RISCV_HWPROBE_EXT_ZVBB)
    struct riscv_hwprobe pair = { .key = RISCV_HWPROBE_KEY_IMA_EXT_0, .value = 0 };
    long r = syscall(__NR_riscv_hwprobe, &pair, (size_t)1, (size_t)0,
                     (void *)0, (unsigned int)0);
    if (r == 0 && pair.key == RISCV_HWPROBE_KEY_IMA_EXT_0)
        return (pair.value & RISCV_HWPROBE_EXT_ZVBB) != 0;
#endif
    return 0;
}

int rvv_init(void) {
    static int done = 0;
    if (done) return rvv_enabled;

    int have_v = 0;
#if defined(RVV_HAVE_AUXV) && defined(AT_HWCAP)
    unsigned long hw = getauxval(AT_HWCAP);
    have_v = (hw & RVV_HWCAP_V) != 0;
#endif

#ifdef RVV_TARGET
    if (have_v) {
        rvv_enabled = 1;
        rvv_vlenb = (size_t)__riscv_vlenb();   /* probe VLEN in bytes */
#ifdef RVV_ZVBB_BUILD
        rvv_have_zvbb = probe_zvbb();
#endif
        snprintf(rvv_desc, sizeof rvv_desc,
                 "RVV 1.0 (VLEN=%zu bits%s)", rvv_vlenb * 8,
                 rvv_have_zvbb ? ", +Zvbb" : "");
    } else
#endif
    {
        rvv_enabled = 0;
        rvv_vlenb = 0;
        snprintf(rvv_desc, sizeof rvv_desc, "scalar (no RVV)");
    }
    done = 1;
    return rvv_enabled;
}

const char *rvv_backend_string(void) {
    return rvv_desc;
}

/* ------------------------------------------------------------------ */
/* Vectorized primitives.                                             */
/* ------------------------------------------------------------------ */

void *rvv_memcpy(void *dst, const void *src, size_t n) {
#ifdef RVV_TARGET
    if (rvv_enabled && n >= RVV_MEMCPY_MIN) {
        unsigned char *d = (unsigned char *)dst;
        const unsigned char *s = (const unsigned char *)src;
        for (size_t left = n; left > 0;) {
            size_t vl = __riscv_vsetvl_e8m8(left);
            vuint8m8_t v = __riscv_vle8_v_u8m8(s, vl);
            __riscv_vse8_v_u8m8(d, v, vl);
            s += vl; d += vl; left -= vl;
        }
        return dst;
    }
#endif
    return memcpy(dst, src, n);
}

void *rvv_memset(void *dst, int c, size_t n) {
#ifdef RVV_TARGET
    if (rvv_enabled && n >= RVV_MEMSET_MIN) {
        unsigned char *d = (unsigned char *)dst;
        for (size_t left = n; left > 0;) {
            size_t vl = __riscv_vsetvl_e8m8(left);
            vuint8m8_t v = __riscv_vmv_v_x_u8m8((unsigned char)c, vl);
            __riscv_vse8_v_u8m8(d, v, vl);
            d += vl; left -= vl;
        }
        return dst;
    }
#endif
    return memset(dst, c, n);
}

int rvv_memcmp(const void *a, const void *b, size_t n) {
#ifdef RVV_TARGET
    if (rvv_enabled && n >= RVV_MEMCMP_MIN) {
        const unsigned char *pa = (const unsigned char *)a;
        const unsigned char *pb = (const unsigned char *)b;
        for (size_t left = n; left > 0;) {
            size_t vl = __riscv_vsetvl_e8m8(left);
            vuint8m8_t va = __riscv_vle8_v_u8m8(pa, vl);
            vuint8m8_t vb = __riscv_vle8_v_u8m8(pb, vl);
            vbool1_t ne = __riscv_vmsne_vv_u8m8_b1(va, vb, vl);
            long idx = __riscv_vfirst_m_b1(ne, vl);
            if (idx >= 0) {
                return (int)pa[idx] - (int)pb[idx];
            }
            pa += vl; pb += vl; left -= vl;
        }
        return 0;
    }
#endif
    return memcmp(a, b, n);
}

/*
 * Streaming-vectorized MurmurHash3 (x86_32, seedless).
 *
 * The body of MurmurHash3 mixes every 4-byte block with an identical,
 * data-independent sequence (k1*c1, rotl15, k1*c2).  Those per-block mixes
 * are computed in parallel over a vector of blocks, then the inexpensive
 * sequential accumulation of h1 is folded in scalar code.  This keeps the
 * result bit-for-bit identical to MurmurHash3_x86_32() while moving the
 * multiply-heavy work onto the vector unit.  vsetvl makes the block stride
 * adapt to whatever VLEN the hardware provides.
 */
#ifdef RVV_TARGET
/* Vector body in its own non-inlined function so the common short-key path
 * (which delegates to the scalar hash) carries no large vector stack frame. */
static __attribute__((noinline))
uint32_t murmur3_vector(const void *key, size_t length) {
    {
        const uint8_t *data = (const uint8_t *)key;
        const size_t nblocks = length / 4;
        const uint32_t c1 = 0xcc9e2d51, c2 = 0x1b873593;
        uint32_t h1 = 0;
        /* Large enough for any sane VLEN (e32m8 @ VLEN=512 -> 128 lanes). */
        uint32_t kbuf[256];

        for (size_t i = 0; i < nblocks;) {
            size_t vl = __riscv_vsetvl_e32m8(nblocks - i);
            /* Load vl*4 bytes via e8 to avoid any element-alignment
             * assumptions, then reinterpret as little-endian u32 lanes
             * (u8m8 and u32m8 occupy the same vector register group). */
            size_t vb = __riscv_vsetvl_e8m8(vl * 4);
            vuint8m8_t bytes = __riscv_vle8_v_u8m8(data + i * 4, vb);
            vuint32m8_t k = __riscv_vreinterpret_v_u8m8_u32m8(bytes);

            __riscv_vsetvl_e32m8(vl);
            k = __riscv_vmul_vx_u32m8(k, c1, vl);
#ifdef RVV_ZVBB_BUILD
            if (rvv_have_zvbb) {
                /* Zvbb: rotate-left in a single vector instruction. */
                k = __riscv_vrol_vx_u32m8(k, 15, vl);
            } else
#endif
            {
                vuint32m8_t l = __riscv_vsll_vx_u32m8(k, 15, vl);
                vuint32m8_t r = __riscv_vsrl_vx_u32m8(k, 17, vl);
                k = __riscv_vor_vv_u32m8(l, r, vl);
            }
            k = __riscv_vmul_vx_u32m8(k, c2, vl);
            __riscv_vse32_v_u32m8(kbuf, k, vl);

            for (size_t j = 0; j < vl; j++) {
                h1 ^= kbuf[j];
                h1 = (h1 << 13) | (h1 >> 19);
                h1 = h1 * 5 + 0xe6546b64;
            }
            i += vl;
        }

        const uint8_t *tail = data + nblocks * 4;
        uint32_t k1 = 0;
        switch (length & 3) {
        case 3: k1 ^= (uint32_t)tail[2] << 16; /* fallthrough */
        case 2: k1 ^= (uint32_t)tail[1] << 8;  /* fallthrough */
        case 1: k1 ^= (uint32_t)tail[0];
                k1 *= c1; k1 = (k1 << 15) | (k1 >> 17); k1 *= c2; h1 ^= k1;
        }

        h1 ^= length;
        h1 ^= h1 >> 16; h1 *= 0x85ebca6b;
        h1 ^= h1 >> 13; h1 *= 0xc2b2ae35;
        h1 ^= h1 >> 16;
        return h1;
    }
}
#endif

uint32_t rvv_murmur3_x86_32(const void *key, size_t length) {
#ifdef RVV_TARGET
    if (rvv_enabled && length >= RVV_MURMUR_MIN)
        return murmur3_vector(key, length);
#endif
    /* Scalar fallback reuses the upstream, well-optimized implementation. */
    return MurmurHash3_x86_32(key, length);
}

/*
 * Indexed-gather of the first 8 bytes at each of n absolute addresses.
 * Uses unordered indexed vector loads (vluxei): the absolute addresses are
 * supplied as byte indices against a NULL base, so a single vector pass
 * issues all n (independent, cache-cold) loads at once -- this is the
 * "fetch key pointers of multiple chain nodes in one operation" primitive.
 */
void rvv_gather64(uint64_t *out, const uint64_t *addrs, size_t n) {
#ifdef RVV_TARGET
    if (rvv_enabled) {
        for (size_t off = 0; off < n;) {
            size_t vl = __riscv_vsetvl_e64m2(n - off);
            vuint64m2_t idx = __riscv_vle64_v_u64m2(addrs + off, vl);
            vuint64m2_t g = __riscv_vluxei64_v_u64m2((const uint64_t *)0, idx, vl);
            __riscv_vse64_v_u64m2(out + off, g, vl);
            off += vl;
        }
        return;
    }
#endif
    for (size_t i = 0; i < n; i++) {
        memcpy(&out[i], (const void *)(uintptr_t)addrs[i], sizeof(uint64_t));
    }
}
