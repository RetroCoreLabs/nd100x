/* The TDV 2200/9 S terminal of RetroTermWeb behind a few plain functions, so that tdv.py can call it.
   The text screen and the picture of the graphics board are painted on top of each other, as on the real tube. */
#include <string.h>
#include <stdlib.h>
#include "retroterm/rt_term.h"
#include "retroterm/rt_screen.h"
#include "retroterm/rt_render.h"
#include "retroterm/rt_tek.h"
static RtTerm *t; static RtScreen scr; static uint8_t out[65536]; static size_t n;
static void send_(void *c,const uint8_t *d,size_t l){(void)c; if(n+l<sizeof out){memcpy(out+n,d,l);n+=l;}}
void s_open(void){RtSwitches w=rt_term_default_switches(RT_MODEL_TDV2200);RtCallbacks cb={0};w.extended=true;w.graphics_board=true;cb.send=send_;if(t)rt_term_destroy(t);t=rt_term_create(RT_MODEL_TDV2200,&w,&cb);memset(&scr,0,sizeof scr);n=0;}
void s_feed(const uint8_t *d,size_t l){rt_term_feed(t,d,l);}
size_t s_reply(uint8_t *d){size_t l=n;memcpy(d,out,l);n=0;return l;}
size_t s_text(char *d,size_t cap){rt_term_copy(t,&scr);return rt_screen_text(&scr,NULL,d,cap);}
/* RGBA picture: text at scale (sx,sy) with the graphics picture on top */
int s_paint(uint8_t *px,int w,int h,int sx,int sy,uint32_t ms){
 RtPainter p;memset(&p,0,sizeof p);RtLook k=rt_render_look(RT_MODEL_TDV2200);k.scale_x=sx;k.scale_y=sy;
 RtSurface s={px,w,h,(size_t)w*4,RT_PIXEL_RGBA_BYTES};RtPaint a;memset(&a,0,sizeof a);a.now_ms=ms;
 rt_term_copy(t,&scr);int r=rt_render_paint(&p,&scr,&k,&s,&a);
 const RtTd720 *b=rt_term_graphics(t);
 if(b){uint8_t *g=calloc((size_t)w*h,4);RtSurface q={g,w,h,(size_t)w*4,RT_PIXEL_RGBA_BYTES};
  rt_td720_paint(b,&q,(RtRect){0,0,w,h*336/350},0xFF000000u|k.foreground,0);
  for(int i=0;i<w*h;i++)if(g[4*i+3])memcpy(px+4*i,g+4*i,4);
  free(g);}
 return r;}
void s_size(int sx,int sy,int *w,int *h){RtLook k=rt_render_look(RT_MODEL_TDV2200);k.scale_x=sx;k.scale_y=sy;rt_render_size_of(80,25,RT_MODEL_TDV2200,&k,w,h);}
int s_cross(void){return rt_term_crosshair(t)?1:0;}
int s_crosskey(uint8_t c,int again){return rt_term_crosshair_key(t,c,again!=0)?1:0;}
int s_crossto(int x,int y){return rt_term_crosshair_to(t,x,y)?1:0;}
