/* RVSPOC S2604 - size-sweep microbenchmark of the RVV kernels vs scalar/libc.
 * Run locally on the RVV host (e.g. K3):
 *     rvv_tests/run_rvv_tests.sh
 * or build directly from the repo root:
 *     gcc -O3 -march=rv64gcv_zvbb -I. rvv_tests/rvv_bench.c rvv.c murmur3_hash.c -o rvv_bench
 *     ./rvv_bench
 * (use -march=rv64gcv if the toolchain lacks Zvbb). */
#include "rvv.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
static inline uint32_t rotl32(uint32_t x,int8_t r){return (x<<r)|(x>>(32-r));}
static uint32_t ref_murmur(const void*key,size_t length){
    const uint8_t*data=key;const int nb=length/4;uint32_t h1=0,c1=0xcc9e2d51,c2=0x1b873593;
    const uint32_t*b=(const uint32_t*)(data+nb*4);
    for(int i=-nb;i;i++){uint32_t k=b[i];k*=c1;k=rotl32(k,15);k*=c2;h1^=k;h1=rotl32(h1,13);h1=h1*5+0xe6546b64;}
    const uint8_t*t=(const uint8_t*)(data+nb*4);uint32_t k=0;
    switch(length&3){case 3:k^=t[2]<<16;case 2:k^=t[1]<<8;case 1:k^=t[0];k*=c1;k=rotl32(k,15);k*=c2;h1^=k;}
    h1^=length;h1^=h1>>16;h1*=0x85ebca6b;h1^=h1>>13;h1*=0xc2b2ae35;h1^=h1>>16;return h1;}
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
int main(void){
    rvv_init(); printf("%s\n",rvv_backend_string());
    unsigned char buf[8192]; for(int i=0;i<8192;i++)buf[i]=i*7+3;
    size_t sizes[]={16,32,48,64,100,128,250,512,1024,4096};
    printf("\n== murmur3 (Mops/s) ==\n");
    for(unsigned s=0;s<sizeof sizes/sizeof*sizes;s++){size_t L=sizes[s];volatile uint32_t acc=0;
        size_t N=2000000000UL/(L+40); double t0=now();for(size_t i=0;i<N;i++){buf[i&63]++;acc+=ref_murmur(buf,L);}double t1=now();
        double t2=now();for(size_t i=0;i<N;i++){buf[i&63]++;acc+=vec_hash_murmur3(buf,L);}double t3=now();
        printf("len %5zu: scalar %7.2f  rvv %7.2f  (%.2fx)\n",L,N/(t1-t0)/1e6,N/(t3-t2)/1e6,(t1-t0)/(t3-t2));}
    printf("\n== memcpy (Mops/s) ==\n");
    for(unsigned s=0;s<sizeof sizes/sizeof*sizes;s++){size_t L=sizes[s];unsigned char d[8192];
        size_t N=4000000000UL/(L+40);double t0=now();for(size_t i=0;i<N;i++)memcpy(d,buf,L);double t1=now();
        double t2=now();for(size_t i=0;i<N;i++)vec_memcpy(d,buf,L);double t3=now();
        printf("len %5zu: libc   %7.2f  rvv %7.2f  (%.2fx)\n",L,N/(t1-t0)/1e6,N/(t3-t2)/1e6,(t1-t0)/(t3-t2));}
    printf("\n== memcmp equal (Mops/s) ==\n");
    unsigned char buf2[8192]; memcpy(buf2,buf,8192);
    for(unsigned s=0;s<sizeof sizes/sizeof*sizes;s++){size_t L=sizes[s];volatile int acc=0;
        size_t N=4000000000UL/(L+40);double t0=now();for(size_t i=0;i<N;i++)acc+=memcmp(buf,buf2,L);double t1=now();
        double t2=now();for(size_t i=0;i<N;i++)acc+=vec_memcmp(buf,buf2,L);double t3=now();
        printf("len %5zu: libc   %7.2f  rvv %7.2f  (%.2fx)\n",L,N/(t1-t0)/1e6,N/(t3-t2)/1e6,(t1-t0)/(t3-t2));}
    return 0;
}
