/* DN / V/D-1 receive and the DG-ID squelch (punch list 100): frames built
   by the TX framer with random AMBE+2 voice, decoded by ysf_host.
   ysf_dn <dt: 0 V/D-1, 2 DN> [tx DG-ID] [rx DG-ID] */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "ysf_host.h"
#include "ysf/ysf_tx.h"
#include "ysf/ysf_modem.h"
#include "ysf/ysf_voice.h"
#include "dmr/ambe/ambeFec.h"
static int ends; static size_t spk;
static void speech(void*c,const int16_t*p,size_t n){(void)c;(void)p;spk+=n;}
static void call(void*c,const ysf_host_call_t*k,int ev){(void)c; if(ev==2){ends++; printf("end: src=%s dest=%s down=%s dt=%u dg=%u frames=%u voice=%u late=%d played=%d\n",k->src,k->dest,k->down,k->dt,k->dgid,k->frames,k->voice_blocks,k->late,k->played);} }
static void voice(void*ctx,unsigned fn,unsigned b,uint8_t*v,unsigned len){(void)ctx;(void)fn;(void)b; uint8_t bits[49],f9[9]; for(int i=0;i<49;i++) bits[i]=rand()&1; ambeFecEncode(bits,f9); if(len==13) ysf_voice_dn_from_frame(f9,v); else if(len==9) memcpy(v,f9,9); }
int main(int argc,char**argv){
  if (argc < 2) { fprintf(stderr, "usage: ysf_dn <dt> [tx_dgid] [rx_dgid]\n"); return 2; }
  int dt = atoi(argv[1]); int dg = argc>2?atoi(argv[2]):0; int rxdg = argc>3?atoi(argv[3]):0;
  ysf_tx_config c; memset(&c,0,sizeof c); c.dt=dt; c.cs=YSF_CS_CSD; c.dgid=dg; c.cycles=3;
  memcpy(c.dest,"**********",10); memcpy(c.src,"VA3XYZ    ",10); memcpy(c.down,"VE3RPT    ",10); memcpy(c.up,"          ",10);
  memset(c.rem1,' ',10);memset(c.rem2,' ',10);memset(c.rem3,' ',10);memset(c.rem4,' ',10);
  c.voice=voice;
  static int16_t air[200000]; size_t na=2000; memset(air,0,sizeof air);
  ysf_mod m; ysf_mod_init(&m,1536);
  unsigned tot=ysf_tx_total_frames(&c); uint8_t fr[120], dib[480];
  for(unsigned k=0;k<tot;k++){ ysf_tx_frame_build(&c,k,fr); ysf_bytes_to_dibits(fr,120,dib); for(int i=0;i<480;i++) na+=ysf_mod_dibit(&m,dib[i],air+na); }
  na+=ysf_mod_flush(&m,air+na); na+=2000;
  for(size_t i=0;i<na;i++) air[i]+= (int16_t)((rand()%1600)-800);
  ysf_host_cbs_t cb={speech,call}; ysf_host_t*rx=ysf_host_create(&cb,NULL); ysf_host_set_rx_dgid(rx,rxdg);
  ysf_host_rx(rx,air,na);
  printf("tot frames %u, speech %zu samples, ends %d\n",tot,spk,ends);
}
