/* RVSPOC S2604 - standalone correctness self-test for the RVV kernels.
 * Verifies the vector kernels are bit-exact vs scalar references
 * (MurmurHash3 over lengths 0..300, gather64, memcpy/memset/memcmp) and
 * prints a small micro-benchmark.
 *
 * Run locally on the RVV host (e.g. K3) with:
 *     rvv_tests/run_rvv_tests.sh
 * or build directly from the repo root:
 *     gcc -O3 -march=rv64gcv_zvbb -I. rvv_tests/rvv_selftest.c rvv.c murmur3_hash.c -o rvv_selftest
 *     ./rvv_selftest
 * (use -march=rv64gcv if the toolchain lacks Zvbb). */
#include "rvv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- reference MurmurHash3 (verbatim from murmur3_hash.c) ---- */
static inline uint32_t rotl32(uint32_t x, int8_t r){return (x<<r)|(x>>(32-r));}
static uint32_t ref_murmur(const void *key, size_t length){
    const uint8_t *data=key; const int nblocks=length/4; uint32_t h1=0;
    uint32_t c1=0xcc9e2d51,c2=0x1b873593;
    const uint32_t *blocks=(const uint32_t*)(data+nblocks*4);
    for(int i=-nblocks;i;i++){uint32_t k1=blocks[i];k1*=c1;k1=rotl32(k1,15);k1*=c2;
        h1^=k1;h1=rotl32(h1,13);h1=h1*5+0xe6546b64;}
    const uint8_t*tail=(const uint8_t*)(data+nblocks*4);uint32_t k1=0;
    switch(length&3){case 3:k1^=tail[2]<<16;case 2:k1^=tail[1]<<8;
        case 1:k1^=tail[0];k1*=c1;k1=rotl32(k1,15);k1*=c2;h1^=k1;};
    h1^=length;h1^=h1>>16;h1*=0x85ebca6b;h1^=h1>>13;h1*=0xc2b2ae35;h1^=h1>>16;
    return h1;
}

static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}

int main(void){
    rvv_init();
    printf("backend: %s  enabled=%d vlenb=%zu\n", rvv_backend_string(), rvv_enabled, rvv_vlenb);

    /* correctness: murmur3 over many lengths/contents */
    int fail=0;
    for(size_t len=0; len<=300; len++){
        unsigned char buf[320];
        for(size_t i=0;i<len;i++) buf[i]=(unsigned char)(i*131+len*7+0x5a);
        uint32_t a=ref_murmur(buf,len), b=vec_hash_murmur3(buf,len);
        if(a!=b){printf("MURMUR MISMATCH len=%zu ref=%08x rvv=%08x\n",len,a,b);fail++;if(fail>5)break;}
    }
    printf("murmur3: %s%s\n", fail?"FAIL":"OK (lengths 0..300)",
           rvv_have_zvbb ? " [Zvbb rotate]" : "");

    /* correctness: rvv_gather64 (indexed gather of 8-byte prefixes) */
    {
        int gfail=0;
        uint64_t src[16], out[16], addrs[16];
        for(int i=0;i<16;i++){ src[i]=0x1122334455667788ULL ^ ((uint64_t)i*0x100000001ULL);
            addrs[i]=(uint64_t)(uintptr_t)&src[i]; }
        for(size_t n=1;n<=16;n++){
            memset(out,0,sizeof out);
            vec_gather64(out,addrs,n);
            for(size_t i=0;i<n;i++) if(out[i]!=src[i]) gfail++;
        }
        printf("gather64: %s\n", gfail?"FAIL":"OK (n=1..16)");
        if(gfail) fail++;
    }

    /* correctness: memcpy/memset/memcmp */
    int mfail=0;
    for(size_t len=0; len<=1000; len+=7){
        unsigned char src[1024],d1[1024],d2[1024];
        for(size_t i=0;i<len;i++) src[i]=(unsigned char)(i*17+3);
        memset(d1,0xAA,sizeof d1); memset(d2,0xAA,sizeof d2);
        vec_memcpy(d1,src,len); memcpy(d2,src,len);
        if(memcmp(d1,d2,sizeof d1)){printf("MEMCPY mismatch len=%zu\n",len);mfail++;}
        vec_memset(d1,0x3c,len); memset(d2,0x3c,len);
        if(memcmp(d1,d2,sizeof d1)){printf("MEMSET mismatch len=%zu\n",len);mfail++;}
    }
    /* memcmp sign + zero */
    int cf=0;
    for(size_t len=1; len<=512; len++){
        unsigned char a[513],b[513];
        for(size_t i=0;i<len;i++){a[i]=i&0xff;b[i]=i&0xff;}
        if(vec_memcmp(a,b,len)!=0) cf++;
        b[len-1]^=0x80;
        int r1=vec_memcmp(a,b,len), r2=memcmp(a,b,len);
        if((r1<0)!=(r2<0) || (r1>0)!=(r2>0)) cf++;
    }
    printf("mem ops: %s\n",(mfail||cf)?"FAIL":"OK");

    /* micro-bench murmur3 on 64-byte keys */
    {
        unsigned char key[64]; for(int i=0;i<64;i++)key[i]=i;
        volatile uint32_t s=0; size_t N=20000000;
        double t0=now(); for(size_t i=0;i<N;i++){key[i&63]++; s+=ref_murmur(key,64);} double t1=now();
        double t2=now(); for(size_t i=0;i<N;i++){key[i&63]++; s+=vec_hash_murmur3(key,64);} double t3=now();
        printf("murmur3 64B: scalar %.2f Mops/s, rvv %.2f Mops/s (%.2fx) s=%u\n",
               N/(t1-t0)/1e6, N/(t3-t2)/1e6, (t1-t0)/(t3-t2), s);
    }
    /* micro-bench memcpy 256B */
    {
        unsigned char a[256],b[256]; memset(a,1,256);
        size_t N=20000000; double t0=now();
        for(size_t i=0;i<N;i++) memcpy(b,a,256); double t1=now();
        double t2=now(); for(size_t i=0;i<N;i++) vec_memcpy(b,a,256); double t3=now();
        printf("memcpy 256B: libc %.2f, rvv %.2f Mops/s (%.2fx)\n",
               N/(t1-t0)/1e6, N/(t3-t2)/1e6, (t1-t0)/(t3-t2));
    }
    return fail||mfail||cf?1:0;
}
