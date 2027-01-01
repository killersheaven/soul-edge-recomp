#ifndef PSX_DISPLAY_LAYOUT_H
#define PSX_DISPLAY_LAYOUT_H
#include <stdint.h>
/* Output window dimensions are independent from GPU internal scaling. */
enum { PSX_OUTPUT_DEFAULT=1, PSX_OUTPUT_FULLSCREEN=8, PSX_OUTPUT_COUNT=9 };
typedef struct { int w,h,fullscreen; const char *label; } PsxOutputChoice;
static inline int psx_output_normalize(int n) { return n>=0 && n<PSX_OUTPUT_COUNT ? n : PSX_OUTPUT_DEFAULT; }
static inline int psx_output_step(int n,int direction) { return (psx_output_normalize(n)+(direction<0?PSX_OUTPUT_COUNT-1:1))%PSX_OUTPUT_COUNT; }
static inline PsxOutputChoice psx_output_choice(int n) {
    static const PsxOutputChoice choices[PSX_OUTPUT_COUNT]={
        {640,480,0,"640 X 480"},{960,720,0,"960 X 720"},{1280,720,0,"1280 X 720"},
        {1280,960,0,"1280 X 960"},{1600,900,0,"1600 X 900"},{1920,1080,0,"1920 X 1080"},
        {2560,1440,0,"2560 X 1440"},{3840,2160,0,"3840 X 2160"},{960,720,1,"DESKTOP FULLSCREEN"}
    }; return choices[psx_output_normalize(n)];
}
static inline void psx_window_fit(int *w,int *h,int max_w,int max_h) {
    if (*w<=0 || *h<=0 || max_w<=0 || max_h<=0) return;
    if (*w<=max_w && *h<=max_h) return;
    if ((int64_t)*w*max_h>(int64_t)*h*max_w) { *h=(int)((int64_t)*h*max_w/ *w); *w=max_w; }
    else { *w=(int)((int64_t)*w*max_h/ *h); *h=max_h; }
    if (*w<1) *w=1;
    if (*h<1) *h=1;
}
typedef struct { int x,y,w,h; } PsxScreenRect;
static inline PsxScreenRect psx_screen_rect(int w,int h,int aspect) {
    PsxScreenRect r={0,0,0,0}; if(w<=0 || h<=0) return r;
    r.w=w; r.h=h;
    if(aspect==2) return r; /* Explicit fill/stretch mode. */
    int an=aspect==1?16:4, ad=aspect==1?9:3;
    if((int64_t)w*ad>(int64_t)h*an){r.w=(int)((int64_t)h*an/ad);r.x=(w-r.w)/2;}
    else {r.h=(int)((int64_t)w*ad/an);r.y=(h-r.h)/2;}
    if(r.w<1)r.w=1;
    if(r.h<1)r.h=1;
    return r;
}
#endif
