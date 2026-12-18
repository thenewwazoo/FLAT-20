#include <stdio.h>
#include <string.h>
#include "ms20.h"
static ms20_t syn; static ms20_patch_t p; static ms20_ctl_t ctl; static float buf[32];
int main(void){
  int b, k; memset(&p,0,sizeof p);
  p.p[P_V1WAVE]=1<<5; p.p[P_V1SCALE]=2<<5; p.p[P_MIX1]=127; p.p[P_LP_CUT]=60; p.p[P_LP_PEAK]=90; p.p[P_HP_CUT]=10;
  p.p[P_E2_SUS]=127; p.p[P_VOLUME]=127; p.p[P_FM_MG]=30; p.p[P_MG_RATE]=80;
  ms20_init(&syn); ctl.note=48*256; ctl.gate=1;
  for(b=0;b<44100*4/32;b++){
    if(b%14==0){ k=b/14; p.p[P_LP_CUT]=(uint8_t)(20+(k*7)%100); p.f[P_LP_CUT]=(uint8_t)(k%16); p.p[P_HP_CUT]=(uint8_t)((k*13)%60); p.p[P_E2_DEC]=(uint8_t)(k%127);}
    ms20_render(&syn,&p,&ctl,buf,32); fwrite(buf,4,32,stdout);}
  return 0;}
