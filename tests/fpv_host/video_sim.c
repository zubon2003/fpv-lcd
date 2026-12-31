/* Host test of main/fpv/video.c: a synthetic FM-ATV signal, read as the
 * monitor reads the 40 MS/s stream: 819 us blocks of 4-bit I/Q bytes, each
 * where vid_next asks (or now, if that is gone).
 *   gcc -O3 -w -I../../main/fpv video_sim.c ../../main/fpv/video.c -lm -o video_sim
 *   ./video_sim scene.ppm out.pgm <C/N dB in 20 MHz> <clock ppm> <pal> <inverted> <seconds> <processing us>
 *               <seed> <262-line camera> <offset MHz> <deviation, 1 = 6.7 MHz sync to white> [half]
 * processing us: from a block's end to the next read (the monitor: about 1500).
 * LATE=1: a third of the reads up to 5 ms late (the UI drawing). AMP: I/Q amplitude of 512. */
#include "video.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char *img; static int W=720,H=480;
static double gauss(void){double u=(rand()+1.0)/(RAND_MAX+2.0),w=(rand()+1.0)/(RAND_MAX+2.0);return sqrt(-2*log(u))*cos(6.283185307*w);}
static int pal, lines262; static double ppm;
/* IRE at camera time us */
static double ire(double t){
  double T=pal?64.0:63.5555556; int nh=pal?625:lines262?524:525;
  double hl=T/2; long long h=(long long)floor(t/hl); double fr=nh; long long hf=h%nh; if(hf<0)hf+=nh;
  double u=t-h*hl; int hF=pal?625:nh; (void)fr;
  /* field starts at half line 0 (field A), nh/2 rounding for B: 262.5 lines = 525 half lines */
  int f=(int)((h/hF)&1); int k=(int)(h%hF);           /* half line in the field */
  int nb=pal?5:6;
  if(k<nb) return u<hl-4.7?-40:0;                     /* broad */
  if(k<2*nb||k>=hF-nb) return u<2.35?-40:0;           /* equalising */
  /* whole lines: for field A they start at even k, for B at odd k */
  int par=lines262?0:f; int kk=k-par; double x=u+((kk&1)?hl:0); int line=kk>>1;
  if(x<4.7)return -40;
  double sc=pal?4.43361875:3.579545;
  if(x>5.3&&x<7.8)return 20*sin(6.283185307*sc*t);
  double a=pal?10.5:9.4; if(x<a||x>a+52)return 0;
  int r=line-(pal?23:18), nr=pal?288:240; if(r<0||r>=nr)return 0;
  int iy=(2*r+f)*H/(2*nr), ix=(int)((x-a)/52*W); if(ix>=W)ix=W-1; if(iy>=H)iy=H-1;
  unsigned char*p=img+3*(iy*W+ix); double y=.299*p[0]+.587*p[1]+.114*p[2];
  double cu=.493*(p[2]-y),cv=.877*(p[0]-y);
  return 7.5+92.5/255*(y+cu*sin(6.283185307*sc*t)+cv*cos(6.283185307*sc*t));
}
int main(int c,char**a){
  /* sim img.ppm out.pgm cnr ppm pal inv seconds proc_us seed 262 offs_mhz dev*/
  FILE*f=fopen(a[1],"rb"); if(fscanf(f,"P6 %d %d 255",&W,&H)!=2)return 1; fgetc(f); img=malloc(3*W*H); if(!fread(img,1,3*W*H,f))return 1; fclose(f);
  double cnr=atof(a[3]); ppm=atof(a[4]); pal=atoi(a[5]); int inv=atoi(a[6]); double dur=atof(a[7]); double proc=atof(a[8]); srand(atoi(a[9])); lines262=atoi(a[10]); double off=atof(a[11]),dev=atof(a[12]);
  static int16_t bb[VID_BLOCK]; static uint8_t pic[VID_W*VID_H]; static vid_t v;
  static uint8_t ring[4*VID_BLOCK+4];             /* the byte before the block, then the block */
  vid_init(&v,pic); v.bb=bb; v.half=c>13&&atoi(a[13]);
  double now=1e6+(rand()%16000); double t0=now,tl=-1,t1=-1; int caps=0,unl=0; double nstd=pow(10,-cnr/20)/sqrt(2)*sqrt(40./20.);
  int amp=getenv("AMP")?atoi(getenv("AMP")):150; 
  while(now-t0<dur*1e6){
    int64_t tr=vid_next(&v,(int64_t)(now*10)); if(getenv("LATE")&&rand()%3==0) tr+=rand()%50000; if(tr<now*10)tr=(int64_t)(now*10);
    double start=tr/10.0;                         /* the stream's clock is exact: no jitter */
    double ph=6.28*rand()/RAND_MAX,k=1+ppm*1e-6;
    for(int n=0;n<4*VID_BLOCK+4;n++){
      double t=(start+(n-4)/40.0)*k; double fr=off-1.0+dev*ire(t)/140*6.7; if(inv)fr=-fr; ph+=6.283185307*fr/40;
      double i=cos(ph)+nstd*gauss()+.03, q=sin(ph)+nstd*gauss()-.02; int I=(int)lrint(i*amp),Q=-(int)lrint(q*amp);
      I=I>511?511:I<-512?-512:I;Q=Q>511?511:Q<-512?-512:Q;
      ring[n]=(uint8_t)(((I>>6)&14)|(((Q>>6)&15)<<4));}   /* the top bits, as the loopback pads carry them */
    vid_demod_stream(&v,ring,sizeof ring,4,0,VID_BLOCK,VID_BLOCK);
    caps++; if(v.adj<=VID_ALIAS_ADJ) vid_process(&v,tr,VID_BLOCK);
    if(v.state==VID_LOCKED&&tl<0)tl=(now-t0)/1e6; if(v.pictures==1&&t1<0)t1=(now-t0)/1e6; if(tl>=0&&v.state!=VID_LOCKED)unl++;
    now=start+4*VID_BLOCK/40.0+proc*(1+.3*rand()/RAND_MAX);
  }
  int nl=0; double e=0; 
  for(int y=0;y<VID_H;y++){int zero=1;for(int x=0;x<VID_W;x++)if(pic[y*VID_W+x])zero=0;nl+=zero;
    for(int x=0;x<VID_W;x++){unsigned char*p=img+3*(((2*y+1)*H/480)*W+x*W/VID_W);double Y=.299*p[0]+.587*p[1]+.114*p[2];double d=pic[y*VID_W+x]-(19+Y*.925);e+=d*d;}}
  printf("cnr %5.1f ppm %4.0f %s inv%d 262:%d off%+.1f | state %d %s inv%d lock %.2fs first pic %.2fs pics %u (%.1f/s) caps %d unl %d empty %d rmse %.1f field %.2fus depth %d\n",cnr,ppm,pal?"PAL ":"NTSC",inv,lines262,off,v.state,v.pal?"PAL":"NTSC",v.inverted,tl,t1,v.pictures,v.pictures/dur,caps,unl,nl,sqrt(e/(VID_W*VID_H)),v.field_q8/2560.0,(int)v.depth);
  f=fopen(a[2],"wb");fprintf(f,"P5\n%d %d\n255\n",VID_W,VID_H);fwrite(pic,1,sizeof pic,f);fclose(f);return 0;}
