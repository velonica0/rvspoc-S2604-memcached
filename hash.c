/* -*- Mode: C; tab-width: 4; c-basic-offset: 4; indent-tabs-mode: nil -*- */

#include "memcached.h"
#include "jenkins_hash.h"
#include "murmur3_hash.h"
#include "rvv.h"
#define XXH_INLINE_ALL // modifier for xxh3's include below
#include "xxhash.h"

hash_func hash;

static uint32_t XXH3_hash(const void *key, size_t length) {
    return (uint32_t)XXH3_64bits(key, length);
}

int hash_init(enum hashfunc_type type) {
    /* Probe for RVV 1.0 support and select vector vs scalar backends.
     * Idempotent; done here since hash_init() runs early in startup. */
    rvv_init();
    switch(type) {
        case JENKINS_HASH:
            hash = jenkins_hash;
            settings.hash_algorithm = "jenkins";
            break;
        case MURMUR3_HASH:
            /* RVV streaming-vectorized MurmurHash3; bit-identical to the
             * scalar version and auto-falls back for short keys / no RVV. */
            hash = rvv_murmur3_x86_32;
            settings.hash_algorithm = "murmur3";
            break;
        case XXH3_HASH:
            hash = XXH3_hash;
            settings.hash_algorithm = "xxh3";
            break;
        default:
            return -1;
    }
    return 0;
}
