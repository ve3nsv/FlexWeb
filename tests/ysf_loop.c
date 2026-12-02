/* YSF TX -> RX loopback through a simulated FM channel (punch list 100).
   ysf_loop [noise_rms] [dc_offset] [rx_gain] [pre-carrier noise factor];
   YSF_LOOP_OUT=<file> writes the decoded speech (raw int16, 8 kHz);
   YSF_LOOP_TX_INVERT=1 transmits inverted, YSF_LOOP_RX_POL=-1 seeds the
   receiver's polarity, YSF_LOOP_CHANNEL=smear runs the air through a
   receive path that is not flat in phase (a low shelf and an all-pass near
   the band edge, the kind of thing the FLEX-6400's DFM audio did),
   YSF_LOOP_AGAIN=<gain> sends the transmission a second time at that level
   after a second of loud open-squelch noise (a narrow over after a wide one).
   Prints "rx polarity N" at the end. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "ysf_host.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
static int starts, ends, updates; static size_t spk; static double e_out; static char src[16], dest[16];
static int16_t outpcm[8000*10]; static size_t outn;
static void speech(void *c, const int16_t *p, size_t n){ (void)c; for(size_t i=0;i<n;i++){ e_out += (double)p[i]*p[i]; if(outn<sizeof outpcm/2) outpcm[outn++]=p[i]; } spk+=n; }
static void call(void *c, const ysf_host_call_t *k, int ev){ (void)c; if(ev==0)starts++; if(ev==1)updates++; if(ev==2)ends++; strcpy(src,k->src); strcpy(dest,k->dest);
  if(ev==2) printf("call end: src=%s dest=%s dt=%u dg=%u frames=%u voice=%u bad=%u late=%d\n",k->src,k->dest,k->dt,k->dgid,k->frames,k->voice_blocks,k->bad_blocks,k->late); }
int main(int argc,char**argv){
  double noise = argc>1? atof(argv[1]) : 0;   /* noise rms in LSB */
  double off = argc>2? atof(argv[2]) : 0;     /* DC offset (frequency error) */
  double gainrx = argc>3? atof(argv[3]) : 1;
  ysf_host_cbs_t cb={speech,call};
  ysf_host_t *tx=ysf_host_create(NULL,NULL), *rx=ysf_host_create(&cb,NULL);
  ysf_host_txcfg_t c; memset(&c,0,sizeof c); strcpy(c.src,"ve3nsv"); c.dgid=0; c.gain_q8=1536;
  c.invert = getenv("YSF_LOOP_TX_INVERT") && atoi(getenv("YSF_LOOP_TX_INVERT"));
  if (getenv("YSF_LOOP_RX_POL")) ysf_host_set_rx_polarity(rx, atoi(getenv("YSF_LOOP_RX_POL")));
  static int16_t air[8000*16]; size_t na=0;
  /* 0.3 s of noise before */
  for(int i=0;i<2400;i++) air[na++]=0;
  ysf_host_tx_begin(tx,&c);
  double ph=0, ein=0; int16_t sp[160];
  for(int blk=0; blk<150; blk++){       /* 3 s */
    for(int i=0;i<160;i++){ double t=(blk*160+i)/8000.0; double f0=120+40*sin(2*M_PI*0.7*t); ph+=2*M_PI*f0/8000; double v=0; for(int k=1;k<20;k++) v+= sin(k*ph)/k*(k<4?1:0.5); double env=0.5+0.5*sin(2*M_PI*2*t); sp[i]=(int16_t)(6000*v*env); ein+=(double)sp[i]*sp[i]; }
    ysf_host_tx_speech(tx,sp,160);
    na += ysf_host_tx_pull(tx, air+na, 160);
  }
  ysf_host_tx_end(tx);
  size_t r; while((r=ysf_host_tx_pull(tx, air+na, 160))>0) na+=r;
  if (getenv("YSF_LOOP_AGAIN")) {
    double g2 = atof(getenv("YSF_LOOP_AGAIN")); size_t n1 = na;
    srand(7);
    for (int i = 0; i < 8000; i++) { double u1=(rand()+1.0)/(RAND_MAX+2.0),u2=(rand()+1.0)/(RAND_MAX+2.0); double v=6000*sqrt(-2*log(u1))*cos(2*M_PI*u2); air[na++]=(int16_t)(v>32767?32767:v<-32768?-32768:v); }
    /* the louder of the two stays as sent: the other is scaled down (no clipping) */
    double g1 = g2 > 1 ? 1 / g2 : 1; if (g2 > 1) g2 = 1;
    for (size_t i = 2400; i < n1; i++) air[na++] = (int16_t)(air[i] * g2);
    for (size_t i = 2400; i < n1; i++) air[i] = (int16_t)(air[i] * g1);
  }
  printf("tx samples %zu (%.2f s), filler %u\n", na, na/8000.0, ysf_host_tx_filler(tx));
  srand(1);
  if (getenv("YSF_LOOP_CHANNEL") && !strcmp(getenv("YSF_LOOP_CHANNEL"), "smear")) {
    /* low shelf: pole 150 Hz, zero 700 Hz (+13 dB below it, the phase lagging in between);
       then a second-order all-pass at 2300 Hz, Q 0.7 (phase only) */
    double fs=8000, wp=2*M_PI*150/fs, wz=2*M_PI*700/fs;
    double ap=exp(-wp), az=exp(-wz), g=(1+ap)/(1+az);   /* unity at the top of the band, +13 dB at DC */
    double w0=2*M_PI*2300/fs, al=sin(w0)/(2*0.7), b0=1-al, b1=-2*cos(w0), b2=1+al, a0=1+al, a1=-2*cos(w0), a2=1-al;
    double x1=0, y1=0, ax1=0, ax2=0, ay1=0, ay2=0;
    for(size_t i=0;i<na;i++){
      double x=air[i], y=g*(x - az*x1) + ap*y1; x1=x; y1=y;   /* g (1 - az z^-1) / (1 - ap z^-1) */
      double o=(b0*y + b1*ax1 + b2*ax2 - a1*ay1 - a2*ay2)/a0; ax2=ax1; ax1=y; ay2=ay1; ay1=o;
      air[i]=(int16_t)(o>32767?32767:o<-32768?-32768:o);
    }
  }
  for(size_t i=0;i<na;i++){ double n=0; if(noise>0){ double u1=(rand()+1.0)/(RAND_MAX+2.0),u2=(rand()+1.0)/(RAND_MAX+2.0); n=noise*sqrt(-2*log(u1))*cos(2*M_PI*u2);} double nn = (i<2400 && argc>4)? n*atof(argv[4]) : n; double v=air[i]*gainrx+off+nn; air[i]=(int16_t)(v>32767?32767:v<-32768?-32768:v); }
  for(size_t i=0;i<na;i+=100) ysf_host_rx(rx, air+i, na-i<100?na-i:100);
  { int16_t z[800]={0}; for(int k=0;k<6;k++) ysf_host_rx(rx,z,800); }
  uint32_t fr,ff; ysf_host_rx_stats(rx,&fr,&ff);
  printf("rx frames %u fich_fail %u starts %d updates %d ends %d speech %zu samples (%.2f s) src=%s dest=%s\n",fr,ff,starts,updates,ends,spk,spk/8000.0,src,dest);
  printf("rx polarity %d\n", ysf_host_rx_polarity(rx));
  printf("speech rms in %.0f out %.0f\n", sqrt(ein/(150*160)), spk? sqrt(e_out/spk):0);
  { const char *o = getenv("YSF_LOOP_OUT"); FILE *f = o ? fopen(o, "wb") : NULL; if (f) { fwrite(outpcm, 2, outn, f); fclose(f); } }
  return 0;
}
