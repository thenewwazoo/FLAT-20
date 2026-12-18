#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The USB audio's mono path (APP_MONO: usb.c uac_tap48_1) against the stereo one (uac_tap48) with the same sound in both
# channels: the stream the computer gets must be the same, frame for frame, 48 kHz resampler and all. The two functions
# are taken out of usb.c as they are and run on 20000 blocks of random and full-scale sound.
set -e
cd "$(dirname "$0")/.."
OUT=build/host; mkdir -p "$OUT"
U=firmware/src/usb.c
ext() { awk -v pat="$1" 'index($0,pat)==1{p=1} p{print} p&&/^}/{exit}' "$U"; }
{
cat <<'C'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FM1_HOT
#define FM1_HOTDATA
#define RING_PUBLISH()
#include "uac_fir.h"
#define UA_N 512u
#define RS_H 16u
static uint32_t ua_ring[UA_N]; static uint32_t ua_w, ua_r;
static struct { uint32_t overruns; } uac;
static struct { int16_t l[2u * RS_H], r[2u * RS_H]; uint32_t w, ph; } rs;
C
ext "static inline FM1_HOT int32_t uac_s16"
ext "static FM1_HOT __attribute__((noinline)) void uac_tap48(const"
echo "static int16_t uac_fir2[UAC_FIR_L][UAC_FIR_N]; static uint8_t uac_fir2_ok;"
ext "static FM1_HOT __attribute__((noinline)) void uac_tap48_1("
cat <<'C'
int main(void){
  static uint32_t A[1u<<22], B[1u<<22]; uint32_t na=0, nb=0, blk, i; int32_t st[64], mo[32];
  srand(7);
  for (int pass=0; pass<2; pass++){ memset(&rs,0,sizeof rs); ua_w=ua_r=0; srand(7);
    for (blk=0; blk<20000; blk++){
      for (i=0;i<32;i++){ int32_t v = (blk%97==0) ? (rand()&1? 32767:-32767) : (rand()%65535)-32767; if (blk%500<3) v=32767; mo[i]=v; st[2*i]=st[2*i+1]=v; }
      uint32_t w0=ua_w;
      if(pass==0) uac_tap48(st,32); else uac_tap48_1(mo,32);
      for(uint32_t k=w0;k!=ua_w;k++){ if(pass==0) A[na++]=ua_ring[k&(UA_N-1)]; else B[nb++]=ua_ring[k&(UA_N-1)]; }
      ua_r=ua_w;
    }}
  printf("stereo %u frames, mono %u frames, %s\n", na, nb, (na==nb && !memcmp(A,B,4*na)) ? "IDENTICAL" : "DIFFER");
  return 0; }
C
} > "$OUT/uac_test.c"
${CC:-cc} -O2 -Wall -Wno-unused-function -Ifirmware/src -o "$OUT/uac_test" "$OUT/uac_test.c"
"$OUT/uac_test" | tee /dev/stderr | grep -q IDENTICAL
