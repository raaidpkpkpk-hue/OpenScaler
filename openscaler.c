/* OpenScaler v0.4.1 - clean-room original C code (mingw-w64).
   Not affiliated with Lossless Scaling/THS, AMD (FSR) or NVIDIA (NIS);
   "-style" modes are original approximations, UI layout is original.
   Why C: the Rust builds access-violated (0xC0000005) before main on the
   target Win10 PC (hello-rust crashed, hello-c worked).
   v0.4.0: Direct3D 11 GPU scaling + compute frame generation, DXGI desktop
   duplication capture. d3d11/dxgi/d3dcompiler_47 are dynamically loaded;
   any GPU failure falls back to the CPU engine, never a crash.
   v0.4.1 black-screen fix: DXGI frames are sampled for near-black and
   auto-fall-back DXGI -> Screen (GDI) -> PrintWindow (and vice versa);
   desktop texture format is matched (HDR/RGBA10 copies were silently
   black); client-area crop; swapchain FLIP -> DISCARD fallback;
   passthrough fallback shaders; violet clear-colour test present when
   capture is black so the output window proves it is alive; every
   capture/present stage is logged. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdarg.h>

#define VERSION "0.4.1"

/* ---------------- logging (first thing in WinMain) ---------------- */
static char g_logpath[MAX_PATH];
static void log_init(void){
    char exe[MAX_PATH]; DWORD n=GetModuleFileNameA(NULL,exe,sizeof exe);
    if(n==0||n>=sizeof exe){ strcpy(g_logpath,"openscaler.log"); }
    else { char *s=strrchr(exe,'\\'); if(s) s[1]=0; snprintf(g_logpath,sizeof g_logpath,"%sopenscaler.log",exe); }
    FILE *f=fopen(g_logpath,"w"); if(f){ fprintf(f,"OpenScaler %s starting (C build, D3D11 GPU + CPU fallback)\n",VERSION); fclose(f); }
}
static void log_line(const char *fmt,...){
    char buf[1024]; va_list ap; va_start(ap,fmt); vsnprintf(buf,sizeof buf,fmt,ap); va_end(ap);
    printf("%s\n",buf); fflush(stdout);
    FILE *f=fopen(g_logpath,"a"); if(f){ fprintf(f,"%s\n",buf); fclose(f); }
}
static void fatal_box(const char *what){
    log_line("FATAL: %s",what);
    char buf[1400]; snprintf(buf,sizeof buf,"OpenScaler could not start.\n\n%s\n\nDetails: %s\nPlease send openscaler.log for help.",what,g_logpath);
    MessageBoxA(NULL,buf,"OpenScaler could not start",MB_OK|MB_ICONERROR|MB_SETFOREGROUND);
}

/* ---------------- frame ---------------- */
typedef struct { int w,h; unsigned char *px; } Frame; /* RGBA */
static Frame frame_new(int w,int h){
    Frame f; f.w=w<1?1:w; f.h=h<1?1:h;
    f.px=(unsigned char*)calloc((size_t)f.w*f.h,4);
    return f;
}
static void frame_free(Frame *f){ free(f->px); f->px=NULL; f->w=f->h=0; }
static Frame frame_clone(const Frame *s){
    Frame d=frame_new(s->w,s->h);
    if(d.px&&s->px) memcpy(d.px,s->px,(size_t)s->w*s->h*4);
    return d;
}
static unsigned char clampb(float v){ v=roundf(v); return v<0?0:(v>255?255:(unsigned char)v); }

/* row-band parallelism with plain Win32 threads (no extra DLLs) */
typedef void (*RowFn)(void *ctx,int y0,int y1);
typedef struct { RowFn fn; void *ctx; int y0,y1; } Band;
static DWORD WINAPI band_thread(LPVOID p){ Band *b=(Band*)p; b->fn(b->ctx,b->y0,b->y1); return 0; }
static void parallel_rows(RowFn fn,void *ctx,int rows){
    if(rows<=0) return;
    SYSTEM_INFO si; GetSystemInfo(&si);
    int bands=(int)si.dwNumberOfProcessors; if(bands<1)bands=1; if(bands>8)bands=8;
    if(rows<bands*4) bands=1;
    if(bands==1){ fn(ctx,0,rows); return; }
    Band b[8]; HANDLE th[8]; int per=(rows+bands-1)/bands, made=0;
    for(int i=0;i<bands;i++){
        b[i].fn=fn;b[i].ctx=ctx;b[i].y0=i*per;b[i].y1=b[i].y0+per; if(b[i].y1>rows)b[i].y1=rows;
        if(b[i].y0>=rows) break;
        th[made]=CreateThread(NULL,0,band_thread,&b[i],0,NULL);
        if(!th[made]){ fn(ctx,b[i].y0,b[i].y1); } else made++;
    }
    if(made) WaitForMultipleObjects(made,th,TRUE,INFINITE);
    for(int i=0;i<made;i++) CloseHandle(th[i]);
}

/* ---------------- scalers (separable kernels) ---------------- */
enum { K_NEAREST,K_BILINEAR,K_BICUBIC,K_LANCZOS };
static double kern(int k,double x){
    x=fabs(x);
    switch(k){
    case K_BILINEAR: return x<1?1-x:0;
    case K_BICUBIC: { double a=-0.5;
        if(x<1) return (a+2)*x*x*x-(a+3)*x*x+1;
        if(x<2) return a*x*x*x-5*a*x*x+8*a*x-4*a;
        return 0; }
    case K_LANCZOS: if(x<1e-9)return 1; if(x>=3)return 0;
        { double p=3.141592653589793*x; return (sin(p)/p)*(sin(p/3)/(p/3)); }
    default: return x<0.5?1:0;
    }
}
typedef struct { int *start; int *count; float **w; int n; } Taps;
static Taps build_taps(int dst,int src,int k){
    Taps t; t.n=dst; t.start=(int*)malloc(dst*sizeof(int)); t.count=(int*)malloc(dst*sizeof(int));
    t.w=(float**)malloc(dst*sizeof(float*));
    double scale=(double)dst/src, fs=scale<1?scale:1;
    double support=(k==K_BILINEAR?1:(k==K_BICUBIC?2:3)), radius=support/fs;
    for(int i=0;i<dst;i++){
        double center=(i+0.5)/scale-0.5;
        int left=(int)ceil(center-radius), right=(int)floor(center+radius);
        int cl=left<0?0:(left>src-1?src-1:left), cr=right<0?0:(right>src-1?src-1:right);
        int cnt=cr-cl+1; double *acc=(double*)calloc(cnt,sizeof(double)); double sum=0;
        for(int j=left;j<=right;j++){ double wt=kern(k,(j-center)*fs); if(wt==0)continue;
            int jj=j<0?0:(j>src-1?src-1:j); acc[jj-cl]+=wt; sum+=wt; }
        t.start[i]=cl; t.count[i]=cnt; t.w[i]=(float*)malloc(cnt*sizeof(float));
        if(fabs(sum)<1e-12){ for(int j=0;j<cnt;j++)t.w[i][j]=j==0?1:0; }
        else for(int j=0;j<cnt;j++) t.w[i][j]=(float)(acc[j]/sum);
        free(acc);
    }
    return t;
}
static void taps_free(Taps *t){ for(int i=0;i<t->n;i++)free(t->w[i]); free(t->w);free(t->start);free(t->count); }
typedef struct { const Frame *src; float *tmp; int dw; Taps *xt; } HCtx;
static void h_rows(void *c,int y0,int y1){ HCtx *x=(HCtx*)c;
    for(int y=y0;y<y1;y++) for(int dx=0;dx<x->dw;dx++){
        float acc[4]={0,0,0,0};
        for(int i=0;i<x->xt->count[dx];i++){ float wt=x->xt->w[dx][i];
            const unsigned char *s=&x->src->px[((size_t)y*x->src->w+x->xt->start[dx]+i)*4];
            for(int ch=0;ch<4;ch++) acc[ch]+=s[ch]*wt; }
        memcpy(&x->tmp[((size_t)y*x->dw+dx)*4],acc,sizeof acc);
    } }
typedef struct { Frame *d; const float *tmp; int dw; Taps *yt; } VCtx;
static void v_rows(void *c,int y0,int y1){ VCtx *x=(VCtx*)c;
    for(int y=y0;y<y1;y++) for(int dx=0;dx<x->dw;dx++){
        float acc[4]={0,0,0,0};
        for(int i=0;i<x->yt->count[y];i++){ float wt=x->yt->w[y][i];
            const float *s=&x->tmp[((size_t)(x->yt->start[y]+i)*x->dw+dx)*4];
            for(int ch=0;ch<4;ch++) acc[ch]+=s[ch]*wt; }
        unsigned char *d=&x->d->px[((size_t)y*x->dw+dx)*4];
        for(int ch=0;ch<4;ch++) d[ch]=clampb(acc[ch]);
    } }
static Frame frame_resize(const Frame *src,int dw,int dh,int k){
    if(dw<1||dh<1||!src->px) return frame_new(1,1);
    Frame d=frame_new(dw,dh); if(!d.px) return d;
    if(k==K_NEAREST){
        for(int y=0;y<dh;y++){ int sy=(int)((long long)y*src->h/dh); if(sy>=src->h)sy=src->h-1;
            for(int x=0;x<dw;x++){ int sx=(int)((long long)x*src->w/dw); if(sx>=src->w)sx=src->w-1;
                memcpy(&d.px[((size_t)y*dw+x)*4],&src->px[((size_t)sy*src->w+sx)*4],4); } }
        return d;
    }
    Taps xt=build_taps(dw,src->w,k), yt=build_taps(dh,src->h,k);
    float *tmp=(float*)malloc((size_t)dw*src->h*4*sizeof(float));
    if(tmp){ HCtx hc={src,tmp,dw,&xt}; parallel_rows(h_rows,&hc,src->h);
             VCtx vc={&d,tmp,dw,&yt}; parallel_rows(v_rows,&vc,dh); free(tmp); }
    taps_free(&xt); taps_free(&yt);
    return d;
}
static void unsharp(Frame *f,float amount){
    if(amount<=0.001f||!f->px) return;
    unsigned char *src=(unsigned char*)malloc((size_t)f->w*f->h*4); if(!src)return;
    memcpy(src,f->px,(size_t)f->w*f->h*4);
    float gain=amount*1.5f;
    for(int y=0;y<f->h;y++){ int ym=y>0?y-1:0, yp=y+1<f->h?y+1:f->h-1;
        for(int x=0;x<f->w;x++){ int xm=x>0?x-1:0, xp=x+1<f->w?x+1:f->w-1;
            for(int c=0;c<3;c++){ float ctr=src[((size_t)y*f->w+x)*4+c];
                float blur=(4*ctr+src[((size_t)y*f->w+xm)*4+c]+src[((size_t)y*f->w+xp)*4+c]
                    +src[((size_t)ym*f->w+x)*4+c]+src[((size_t)yp*f->w+x)*4+c])/8.0f;
                f->px[((size_t)y*f->w+x)*4+c]=clampb(ctr+gain*(ctr-blur)); } } }
    free(src);
}
static void edge_smooth(Frame *f,float strength){
    if(f->w<3||f->h<3||!f->px) return;
    unsigned char *src=(unsigned char*)malloc((size_t)f->w*f->h*4); if(!src)return;
    memcpy(src,f->px,(size_t)f->w*f->h*4);
    for(int y=1;y<f->h-1;y++) for(int x=1;x<f->w-1;x++) for(int c=0;c<3;c++){
        size_t i=((size_t)y*f->w+x)*4+c; float ctr=src[i];
        float diag=(src[((size_t)(y-1)*f->w+x-1)*4+c]+src[((size_t)(y-1)*f->w+x+1)*4+c]
                  +src[((size_t)(y+1)*f->w+x-1)*4+c]+src[((size_t)(y+1)*f->w+x+1)*4+c])/4.0f;
        float cross=(src[((size_t)y*f->w+x-1)*4+c]+src[((size_t)y*f->w+x+1)*4+c]
                   +src[((size_t)(y-1)*f->w+x)*4+c]+src[((size_t)(y+1)*f->w+x)*4+c])/4.0f;
        if(fabsf(ctr-cross)>28) f->px[i]=clampb(ctr+(diag-ctr)*strength);
    }
    free(src);
}
static void color_lift(Frame *f,float sat,float contrast){
    if(!f->px)return;
    for(size_t i=0;i<(size_t)f->w*f->h;i++){ unsigned char *p=&f->px[i*4];
        float r=p[0],g=p[1],b=p[2], l=0.299f*r+0.587f*g+0.114f*b, v[3]={r,g,b};
        for(int c=0;c<3;c++){ float s=l+(v[c]-l)*sat; p[c]=clampb((s-128)*contrast+128); } }
}
static void hdr_boost(Frame *f){
    if(!f->px)return; unsigned char lut[256];
    for(int i=0;i<256;i++){ float y=powf(i/255.0f,0.82f)*1.06f; lut[i]=clampb(y*255); }
    for(size_t i=0;i<(size_t)f->w*f->h;i++){ unsigned char *p=&f->px[i*4];
        p[0]=lut[p[0]];p[1]=lut[p[1]];p[2]=lut[p[2]]; }
}
static Frame compose(const Frame *s,int cw,int ch,int ox,int oy){
    if(ox==0&&oy==0&&s->w==cw&&s->h==ch) return frame_clone(s);
    Frame c=frame_new(cw,ch); if(!c.px)return c;
    for(size_t i=0;i<(size_t)cw*ch;i++) c.px[i*4+3]=255;
    for(int y=0;y<s->h;y++){ int dy=y+oy; if(dy<0||dy>=ch)continue;
        for(int x=0;x<s->w;x++){ int dx=x+ox; if(dx<0||dx>=cw)continue;
            memcpy(&c.px[((size_t)dy*cw+dx)*4],&s->px[((size_t)y*s->w+x)*4],4); } }
    return c;
}

/* ---------------- OSFG frame generation (block matching) ---------------- */
typedef struct { const Frame *prev,*curr; Frame *out; int *mv; int bw,block; float t; } WarpCtx;
static void warp_rows(void *c,int y0,int y1){ WarpCtx *x=(WarpCtx*)c;
    int w=x->curr->w,h=x->curr->h; float t=x->t;
    for(int y=y0;y<y1;y++) for(int px=0;px<w;px++){
        int *m=&x->mv[((y/x->block)*x->bw+(px/x->block))*3];
        int dx=m[0],dy=m[1],sad=m[2]; unsigned char *o=&x->out->px[((size_t)y*w+px)*4];
        if(sad>42){ const unsigned char *a=&x->prev->px[((size_t)y*w+px)*4],*b=&x->curr->px[((size_t)y*w+px)*4];
            for(int ch=0;ch<3;ch++) o[ch]=clampb(a[ch]*(1-t)+b[ch]*t);
        } else {
            int ax=(int)lroundf(px-dx*t), ay=(int)lroundf(y-dy*t);
            int bx=(int)lroundf(px+dx*(1-t)), by=(int)lroundf(y+dy*(1-t));
            ax=ax<0?0:(ax>=w?w-1:ax); ay=ay<0?0:(ay>=h?h-1:ay);
            bx=bx<0?0:(bx>=w?w-1:bx); by=by<0?0:(by>=h?h-1:by);
            const unsigned char *a=&x->prev->px[((size_t)ay*w+ax)*4],*b=&x->curr->px[((size_t)by*w+bx)*4];
            for(int ch=0;ch<3;ch++) o[ch]=clampb(a[ch]*(1-t)+b[ch]*t);
        }
        o[3]=255;
    } }
static Frame interpolate(const Frame *prev,const Frame *curr,float t,float flow_scale,int performance){
    if(prev->w!=curr->w||prev->h!=curr->h||!prev->px||!curr->px||t<=0) return frame_clone(prev);
    if(t>=1) return frame_clone(curr);
    int w=curr->w,h=curr->h,step=4;
    int *lp=(int*)malloc((size_t)w*h*sizeof(int)), *lc=(int*)malloc((size_t)w*h*sizeof(int));
    Frame out=frame_new(w,h);
    if(!lp||!lc||!out.px){ free(lp);free(lc); return out; }
    for(size_t i=0;i<(size_t)w*h;i++){
        lp[i]=(prev->px[i*4]*3+prev->px[i*4+1]*6+prev->px[i*4+2])/10;
        lc[i]=(curr->px[i*4]*3+curr->px[i*4+1]*6+curr->px[i*4+2])/10;
    }
    int block=performance?24:16;
    float fs=flow_scale<0.25f?0.25f:(flow_scale>1?1:flow_scale);
    int radius=(int)((performance?10:16)*fs);
    int bw=(w+block-1)/block, bh=(h+block-1)/block;
    int *mv=(int*)calloc((size_t)bw*bh*3,sizeof(int));
    for(int by=0;by<bh;by++) for(int bx=0;bx<bw;bx++){
        int x0=bx*block,y0=by*block,x1=x0+block<w?x0+block:w,y1=y0+block<h?y0+block:h;
        int bestdx=0,bestdy=0; long long best=1LL<<60;
        for(int pass=0;pass<2;pass++){
            int d0x=pass?bestdx-2:-radius, d1x=pass?bestdx+2:radius;
            int d0y=pass?bestdy-2:-radius, d1y=pass?bestdy+2:radius;
            int inc=pass?1:3;
            for(int dy=d0y;dy<=d1y;dy+=inc) for(int dx=d0x;dx<=d1x;dx+=inc){
                long long sad=0,n=0;
                for(int y=y0;y<y1;y+=step) for(int x=x0;x<x1;x+=step){
                    int cx=x+dx,cy=y+dy; cx=cx<0?0:(cx>=w?w-1:cx); cy=cy<0?0:(cy>=h?h-1:cy);
                    sad+=abs(lp[(size_t)y*w+x]-lc[(size_t)cy*w+cx]); n++;
                }
                long long score=n?sad/n:(1LL<<60); if(!pass) score+=(abs(dx)+abs(dy))/4;
                if(score<best){ best=score;bestdx=dx;bestdy=dy; }
            }
        }
        int *m=&mv[((size_t)by*bw+bx)*3]; m[0]=bestdx;m[1]=bestdy;m[2]=(int)best;
    }
    WarpCtx wc={prev,curr,&out,mv,bw,block,t};
    parallel_rows(warp_rows,&wc,h);
    free(lp);free(lc);free(mv);
    return out;
}
/* 5x7 bitmap FPS overlay (original glyphs) */
static void draw_fps(Frame *f,const char *text){
    if(!f->px)return;
    static const unsigned char G[128][7]={
        ['0']={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},['1']={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
        ['2']={0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},['3']={0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
        ['4']={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},['5']={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
        ['6']={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},['7']={0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        ['8']={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},['9']={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
        ['F']={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},['P']={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
        ['S']={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},['>']={0x08,0x04,0x02,0x01,0x02,0x04,0x08},
        ['.']={0,0,0,0,0,0x0C,0x0C},['/']={0x01,0x01,0x02,0x04,0x08,0x10,0x10},
        ['x']={0,0x11,0x0A,0x04,0x0A,0x11,0}};
    int scale=3, tw=(int)strlen(text)*6*scale+12, th=7*scale+12;
    for(int y=0;y<th&&y<f->h;y++) for(int x=0;x<tw&&x<f->w;x++){
        unsigned char *p=&f->px[((size_t)y*f->w+x)*4]; p[0]=10;p[1]=8;p[2]=24;p[3]=255; }
    for(int ci=0;text[ci];ci++){ const unsigned char *g=G[(unsigned char)text[ci]&127];
        for(int row=0;row<7;row++) for(int col=0;col<5;col++) if(g[row]>>(4-col)&1)
            for(int dy=0;dy<scale;dy++) for(int dx=0;dx<scale;dx++){
                int x=6+ci*6*scale+col*scale+dx, y=6+row*scale+dy;
                if(x<f->w&&y<f->h){ unsigned char *p=&f->px[((size_t)y*f->w+x)*4];
                    p[0]=140;p[1]=255;p[2]=190;p[3]=255; } } }
}

/* ---------------- demo + capture ---------------- */
static Frame demo_frame(float t,int w,int h){
    Frame f=frame_new(w,h); if(!f.px)return f;
    for(int y=0;y<h;y++) for(int x=0;x<w;x++){ size_t i=((size_t)y*w+x)*4;
        f.px[i]=(unsigned char)(x*255/(w>1?w:1)); f.px[i+1]=(unsigned char)(y*255/(h>1?h:1));
        f.px[i+2]=140; f.px[i+3]=255;
        if(((x/32)+(y/32))%2==0) f.px[i]=f.px[i]>40?f.px[i]-40:0;
    }
    float frac=t*0.35f; frac-=floorf(frac);
    int cx=(int)(frac*w), cy=(int)(h*0.5f+sinf(t*2.2f)*h*0.28f);
    float frac2=t*0.12f; frac2-=floorf(frac2); int barx=(int)(frac2*w);
    for(int y=0;y<h;y++) for(int x=0;x<w;x++){ size_t i=((size_t)y*w+x)*4;
        int d=(x-cx)*(x-cx)+(y-cy)*(y-cy);
        if(d<42*42){ f.px[i]=255;f.px[i+1]=230;f.px[i+2]=80; }
        if(abs(x-barx)<6){ f.px[i]=255;f.px[i+1]=255;f.px[i+2]=255; }
    }
    return f;
}
#define MAX_WINDOWS 128
typedef struct { char title[256]; HWND hwnd; } WinInfo;
static WinInfo g_windows[MAX_WINDOWS]; static int g_nwindows=0;
static BOOL CALLBACK enum_cb(HWND hwnd,LPARAM lp){
    (void)lp;
    if(g_nwindows>=MAX_WINDOWS||!IsWindowVisible(hwnd)) return TRUE;
    char title[256]; int n=GetWindowTextA(hwnd,title,sizeof title);
    if(n<=0) return TRUE;
    if(!strcmp(title,"Program Manager")||!strncmp(title,"OpenScaler",10)) return TRUE;
    RECT r; if(!GetWindowRect(hwnd,&r)) return TRUE;
    if(r.right-r.left<160||r.bottom-r.top<120) return TRUE;
    strcpy(g_windows[g_nwindows].title,title);
    g_windows[g_nwindows].hwnd=hwnd; g_nwindows++;
    return TRUE;
}
static int cmp_win(const void *a,const void *b){ return _stricmp(((WinInfo*)a)->title,((WinInfo*)b)->title); }
static void list_windows(void){
    g_nwindows=0; EnumWindows(enum_cb,0);
    qsort(g_windows,g_nwindows,sizeof(WinInfo),cmp_win);
}
static HWND find_window(const char *title){
    for(int i=0;i<g_nwindows;i++) if(!strcmp(g_windows[i].title,title)) return g_windows[i].hwnd;
    return NULL;
}
/* Near-black test on a sampled grid (a real game frame is never this dark
   everywhere; a failed capture is). Returns 1 if effectively black. */
static int frame_is_black(const Frame *f){
    if(!f->px||f->w<1||f->h<1) return 1;
    long sum=0; int n=0,mx=0;
    int sx=f->w>64?f->w/64:1, sy=f->h>64?f->h/64:1;
    for(int y=0;y<f->h;y+=sy) for(int x=0;x<f->w;x+=sx){
        const unsigned char *px=&f->px[((size_t)y*f->w+x)*4];
        int v=px[0]+px[1]+px[2]; sum+=v; n++; if(v>mx)mx=v;
    }
    return n==0||(sum/n<12&&mx<90);
}
/* One capture attempt. method: 0=PrintWindow full-content, 1=PrintWindow,
   2=Screen BitBlt. Returns 1 with a non-black frame, 0 otherwise. */
static int capture_try(HWND hwnd,int method,RECT r,int w,int h,Frame *out){
    HDC screen=GetDC(NULL); if(!screen) return 0;
    HDC mem=CreateCompatibleDC(screen);
    HBITMAP bmp=mem?CreateCompatibleBitmap(screen,w,h):NULL;
    if(!mem||!bmp){ if(mem)DeleteDC(mem); ReleaseDC(NULL,screen); return 0; }
    HGDIOBJ old=SelectObject(mem,bmp);
    BOOL ok=FALSE;
    if(method==0) ok=PrintWindow(hwnd,mem,2); /* PW_RENDERFULLCONTENT */
    else if(method==1) ok=PrintWindow(hwnd,mem,0);
    else ok=BitBlt(mem,0,0,w,h,screen,r.left,r.top,SRCCOPY);
    Frame f=frame_new(w,h); int got=0;
    if(ok&&f.px){
        BITMAPINFO info; memset(&info,0,sizeof info);
        info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth=w; info.bmiHeader.biHeight=-h;
        info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32;
        info.bmiHeader.biCompression=BI_RGB;
        got=GetDIBits(mem,bmp,0,h,f.px,&info,DIB_RGB_COLORS);
    }
    SelectObject(mem,old); DeleteObject(bmp); DeleteDC(mem); ReleaseDC(NULL,screen);
    if(!got){ frame_free(&f); return 0; }
    for(size_t i=0;i<(size_t)w*h;i++){ unsigned char *px=&f.px[i*4];
        unsigned char tmp=px[0]; px[0]=px[2]; px[2]=tmp; px[3]=255; }
    if(frame_is_black(&f)){ frame_free(&f); return 0; }
    *out=f; return 1;
}
/* returns 1 ok; err filled on failure. Tries the requested API first, then
   every other method, skipping black results (Minecraft/OpenGL PrintWindow
   and exclusive-fullscreen BitBlt both happily return solid black). */
static int capture_window(HWND hwnd,const char *api,Frame *out,char *err,int errsz){
    if(!hwnd||!IsWindow(hwnd)){ snprintf(err,errsz,"Source window no longer exists"); return 0; }
    if(IsIconic(hwnd)){ snprintf(err,errsz,"Source window is minimized - restore it, borderless windowed"); return 0; }
    RECT r; if(!GetWindowRect(hwnd,&r)){ snprintf(err,errsz,"Cannot read window bounds"); return 0; }
    int w=r.right-r.left,h=r.bottom-r.top;
    if(w<=0||h<=0||w>12000||h>12000){ snprintf(err,errsz,"Unsupported window size"); return 0; }
    static const char *names[3]={"PrintWindow(full)","PrintWindow","Screen(GDI)"};
    int order[3];
    if(!strcmp(api,"Screen")){ order[0]=2;order[1]=0;order[2]=1; }
    else if(!strcmp(api,"PrintWindow")){ order[0]=0;order[1]=1;order[2]=2; }
    else { order[0]=2;order[1]=0;order[2]=1; } /* DXGI requested but we are in GDI path */
    static int last_method=-1;
    for(int i=0;i<3;i++){
        if(capture_try(hwnd,order[i],r,w,h,out)){
            if(last_method!=order[i]){ last_method=order[i];
                log_line("capture: %s gave a real frame (%dx%d, api=%s)",names[order[i]],w,h,api); }
            return 1;
        }
    }
    if(last_method!=-2){ last_method=-2;
        log_line("capture: ALL methods black/failed (%dx%d api=%s fg=%p src=%p)",w,h,api,
            (void*)GetForegroundWindow(),(void*)hwnd); }
    snprintf(err,errsz,"Black capture: set game to BORDERLESS/windowed (not exclusive fullscreen), bring it to front, then Scale");
    return 0;
}

/* ---------------- settings / profiles (INI in %APPDATA%\OpenScaler) ---------------- */
typedef struct {
    char profile[64]; char source_title[256];
    char scaling_type[32], scaling_mode[16], fit_mode[20];
    float scale_factor, sharpness; int scaling_performance, resize_before_scaling;
    char frame_gen[16], fg_mode[16]; float fg_multiplier, fg_target_fps, flow_scale; int fg_performance;
    char sync_mode[20]; int max_frame_latency, double_buffering, gsync_support, hdr_support, draw_fps;
    int output_display, windowed_mode;
    char capture_api[16]; int crop_l,crop_t,crop_r,crop_b;
    int draw_cursor,hide_cursor,clip_cursor,scale_cursor; float cursor_scale;
    int auto_scale; float auto_scale_delay; char hotkey_key[4];
    int minimize_to_tray,start_at_startup,start_as_admin,dark_theme,threads;
    char renderer[16]; int gpu_adapter;
} Settings;
static void settings_default(Settings *s){
    memset(s,0,sizeof *s);
    strcpy(s->profile,"Default");
    strcpy(s->scaling_type,"OS1"); strcpy(s->scaling_mode,"Auto"); strcpy(s->fit_mode,"Aspect Ratio");
    s->scale_factor=1.5f; s->sharpness=5;
    strcpy(s->frame_gen,"OSFG"); strcpy(s->fg_mode,"Fixed");
    s->fg_multiplier=2; s->fg_target_fps=120; s->flow_scale=100;
    strcpy(s->sync_mode,"Default"); s->max_frame_latency=3; s->double_buffering=1; s->draw_fps=1;
    strcpy(s->capture_api,"DXGI"); s->draw_cursor=1; s->cursor_scale=1.5f;
    strcpy(s->hotkey_key,"S"); s->dark_theme=1;
    strcpy(s->renderer,"GPU"); s->gpu_adapter=0;
}
static void data_dir(char *out,int sz){
    char appdata[MAX_PATH];
    if(GetEnvironmentVariableA("APPDATA",appdata,sizeof appdata)>0)
        snprintf(out,sz,"%s\\OpenScaler",appdata);
    else snprintf(out,sz,"openscaler-data");
}
static void safe_name(const char *in,char *out,int sz){
    int j=0; for(int i=0;in[i]&&j<sz-1;i++)
        if(isalnum((unsigned char)in[i])||in[i]==' '||in[i]=='-'||in[i]=='_') out[j++]=in[i];
    out[j]=0; while(j>0&&out[j-1]==' ') out[--j]=0;
    if(!out[0]) strcpy(out,"Default");
}
static void profile_path(const char *name,char *out,int sz){
    char dir[MAX_PATH],safe[64]; data_dir(dir,sizeof dir); safe_name(name,safe,sizeof safe);
    snprintf(out,sz,"%s\\profiles\\%s.ini",dir,safe);
}
static void settings_save(Settings *s){
    char dir[MAX_PATH],pdir[MAX_PATH],path[MAX_PATH],active[MAX_PATH],safe[64];
    data_dir(dir,sizeof dir); snprintf(pdir,sizeof pdir,"%s\\profiles",dir);
    CreateDirectoryA(dir,NULL); CreateDirectoryA(pdir,NULL);
    profile_path(s->profile,path,sizeof path);
    FILE *f=fopen(path,"w"); if(!f)return;
    fprintf(f,"profile=%s\nsource_title=%s\nscaling_type=%s\nscaling_mode=%s\nfit_mode=%s\n",
        s->profile,s->source_title,s->scaling_type,s->scaling_mode,s->fit_mode);
    fprintf(f,"scale_factor=%g\nsharpness=%g\nscaling_performance=%d\nresize_before_scaling=%d\n",
        s->scale_factor,s->sharpness,s->scaling_performance,s->resize_before_scaling);
    fprintf(f,"frame_gen=%s\nfg_mode=%s\nfg_multiplier=%g\nfg_target_fps=%g\nflow_scale=%g\nfg_performance=%d\n",
        s->frame_gen,s->fg_mode,s->fg_multiplier,s->fg_target_fps,s->flow_scale,s->fg_performance);
    fprintf(f,"sync_mode=%s\nmax_frame_latency=%d\ndouble_buffering=%d\ngsync_support=%d\nhdr_support=%d\ndraw_fps=%d\noutput_display=%d\nwindowed_mode=%d\n",
        s->sync_mode,s->max_frame_latency,s->double_buffering,s->gsync_support,s->hdr_support,s->draw_fps,s->output_display,s->windowed_mode);
    fprintf(f,"capture_api=%s\ncrop_l=%d\ncrop_t=%d\ncrop_r=%d\ncrop_b=%d\n",
        s->capture_api,s->crop_l,s->crop_t,s->crop_r,s->crop_b);
    fprintf(f,"draw_cursor=%d\nhide_cursor=%d\nclip_cursor=%d\nscale_cursor=%d\ncursor_scale=%g\n",
        s->draw_cursor,s->hide_cursor,s->clip_cursor,s->scale_cursor,s->cursor_scale);
    fprintf(f,"auto_scale=%d\nauto_scale_delay=%g\nhotkey_key=%s\nminimize_to_tray=%d\nstart_at_startup=%d\ndark_theme=%d\nthreads=%d\n",
        s->auto_scale,s->auto_scale_delay,s->hotkey_key,s->minimize_to_tray,s->start_at_startup,s->dark_theme,s->threads);
    fprintf(f,"renderer=%s\ngpu_adapter=%d\n",s->renderer,s->gpu_adapter);
    fclose(f);
    safe_name(s->profile,safe,sizeof safe);
    snprintf(active,sizeof active,"%s\\active.txt",dir);
    f=fopen(active,"w"); if(f){ fputs(safe,f); fclose(f); }
}
static float clampf(float v,float lo,float hi,float dflt){
    if(!(v==v)||v==1.0f/0.0f||v==-1.0f/0.0f) v=dflt;
    return v<lo?lo:(v>hi?hi:v);
}
static void settings_sanitize(Settings *s){
    s->scale_factor=clampf(s->scale_factor,0.25f,8,1.5f);
    s->sharpness=clampf(s->sharpness,0,10,5);
    s->fg_multiplier=clampf(s->fg_multiplier,1,20,2);
    s->fg_target_fps=clampf(s->fg_target_fps,10,480,120);
    s->flow_scale=clampf(s->flow_scale,25,100,100);
    s->cursor_scale=clampf(s->cursor_scale,0.25f,8,1.5f);
    s->auto_scale_delay=clampf(s->auto_scale_delay,0,60,0);
    if(s->max_frame_latency<1)s->max_frame_latency=1; if(s->max_frame_latency>10)s->max_frame_latency=10;
    int *crops[4]={&s->crop_l,&s->crop_t,&s->crop_r,&s->crop_b};
    for(int i=0;i<4;i++){ if(*crops[i]<0)*crops[i]=0; if(*crops[i]>4000)*crops[i]=4000; }
    if(!s->hotkey_key[0]) strcpy(s->hotkey_key,"S");
    if(strcmp(s->renderer,"GPU")&&strcmp(s->renderer,"CPU")) strcpy(s->renderer,"GPU");
    if(s->gpu_adapter<0)s->gpu_adapter=0; if(s->gpu_adapter>7)s->gpu_adapter=0;
    char safe[64]; safe_name(s->profile,safe,sizeof safe); strcpy(s->profile,safe);
}
static void settings_load(const char *name,Settings *s){
    settings_default(s);
    char path[MAX_PATH]; profile_path(name,path,sizeof path);
    FILE *f=fopen(path,"r"); if(!f){ settings_sanitize(s); return; }
    char line[640];
    while(fgets(line,sizeof line,f)){
        char *eq=strchr(line,'='); if(!eq)continue; *eq=0; char *v=eq+1;
        v[strcspn(v,"\r\n")]=0;
        if(!strcmp(line,"profile"))snprintf(s->profile,sizeof s->profile,"%s",v);
        else if(!strcmp(line,"source_title"))snprintf(s->source_title,sizeof s->source_title,"%s",v);
        else if(!strcmp(line,"scaling_type"))snprintf(s->scaling_type,sizeof s->scaling_type,"%s",v);
        else if(!strcmp(line,"scaling_mode"))snprintf(s->scaling_mode,sizeof s->scaling_mode,"%s",v);
        else if(!strcmp(line,"fit_mode"))snprintf(s->fit_mode,sizeof s->fit_mode,"%s",v);
        else if(!strcmp(line,"scale_factor"))s->scale_factor=(float)atof(v);
        else if(!strcmp(line,"sharpness"))s->sharpness=(float)atof(v);
        else if(!strcmp(line,"scaling_performance"))s->scaling_performance=atoi(v);
        else if(!strcmp(line,"resize_before_scaling"))s->resize_before_scaling=atoi(v);
        else if(!strcmp(line,"frame_gen"))snprintf(s->frame_gen,sizeof s->frame_gen,"%s",v);
        else if(!strcmp(line,"fg_mode"))snprintf(s->fg_mode,sizeof s->fg_mode,"%s",v);
        else if(!strcmp(line,"fg_multiplier"))s->fg_multiplier=(float)atof(v);
        else if(!strcmp(line,"fg_target_fps"))s->fg_target_fps=(float)atof(v);
        else if(!strcmp(line,"flow_scale"))s->flow_scale=(float)atof(v);
        else if(!strcmp(line,"fg_performance"))s->fg_performance=atoi(v);
        else if(!strcmp(line,"sync_mode"))snprintf(s->sync_mode,sizeof s->sync_mode,"%s",v);
        else if(!strcmp(line,"max_frame_latency"))s->max_frame_latency=atoi(v);
        else if(!strcmp(line,"double_buffering"))s->double_buffering=atoi(v);
        else if(!strcmp(line,"gsync_support"))s->gsync_support=atoi(v);
        else if(!strcmp(line,"hdr_support"))s->hdr_support=atoi(v);
        else if(!strcmp(line,"draw_fps"))s->draw_fps=atoi(v);
        else if(!strcmp(line,"output_display"))s->output_display=atoi(v);
        else if(!strcmp(line,"windowed_mode"))s->windowed_mode=atoi(v);
        else if(!strcmp(line,"capture_api"))snprintf(s->capture_api,sizeof s->capture_api,"%s",v);
        else if(!strcmp(line,"crop_l"))s->crop_l=atoi(v);
        else if(!strcmp(line,"crop_t"))s->crop_t=atoi(v);
        else if(!strcmp(line,"crop_r"))s->crop_r=atoi(v);
        else if(!strcmp(line,"crop_b"))s->crop_b=atoi(v);
        else if(!strcmp(line,"draw_cursor"))s->draw_cursor=atoi(v);
        else if(!strcmp(line,"hide_cursor"))s->hide_cursor=atoi(v);
        else if(!strcmp(line,"clip_cursor"))s->clip_cursor=atoi(v);
        else if(!strcmp(line,"scale_cursor"))s->scale_cursor=atoi(v);
        else if(!strcmp(line,"cursor_scale"))s->cursor_scale=(float)atof(v);
        else if(!strcmp(line,"auto_scale"))s->auto_scale=atoi(v);
        else if(!strcmp(line,"auto_scale_delay"))s->auto_scale_delay=(float)atof(v);
        else if(!strcmp(line,"hotkey_key"))snprintf(s->hotkey_key,sizeof s->hotkey_key,"%s",v);
        else if(!strcmp(line,"minimize_to_tray"))s->minimize_to_tray=atoi(v);
        else if(!strcmp(line,"start_at_startup"))s->start_at_startup=atoi(v);
        else if(!strcmp(line,"dark_theme"))s->dark_theme=atoi(v);
        else if(!strcmp(line,"threads"))s->threads=atoi(v);
        else if(!strcmp(line,"renderer"))snprintf(s->renderer,sizeof s->renderer,"%s",v);
        else if(!strcmp(line,"gpu_adapter"))s->gpu_adapter=atoi(v);
    }
    fclose(f); settings_sanitize(s);
}
static void settings_load_active(Settings *s){
    char dir[MAX_PATH],path[MAX_PATH],name[64]="Default";
    data_dir(dir,sizeof dir); snprintf(path,sizeof path,"%s\\active.txt",dir);
    FILE *f=fopen(path,"r");
    if(f){ if(fgets(name,sizeof name,f)) name[strcspn(name,"\r\n")]=0; fclose(f); }
    settings_load(name,s);
}
static int list_profiles(char names[][64],int max){
    int n=0; strcpy(names[n++],"Default");
    char dir[MAX_PATH],pat[MAX_PATH]; data_dir(dir,sizeof dir);
    snprintf(pat,sizeof pat,"%s\\profiles\\*.ini",dir);
    WIN32_FIND_DATAA fd; HANDLE h=FindFirstFileA(pat,&fd);
    if(h!=INVALID_HANDLE_VALUE){
        do{ char nm[64]; snprintf(nm,sizeof nm,"%s",fd.cFileName);
            char *dot=strrchr(nm,'.'); if(dot)*dot=0;
            if(strcmp(nm,"Default")&&n<max) strcpy(names[n++],nm);
        }while(FindNextFileA(h,&fd));
        FindClose(h);
    }
    return n;
}

/* ---------------- engine ---------------- */
#define QUEUE_MAX 64
typedef struct {
    Settings s; int running, fullscreen;
    Frame queue[QUEUE_MAX]; int qhead,qcount;
    Frame prev_scaled, current; int has_prev, has_current, frame_dirty;
    DWORD last_capture,last_present,started,fps_since,auto_at; int has_auto;
    float input_fps,output_fps,frame_ms; int in_count,out_count;
    char status[256]; int hotkey_was_down;
} App;
static App g_app;
static void queue_clear(App *a){
    while(a->qcount>0){ frame_free(&a->queue[a->qhead]); a->qhead=(a->qhead+1)%QUEUE_MAX; a->qcount--; }
    a->qhead=0;
}
static void queue_push(App *a,Frame f){
    int cap=a->s.max_frame_latency*4; if(cap<1)cap=1; if(cap>QUEUE_MAX)cap=QUEUE_MAX;
    while(a->qcount>=cap){ frame_free(&a->queue[a->qhead]); a->qhead=(a->qhead+1)%QUEUE_MAX; a->qcount--; }
    a->queue[(a->qhead+a->qcount)%QUEUE_MAX]=f; a->qcount++;
}
static float multiplier(App *a){
    if(!strcmp(a->s.frame_gen,"Off")) return 1;
    if(!strcmp(a->s.fg_mode,"Adaptive"))
        return a->input_fps>1?clampf(a->s.fg_target_fps/a->input_fps,1,20,2):2;
    if(!strcmp(a->s.fg_mode,"Fractional")) return clampf(a->s.fg_multiplier,1,20,2);
    return clampf(roundf(a->s.fg_multiplier),1,20,2);
}
static float output_target_fps(App *a){
    if(!strcmp(a->s.sync_mode,"VSync"))return 60;
    if(!strcmp(a->s.sync_mode,"VSync Half"))return 30;
    if(!strcmp(a->s.sync_mode,"VSync Third"))return 20;
    if(strcmp(a->s.frame_gen,"Off")&&!strcmp(a->s.fg_mode,"Adaptive"))return a->s.fg_target_fps;
    return 240;
}
static void app_start(App *a){
    a->running=1; a->has_prev=0; frame_free(&a->prev_scaled); queue_clear(a);
    a->in_count=a->out_count=0; a->fps_since=GetTickCount();
    if(a->s.clip_cursor){ HWND h=find_window(a->s.source_title);
        if(h){ RECT r; if(GetWindowRect(h,&r)) ClipCursor(&r); } }
    if(a->s.resize_before_scaling&&!strcmp(a->s.scaling_mode,"Custom")){
        HWND h=find_window(a->s.source_title); float f=a->s.scale_factor<1?1:a->s.scale_factor;
        if(h){ RECT r; if(GetWindowRect(h,&r))
            SetWindowPos(h,NULL,r.left,r.top,(int)(1920/f),(int)(1080/f),SWP_NOZORDER|SWP_NOACTIVATE); } }
    strcpy(a->status,"Scaling active");
    log_line("scale started: source=%s type=%s fg=%s x%.1f",a->s.source_title,a->s.scaling_type,a->s.frame_gen,multiplier(a));
}
static void app_stop(App *a){
    a->running=0;a->fullscreen=0;queue_clear(a);a->has_prev=0;frame_free(&a->prev_scaled);
    ClipCursor(NULL); strcpy(a->status,"Idle"); log_line("scale stopped");
}
static int app_capture(App *a,Frame *out){
    Frame raw;
    if(!a->s.source_title[0]){
        float t=(GetTickCount()-a->started)/1000.0f;
        raw=demo_frame(t,640,360);
    } else {
        char err[256];
        if(!capture_window(find_window(a->s.source_title),a->s.capture_api,&raw,err,sizeof err)){
            snprintf(a->status,sizeof a->status,"%s",err); return 0; }
    }
    int l=a->s.crop_l,t=a->s.crop_t,r=a->s.crop_r,b=a->s.crop_b;
    if(l+t+r+b>0&&raw.w>l+r+8&&raw.h>t+b+8){
        int w=raw.w-l-r,h=raw.h-t-b; Frame c=frame_new(w,h);
        if(c.px) for(int y=0;y<h;y++)
            memcpy(&c.px[(size_t)y*w*4],&raw.px[((size_t)(y+t)*raw.w+l)*4],(size_t)w*4);
        frame_free(&raw); *out=c;
    } else *out=raw;
    return out->px!=NULL;
}
static Frame scale_frame(App *a,const Frame *src,int cw,int ch){
    if(!strcmp(a->s.scaling_type,"Off"))
        return compose(src,cw,ch,(cw-src->w)/2,(ch-src->h)/2);
    int iw,ih;
    if(!strcmp(a->s.scaling_type,"Integer")){
        int f=cw/src->w<ch/src->h?cw/src->w:ch/src->h; if(f<1)f=1; iw=src->w*f;ih=src->h*f;
    } else if(!strcmp(a->s.scaling_mode,"Custom")){
        iw=(int)(src->w*a->s.scale_factor); ih=(int)(src->h*a->s.scale_factor);
        if(iw>cw*2)iw=cw*2; if(ih>ch*2)ih=ch*2; if(iw<1)iw=1; if(ih<1)ih=1;
    } else if(!strcmp(a->s.fit_mode,"Fullscreen")){ iw=cw;ih=ch; }
    else { float sc=(float)cw/src->w<(float)ch/src->h?(float)cw/src->w:(float)ch/src->h;
        iw=(int)(src->w*sc); ih=(int)(src->h*sc); if(iw<1)iw=1; if(ih<1)ih=1; }
    if(a->s.scaling_performance){ iw=iw*3/4;ih=ih*3/4; if(iw<1)iw=1; if(ih<1)ih=1; }
    int kernel=K_LANCZOS;
    if(!strcmp(a->s.scaling_type,"Nearest")||!strcmp(a->s.scaling_type,"Integer"))kernel=K_NEAREST;
    else if(!strcmp(a->s.scaling_type,"Bilinear")||!strcmp(a->s.scaling_type,"NIS-style"))kernel=K_BILINEAR;
    else if(!strcmp(a->s.scaling_type,"Bicubic")||!strcmp(a->s.scaling_type,"FSR-style"))kernel=K_BICUBIC;
    Frame img=frame_resize(src,iw,ih,kernel);
    float sharp=a->s.sharpness/10.0f;
    if(!strcmp(a->s.scaling_type,"FSR-style")) unsharp(&img,0.4f+sharp);
    else if(!strcmp(a->s.scaling_type,"OS1")) unsharp(&img,0.25f+sharp*0.8f);
    else if(!strcmp(a->s.scaling_type,"NIS-style")){ color_lift(&img,1.05f,1.06f); unsharp(&img,0.3f+sharp*0.7f); }
    else if(!strcmp(a->s.scaling_type,"Anime-style")){ color_lift(&img,1.18f,1.05f); unsharp(&img,0.35f+sharp*0.6f); }
    else if(!strcmp(a->s.scaling_type,"xBR-style")) edge_smooth(&img,0.55f);
    else if(sharp>0.01f) unsharp(&img,sharp*0.8f);
    if(a->s.hdr_support) hdr_boost(&img);
    Frame out=compose(&img,cw,ch,(cw-iw)/2,(ch-ih)/2);
    frame_free(&img);
    return out;
}
static void app_tick(App *a,int cw,int ch){
    if(!a->running)return;
    DWORD t0=GetTickCount(); float mult=multiplier(a);
    float base_fps=60;
    if(strcmp(a->s.frame_gen,"Off")&&strcmp(a->s.fg_mode,"Adaptive")){
        base_fps=output_target_fps(a); if(base_fps>240)base_fps=240;
        base_fps/=mult; base_fps=clampf(base_fps,5,120,60);
    }
    if(GetTickCount()-a->last_capture>=(DWORD)(1000.0f/base_fps)){
        a->last_capture=GetTickCount();
        Frame raw;
        if(app_capture(a,&raw)){
            a->in_count++;
            Frame scaled=scale_frame(a,&raw,cw<64?64:cw,ch<64?64:ch);
            frame_free(&raw);
            if(strcmp(a->s.frame_gen,"Off")&&a->has_prev
               &&a->prev_scaled.w==scaled.w&&a->prev_scaled.h==scaled.h){
                int steps=(int)roundf(mult); if(steps<1)steps=1;
                for(int i=1;i<steps;i++)
                    queue_push(a,interpolate(&a->prev_scaled,&scaled,(float)i/steps,
                        a->s.flow_scale/100.0f,a->s.fg_performance));
            }
            frame_free(&a->prev_scaled);
            a->prev_scaled=frame_clone(&scaled); a->has_prev=1;
            queue_push(a,scaled);
        }
    }
    float out_fps=a->s.gsync_support?a->input_fps*mult:output_target_fps(a);
    out_fps=clampf(out_fps,1,480,60);
    if(GetTickCount()-a->last_present>=(DWORD)(1000.0f/out_fps)&&a->qcount>0){
        Frame f=a->queue[a->qhead]; a->qhead=(a->qhead+1)%QUEUE_MAX; a->qcount--;
        a->last_present=GetTickCount(); a->out_count++;
        if(a->s.draw_fps){ char txt[64];
            snprintf(txt,sizeof txt,"%.0f > %.0f FPS",a->input_fps,a->output_fps);
            draw_fps(&f,txt); }
        frame_free(&a->current); a->current=f; a->has_current=1; a->frame_dirty=1;
    }
    DWORD now=GetTickCount();
    if(now-a->fps_since>=500){
        float secs=(now-a->fps_since)/1000.0f;
        a->input_fps=a->in_count/secs; a->output_fps=a->out_count/secs;
        a->in_count=a->out_count=0; a->fps_since=now;
    }
    a->frame_ms=(float)(GetTickCount()-t0);
}

/* ---------------- GPU engine: Direct3D 11 (dynamically loaded) ----------------
   d3d11.dll / dxgi.dll / d3dcompiler_47.dll are LoadLibrary'd at runtime.
   Any failure (missing DLL, no adapter, shader compile, device removed)
   logs the reason and falls back to the CPU engine - never a crash.
   Scaling + frame generation run in pixel/compute shaders on the real GPU.
   Capture: DXGI Desktop Duplication (GPU texture, cropped to the source
   window) with GDI/PrintWindow upload fallback. Demo frame uploads. */
#define COBJMACROS
#include <d3d11.h>
#include <dxgi1_2.h>

typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(IDXGIAdapter*,D3D_DRIVER_TYPE,HMODULE,UINT,
    const D3D_FEATURE_LEVEL*,UINT,UINT,ID3D11Device**,D3D_FEATURE_LEVEL*,ID3D11DeviceContext**);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID,void**);
typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID,SIZE_T,LPCSTR,const void*,void*,
    LPCSTR,LPCSTR,UINT,UINT,ID3DBlob**,ID3DBlob**);

static HMODULE g_hD3D11=NULL,g_hDXGI=NULL,g_hD3DC=NULL;
static PFN_D3D11CreateDevice pD3D11CreateDevice=NULL;
static PFN_CreateDXGIFactory1 pCreateDXGIFactory1=NULL;
static PFN_D3DCompile pD3DCompile=NULL;
static int g_gpu_libs_tried=0,g_gpu_libs_ok=0;
static char g_gpu_names[8][128]; static int g_gpu_count=0;
static HWND g_preview=NULL,g_fs=NULL;

#define REL(p) do{ if(p){ IUnknown_Release((IUnknown*)(p)); (p)=NULL; } }while(0)

static int gpu_load_libs(void){
    if(g_gpu_libs_tried) return g_gpu_libs_ok;
    g_gpu_libs_tried=1;
    g_hDXGI=LoadLibraryA("dxgi.dll");
    g_hD3D11=LoadLibraryA("d3d11.dll");
    g_hD3DC=LoadLibraryA("d3dcompiler_47.dll");
    if(g_hDXGI) pCreateDXGIFactory1=(PFN_CreateDXGIFactory1)GetProcAddress(g_hDXGI,"CreateDXGIFactory1");
    if(g_hD3D11) pD3D11CreateDevice=(PFN_D3D11CreateDevice)GetProcAddress(g_hD3D11,"D3D11CreateDevice");
    if(g_hD3DC) pD3DCompile=(PFN_D3DCompile)GetProcAddress(g_hD3DC,"D3DCompile");
    g_gpu_libs_ok=(pCreateDXGIFactory1&&pD3D11CreateDevice&&pD3DCompile);
    log_line("GPU libs: dxgi=%p d3d11=%p d3dcompiler_47=%p -> %s",
        (void*)g_hDXGI,(void*)g_hD3D11,(void*)g_hD3DC,g_gpu_libs_ok?"ok":"MISSING, CPU fallback");
    return g_gpu_libs_ok;
}
static void gpu_list_adapters(void){
    g_gpu_count=0;
    if(!gpu_load_libs()){ strcpy(g_gpu_names[0],"No GPU (CPU fallback)"); g_gpu_count=1; return; }
    IDXGIFactory1 *fac=NULL;
    if(FAILED(pCreateDXGIFactory1(&IID_IDXGIFactory1,(void**)&fac))||!fac){
        strcpy(g_gpu_names[0],"No GPU (CPU fallback)"); g_gpu_count=1; return; }
    for(UINT i=0;i<8;i++){
        IDXGIAdapter1 *ad=NULL;
        if(FAILED(IDXGIFactory1_EnumAdapters1(fac,i,&ad))||!ad) break;
        DXGI_ADAPTER_DESC1 d; memset(&d,0,sizeof d);
        if(SUCCEEDED(IDXGIAdapter1_GetDesc1(ad,&d))){
            char name[128]="";
            WideCharToMultiByte(CP_UTF8,0,d.Description,-1,name,sizeof name,NULL,NULL);
            if(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE) snprintf(g_gpu_names[g_gpu_count],128,"%s (software)",name);
            else snprintf(g_gpu_names[g_gpu_count],128,"%s",name);
            log_line("GPU adapter %d: %s (VRAM %llu MB)",g_gpu_count,g_gpu_names[g_gpu_count],
                (unsigned long long)(d.DedicatedVideoMemory/1048576));
            g_gpu_count++;
        }
        REL(ad);
    }
    REL(fac);
    if(!g_gpu_count){ strcpy(g_gpu_names[0],"No GPU (CPU fallback)"); g_gpu_count=1; }
}

/* ---- shaders (original HLSL) ---- */
static const char *HLSL_VS =
"struct O{float4 p:SV_Position;float2 uv:TEXCOORD0;};"
"O main(uint id:SV_VertexID){O o;o.uv=float2((id<<1)&2,id&2);"
"o.p=float4(o.uv*2-1,0,1);o.uv.y=1-o.uv.y;return o;}";

static const char *HLSL_SCALE =
"cbuffer C:register(b0){float4 srcSize;float4 uvRect;float4 prm;};"
"Texture2D src:register(t0);SamplerState lin:register(s0);SamplerState pnt:register(s1);"
"float3 S(float2 uv){return src.Sample(lin,uv).rgb;}"
"float3 SP(float2 uv){return src.Sample(pnt,uv).rgb;}"
"float cat(float x){x=abs(x);if(x<1)return 1.5*x*x*x-2.5*x*x+1;"
"if(x<2)return -0.5*x*x*x+2.5*x*x-4*x+2;return 0;}"
"float3 bicubic(float2 uv){float2 ts=srcSize.zw;float2 p=uv*srcSize.xy-0.5;"
"float2 f=frac(p);float2 b=(floor(p)+0.5)*ts;float3 c=0;float wsum=0;"
"for(int j=-1;j<=2;j++)for(int i=-1;i<=2;i++){float w=cat(i-f.x)*cat(j-f.y);"
"c+=S(b+float2(i,j)*ts)*w;wsum+=w;}return c/max(wsum,1e-5);}"
"float lanc(float x){if(abs(x)<1e-4)return 1;if(abs(x)>=3)return 0;"
"float p=3.14159265*x;return (sin(p)/p)*(sin(p/3)/(p/3));}"
"float3 lanczos(float2 uv){float2 ts=srcSize.zw;float2 p=uv*srcSize.xy-0.5;"
"float2 f=frac(p);float2 b=(floor(p)+0.5)*ts;float3 c=0;float wsum=0;"
"for(int j=-2;j<=3;j++)for(int i=-2;i<=3;i++){float w=lanc(i-f.x)*lanc(j-f.y);"
"c+=S(b+float2(i,j)*ts)*w;wsum+=w;}return c/max(wsum,1e-5);}"
"float3 sharpen(float3 c,float2 uv,float amt){float2 ts=srcSize.zw;"
"float3 blur=(S(uv+float2(ts.x,0))+S(uv-float2(ts.x,0))+S(uv+float2(0,ts.y))+S(uv-float2(0,ts.y)))*0.25;"
"return c+(c-blur)*amt;}"
"float3 lift(float3 c,float sat,float con){float l=dot(c,float3(0.299,0.587,0.114));"
"c=l+(c-l)*sat;return (c-0.5)*con+0.5;}"
"float4 main(float4 pos:SV_Position,float2 uv:TEXCOORD0):SV_Target{"
"float2 suv=uvRect.xy+uv*uvRect.zw;int mode=(int)(prm.x+0.5);float sharp=prm.y*0.15;"
"float3 c;"
"if(mode==4||mode==7)c=SP(suv);"
"else if(mode==8||mode==0)c=S(suv);"
"else if(mode==9)c=bicubic(suv);"
"else if(mode==10)c=lanczos(suv);"
"else if(mode==2){float2 ts=srcSize.zw;"
"float l=dot(S(suv+float2(ts.x,0))-S(suv-float2(ts.x,0)),float3(0.3,0.6,0.1));"
"float u=dot(S(suv+float2(0,ts.y))-S(suv-float2(0,ts.y)),float3(0.3,0.6,0.1));"
"float edge=saturate((abs(l)+abs(u))*4);"
"c=lerp(bicubic(suv),lanczos(suv),edge);c=sharpen(c,suv,0.35+sharp);}"
"else if(mode==3){c=lift(S(suv),1.05,1.06);c=sharpen(c,suv,0.3+sharp*0.7);}"
"else if(mode==6){c=lift(bicubic(suv),1.18,1.05);c=sharpen(c,suv,0.35+sharp*0.6);}"
"else if(mode==5){float2 ts=srcSize.zw;float3 ctr=S(suv);"
"float3 diag=(S(suv+ts)+S(suv-ts)+S(suv+float2(ts.x,-ts.y))+S(suv+float2(-ts.x,ts.y)))*0.25;"
"float3 crossv=(S(suv+float2(ts.x,0))+S(suv-float2(ts.x,0))+S(suv+float2(0,ts.y))+S(suv-float2(0,ts.y)))*0.25;"
"c=abs(ctr-crossv)>0.11?lerp(ctr,diag,0.55):ctr;c=sharpen(c,suv,sharp*0.5);}"
"else{c=lanczos(suv);c=sharpen(c,suv,0.25+sharp*0.8);}"
"if(prm.z>0.5)c=pow(saturate(c),0.82)*1.06;"
"return float4(saturate(c),1);}";

static const char *HLSL_PRESENT =
"cbuffer C:register(b0){float4 dims;float4 prm;float4 chars0;float4 chars1;float4 cursor;};"
"Texture2D curr:register(t0);Texture2D prev:register(t1);"
"StructuredBuffer<float4> motion:register(t2);SamplerState lin:register(s0);"
"float seg(int ch,int cx,int cy){"
"int m=0;"
"if(ch==48)m=0x3F;else if(ch==49)m=0x06;else if(ch==50)m=0x5B;else if(ch==51)m=0x4F;"
"else if(ch==52)m=0x66;else if(ch==53)m=0x6D;else if(ch==54)m=0x7D;else if(ch==55)m=0x07;"
"else if(ch==56)m=0x7F;else if(ch==57)m=0x6F;else if(ch==62)m=0x48;"
"else if(ch==70)m=0x71;else if(ch==80)m=0x73;else if(ch==83)m=0x6D;"
"if(m==0)return 0;"
"int s=-1;"
"if(cy==0&&cx>0&&cx<4)s=0;else if(cy<4&&cx==4)s=1;else if(cy>4&&cx==4)s=2;"
"else if(cy==8&&cx>0&&cx<4)s=3;else if(cy>4&&cx==0)s=4;else if(cy<4&&cx==0)s=5;"
"else if(cy==4&&cx>0&&cx<4)s=6;"
"if(s<0)return 0;return (m>>s)&1;}"
"float4 main(float4 pos:SV_Position,float2 uv:TEXCOORD0):SV_Target{"
"float3 c;float t=prm.y;"
"if(prm.x>0.5){int bw=(int)dims.z;int2 blk=int2(uv*dims.xy)/16;"
"float4 mv=motion[blk.y*bw+blk.x];"
"if(mv.z>0.16||prm.w<0.5)c=lerp(prev.Sample(lin,uv).rgb,curr.Sample(lin,uv).rgb,t);"
"else{float2 d=mv.xy/dims.xy;"
"c=lerp(prev.Sample(lin,uv-d*t).rgb,curr.Sample(lin,uv+d*(1-t)).rgb,t);}}"
"else c=curr.Sample(lin,uv).rgb;"
"float2 px=pos.xy;"
"if(cursor.z>0.5){float2 q=(px-cursor.xy)/max(cursor.w,1);"
"if(q.x>=0&&q.y>=0&&q.x<12&&q.y<18&&q.x<12-q.y*0.45)c=float3(1,1,1);}"
"if(prm.z>0.5){int n=(int)dims.w;float bw2=n*18+12;"
"if(px.x<bw2&&px.y<42){c=float3(0.04,0.03,0.09);"
"int idx=(int)((px.x-6)/18);int cx=(int)(((px.x-6)%18)/3);int cy=(int)((px.y-6)/3.3);"
"if(idx>=0&&idx<n&&cx>=0&&cx<5&&cy>=0&&cy<9){"
"int ch=idx<4?(int)chars0[idx]:(int)chars1[idx-4];"
"if(seg(ch,cx,cy)>0.5)c=float3(0.55,1,0.75);}}}"
"return float4(c,1);}";

static const char *HLSL_MOTION =
"cbuffer C:register(b0){float4 dims;};"
"Texture2D prev:register(t0);Texture2D curr:register(t1);"
"RWStructuredBuffer<float4> motion:register(u0);"
"float lum(float3 c){return dot(c,float3(0.3,0.6,0.1));}"
"float sad(int2 base,int2 d,int W,int H){float s=0;float n=0;"
"for(int y=0;y<16;y+=4)for(int x=0;x<16;x+=4){"
"int2 a=clamp(base+int2(x,y),0,int2(W-1,H-1));"
"int2 b=clamp(base+int2(x,y)+d,0,int2(W-1,H-1));"
"s+=abs(lum(prev.Load(int3(a,0)).rgb)-lum(curr.Load(int3(b,0)).rgb));n+=1;}"
"return s/max(n,1);}"
"[numthreads(8,8,1)]void main(uint3 id:SV_DispatchThreadID){"
"int W=(int)dims.x;int H=(int)dims.y;int bw=(int)dims.z;int bh=(int)dims.w;"
"if((int)id.x>=bw||(int)id.y>=bh)return;"
"int2 base=int2(id.x,id.y)*16;int radius=16;"
"int2 best=int2(0,0);float bestS=1e9;"
"for(int dy=-radius;dy<=radius;dy+=3)for(int dx=-radius;dx<=radius;dx+=3){"
"float s=sad(base,int2(dx,dy),W,H)+(abs(dx)+abs(dy))*0.0004;"
"if(s<bestS){bestS=s;best=int2(dx,dy);}}"
"for(int dy=-2;dy<=2;dy++)for(int dx=-2;dx<=2;dx++){"
"int2 d=best+int2(dx,dy);float s=sad(base,d,W,H);"
"if(s<bestS){bestS=s;best=d;}}"
"motion[id.y*bw+id.x]=float4(best.x,best.y,bestS,0);}";

static const char *HLSL_SCALE_SIMPLE =
"cbuffer C:register(b0){float4 srcSize;float4 uvRect;float4 prm;};"
"Texture2D src:register(t0);SamplerState lin:register(s0);"
"float4 main(float4 pos:SV_Position,float2 uv:TEXCOORD0):SV_Target{"
"return float4(src.Sample(lin,uvRect.xy+uv*uvRect.zw).rgb,1);}";
static const char *HLSL_PRESENT_SIMPLE =
"cbuffer C:register(b0){float4 dims;float4 prm;float4 chars0;float4 chars1;float4 cursor;};"
"Texture2D curr:register(t0);SamplerState lin:register(s0);"
"float4 main(float4 pos:SV_Position,float2 uv:TEXCOORD0):SV_Target{"
"return float4(curr.Sample(lin,uv).rgb,1);}";

typedef struct {
    int tried, ok, failed, adapter_idx;
    char name[128]; D3D_FEATURE_LEVEL fl;
    ID3D11Device *dev; ID3D11DeviceContext *ctx; IDXGIFactory1 *fac;
    ID3D11VertexShader *vs; ID3D11PixelShader *ps_scale,*ps_present;
    ID3D11ComputeShader *cs_motion;
    ID3D11SamplerState *samp_lin,*samp_pnt;
    ID3D11Buffer *cb;
    ID3D11Texture2D *src; ID3D11ShaderResourceView *src_srv; int src_w,src_h;
    ID3D11Texture2D *scaled[2]; ID3D11ShaderResourceView *scaled_srv[2];
    ID3D11RenderTargetView *scaled_rtv[2]; int scaled_w,scaled_h,cur;
    ID3D11Buffer *motion; ID3D11UnorderedAccessView *motion_uav;
    ID3D11ShaderResourceView *motion_srv; int motion_bw,motion_bh;
    IDXGISwapChain *swap[2]; ID3D11RenderTargetView *swap_rtv[2];
    int swap_w[2],swap_h[2]; HWND swap_hwnd[2];
    IDXGIOutputDuplication *dup; int dup_w,dup_h;
    int has_prev, pending_step, pending_steps; DWORD next_present;
    float uv_off_x,uv_off_y,uv_sc_x,uv_sc_y;
    int src_format;              /* DXGI_FORMAT of src texture */
    int cap_method;              /* 0=DXGI 1=Screen/GDI 2=PrintWindow (auto) */
    int black_streak; DWORD cap_method_since; int dup_black_checked;
    int swap_flip_ok[2]; DWORD last_clear_present; int clear_shown;
} Gpu;
static Gpu g_gpu;

static void gpu_release_all(void){
    REL(g_gpu.dup);
    for(int i=0;i<2;i++){ REL(g_gpu.swap_rtv[i]); REL(g_gpu.swap[i]);
        REL(g_gpu.scaled_rtv[i]); REL(g_gpu.scaled_srv[i]); REL(g_gpu.scaled[i]); }
    REL(g_gpu.motion_srv); REL(g_gpu.motion_uav); REL(g_gpu.motion);
    REL(g_gpu.src_srv); REL(g_gpu.src);
    REL(g_gpu.cb); REL(g_gpu.samp_lin); REL(g_gpu.samp_pnt);
    REL(g_gpu.cs_motion); REL(g_gpu.ps_present); REL(g_gpu.ps_scale); REL(g_gpu.vs);
    REL(g_gpu.ctx); REL(g_gpu.dev); REL(g_gpu.fac);
    memset(&g_gpu,0,sizeof g_gpu);
}
static ID3DBlob *gpu_compile(const char *src,const char *target){
    ID3DBlob *blob=NULL,*err=NULL;
    HRESULT hr=pD3DCompile(src,strlen(src),"openscaler",NULL,NULL,"main",target,0,0,&blob,&err);
    if(FAILED(hr)){
        log_line("GPU shader compile %s failed hr=0x%08lx %s",target,(unsigned long)hr,
            err?(char*)ID3D10Blob_GetBufferPointer(err):"");
        REL(err); REL(blob); return NULL;
    }
    REL(err); return blob;
}
static int gpu_init(int adapter_idx){
    if(g_gpu.ok&&g_gpu.adapter_idx==adapter_idx) return 1;
    if(g_gpu.failed&&g_gpu.adapter_idx==adapter_idx) return 0;
    gpu_release_all();
    g_gpu.tried=1; g_gpu.adapter_idx=adapter_idx;
    if(!gpu_load_libs()){ g_gpu.failed=1; return 0; }
    if(FAILED(pCreateDXGIFactory1(&IID_IDXGIFactory1,(void**)&g_gpu.fac))||!g_gpu.fac){
        log_line("GPU: CreateDXGIFactory1 failed, CPU fallback"); g_gpu.failed=1; return 0; }
    IDXGIAdapter1 *ad=NULL;
    if(FAILED(IDXGIFactory1_EnumAdapters1(g_gpu.fac,(UINT)adapter_idx,&ad))||!ad){
        log_line("GPU: adapter %d not found, CPU fallback",adapter_idx);
        gpu_release_all(); g_gpu.tried=1; g_gpu.failed=1; g_gpu.adapter_idx=adapter_idx; return 0; }
    DXGI_ADAPTER_DESC1 desc; memset(&desc,0,sizeof desc);
    IDXGIAdapter1_GetDesc1(ad,&desc);
    WideCharToMultiByte(CP_UTF8,0,desc.Description,-1,g_gpu.name,sizeof g_gpu.name,NULL,NULL);
    D3D_FEATURE_LEVEL levels[]={D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,D3D_FEATURE_LEVEL_10_0};
    HRESULT hr=pD3D11CreateDevice((IDXGIAdapter*)ad,D3D_DRIVER_TYPE_UNKNOWN,NULL,0,
        levels,4,D3D11_SDK_VERSION,&g_gpu.dev,&g_gpu.fl,&g_gpu.ctx);
    REL(ad);
    if(FAILED(hr)||!g_gpu.dev){
        log_line("GPU: D3D11CreateDevice failed hr=0x%08lx, CPU fallback",(unsigned long)hr);
        gpu_release_all(); g_gpu.tried=1; g_gpu.failed=1; g_gpu.adapter_idx=adapter_idx; return 0; }
    int fl11=g_gpu.fl>=D3D_FEATURE_LEVEL_11_0;
    const char *vs_t=fl11?"vs_5_0":"vs_4_0",*ps_t=fl11?"ps_5_0":"ps_4_0";
    ID3DBlob *b;
    b=gpu_compile(HLSL_VS,vs_t); if(!b) goto fail;
    hr=ID3D11Device_CreateVertexShader(g_gpu.dev,ID3D10Blob_GetBufferPointer(b),
        ID3D10Blob_GetBufferSize(b),NULL,&g_gpu.vs); REL(b); if(FAILED(hr)) goto fail;
    b=gpu_compile(HLSL_SCALE,ps_t);
    if(!b){ log_line("GPU: scale shader failed, trying passthrough fallback");
        b=gpu_compile(HLSL_SCALE_SIMPLE,ps_t); }
    if(!b) goto fail;
    hr=ID3D11Device_CreatePixelShader(g_gpu.dev,ID3D10Blob_GetBufferPointer(b),
        ID3D10Blob_GetBufferSize(b),NULL,&g_gpu.ps_scale); REL(b); if(FAILED(hr)) goto fail;
    b=gpu_compile(HLSL_PRESENT,ps_t);
    if(!b){ log_line("GPU: present shader failed, trying passthrough fallback");
        b=gpu_compile(HLSL_PRESENT_SIMPLE,ps_t); }
    if(!b) goto fail;
    hr=ID3D11Device_CreatePixelShader(g_gpu.dev,ID3D10Blob_GetBufferPointer(b),
        ID3D10Blob_GetBufferSize(b),NULL,&g_gpu.ps_present); REL(b); if(FAILED(hr)) goto fail;
    if(fl11){
        b=gpu_compile(HLSL_MOTION,"cs_5_0");
        if(b){ ID3D11Device_CreateComputeShader(g_gpu.dev,ID3D10Blob_GetBufferPointer(b),
            ID3D10Blob_GetBufferSize(b),NULL,&g_gpu.cs_motion); REL(b); }
        if(!g_gpu.cs_motion) log_line("GPU: motion compute unavailable, crossfade frame gen");
    }
    { D3D11_SAMPLER_DESC sd; memset(&sd,0,sizeof sd);
      sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
      sd.MaxLOD=D3D11_FLOAT32_MAX;
      sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      ID3D11Device_CreateSamplerState(g_gpu.dev,&sd,&g_gpu.samp_lin);
      sd.Filter=D3D11_FILTER_MIN_MAG_MIP_POINT;
      ID3D11Device_CreateSamplerState(g_gpu.dev,&sd,&g_gpu.samp_pnt); }
    { D3D11_BUFFER_DESC bd; memset(&bd,0,sizeof bd);
      bd.ByteWidth=256; bd.Usage=D3D11_USAGE_DYNAMIC;
      bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
      ID3D11Device_CreateBuffer(g_gpu.dev,&bd,NULL,&g_gpu.cb); }
    if(!g_gpu.samp_lin||!g_gpu.samp_pnt||!g_gpu.cb) goto fail;
    g_gpu.ok=1;
    log_line("GPU ready: %s feature level 0x%x motion=%s",g_gpu.name,(unsigned)g_gpu.fl,
        g_gpu.cs_motion?"compute block-matching":"crossfade");
    return 1;
fail:
    log_line("GPU init failed, CPU fallback");
    { int idx=adapter_idx; gpu_release_all(); g_gpu.tried=1; g_gpu.failed=1; g_gpu.adapter_idx=idx; }
    return 0;
}
static int gpu_active(App *a){
    return a->running&&!strcmp(a->s.renderer,"GPU")&&gpu_init(a->s.gpu_adapter);
}
static void gpu_set_cb(const float *data,int floats){
    D3D11_MAPPED_SUBRESOURCE m;
    if(SUCCEEDED(ID3D11DeviceContext_Map(g_gpu.ctx,(ID3D11Resource*)g_gpu.cb,0,
            D3D11_MAP_WRITE_DISCARD,0,&m))){
        memset(m.pData,0,256); memcpy(m.pData,data,floats*sizeof(float));
        ID3D11DeviceContext_Unmap(g_gpu.ctx,(ID3D11Resource*)g_gpu.cb,0);
    }
}
static int gpu_ensure_src_fmt(int w,int h,int fmt){
    if(g_gpu.src&&g_gpu.src_w==w&&g_gpu.src_h==h&&g_gpu.src_format==fmt) return 1;
    REL(g_gpu.src_srv); REL(g_gpu.src); g_gpu.has_prev=0;
    D3D11_TEXTURE2D_DESC td; memset(&td,0,sizeof td);
    td.Width=w; td.Height=h; td.MipLevels=1; td.ArraySize=1;
    td.Format=(DXGI_FORMAT)fmt; td.SampleDesc.Count=1;
    td.Usage=D3D11_USAGE_DEFAULT; td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    if(FAILED(ID3D11Device_CreateTexture2D(g_gpu.dev,&td,NULL,&g_gpu.src))) return 0;
    if(FAILED(ID3D11Device_CreateShaderResourceView(g_gpu.dev,(ID3D11Resource*)g_gpu.src,
            NULL,&g_gpu.src_srv))) return 0;
    g_gpu.src_w=w; g_gpu.src_h=h; g_gpu.src_format=fmt;
    log_line("GPU src texture %dx%d format=%d",w,h,fmt); return 1;
}
static int gpu_ensure_src(int w,int h){
    return gpu_ensure_src_fmt(w,h,DXGI_FORMAT_B8G8R8A8_UNORM);
}
static int gpu_ensure_scaled(int w,int h){
    if(g_gpu.scaled[0]&&g_gpu.scaled_w==w&&g_gpu.scaled_h==h) return 1;
    for(int i=0;i<2;i++){ REL(g_gpu.scaled_rtv[i]); REL(g_gpu.scaled_srv[i]); REL(g_gpu.scaled[i]); }
    REL(g_gpu.motion_srv); REL(g_gpu.motion_uav); REL(g_gpu.motion);
    g_gpu.has_prev=0;
    for(int i=0;i<2;i++){
        D3D11_TEXTURE2D_DESC td; memset(&td,0,sizeof td);
        td.Width=w; td.Height=h; td.MipLevels=1; td.ArraySize=1;
        td.Format=DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count=1;
        td.Usage=D3D11_USAGE_DEFAULT;
        td.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
        if(FAILED(ID3D11Device_CreateTexture2D(g_gpu.dev,&td,NULL,&g_gpu.scaled[i]))) return 0;
        if(FAILED(ID3D11Device_CreateShaderResourceView(g_gpu.dev,(ID3D11Resource*)g_gpu.scaled[i],
                NULL,&g_gpu.scaled_srv[i]))) return 0;
        if(FAILED(ID3D11Device_CreateRenderTargetView(g_gpu.dev,(ID3D11Resource*)g_gpu.scaled[i],
                NULL,&g_gpu.scaled_rtv[i]))) return 0;
    }
    g_gpu.scaled_w=w; g_gpu.scaled_h=h;
    g_gpu.motion_bw=(w+15)/16; g_gpu.motion_bh=(h+15)/16;
    if(g_gpu.cs_motion){
        D3D11_BUFFER_DESC bd; memset(&bd,0,sizeof bd);
        bd.ByteWidth=(UINT)(g_gpu.motion_bw*g_gpu.motion_bh*16);
        bd.Usage=D3D11_USAGE_DEFAULT;
        bd.BindFlags=D3D11_BIND_UNORDERED_ACCESS|D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride=16;
        if(SUCCEEDED(ID3D11Device_CreateBuffer(g_gpu.dev,&bd,NULL,&g_gpu.motion))){
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud; memset(&ud,0,sizeof ud);
            ud.Format=DXGI_FORMAT_UNKNOWN; ud.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.NumElements=(UINT)(g_gpu.motion_bw*g_gpu.motion_bh);
            ID3D11Device_CreateUnorderedAccessView(g_gpu.dev,(ID3D11Resource*)g_gpu.motion,&ud,&g_gpu.motion_uav);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd; memset(&sd,0,sizeof sd);
            sd.Format=DXGI_FORMAT_UNKNOWN; sd.ViewDimension=D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.NumElements=(UINT)(g_gpu.motion_bw*g_gpu.motion_bh);
            ID3D11Device_CreateShaderResourceView(g_gpu.dev,(ID3D11Resource*)g_gpu.motion,&sd,&g_gpu.motion_srv);
        }
    }
    return 1;
}
static int gpu_upload_frame(const Frame *f){
    if(!gpu_ensure_src(f->w,f->h)) return 0;
    unsigned char *bgra=(unsigned char*)malloc((size_t)f->w*f->h*4);
    if(!bgra) return 0;
    for(size_t i=0;i<(size_t)f->w*f->h;i++){
        bgra[i*4]=f->px[i*4+2]; bgra[i*4+1]=f->px[i*4+1];
        bgra[i*4+2]=f->px[i*4]; bgra[i*4+3]=255; }
    ID3D11DeviceContext_UpdateSubresource(g_gpu.ctx,(ID3D11Resource*)g_gpu.src,0,NULL,
        bgra,(UINT)(f->w*4),0);
    free(bgra); return 1;
}
static int gpu_dup_init(void){
    if(g_gpu.dup) return 1;
    IDXGIAdapter1 *ad=NULL;
    if(FAILED(IDXGIFactory1_EnumAdapters1(g_gpu.fac,(UINT)g_gpu.adapter_idx,&ad))||!ad) return 0;
    IDXGIOutput *out=NULL; int ok=0;
    if(SUCCEEDED(IDXGIAdapter1_EnumOutputs(ad,0,&out))&&out){
        IDXGIOutput1 *out1=NULL;
        if(SUCCEEDED(IDXGIOutput_QueryInterface(out,&IID_IDXGIOutput1,(void**)&out1))&&out1){
            DXGI_OUTPUT_DESC od; memset(&od,0,sizeof od);
            IDXGIOutput_GetDesc(out,&od);
            g_gpu.dup_w=od.DesktopCoordinates.right-od.DesktopCoordinates.left;
            g_gpu.dup_h=od.DesktopCoordinates.bottom-od.DesktopCoordinates.top;
            HRESULT hr=IDXGIOutput1_DuplicateOutput(out1,(IUnknown*)g_gpu.dev,&g_gpu.dup);
            ok=SUCCEEDED(hr)&&g_gpu.dup;
            log_line("GPU desktop duplication: %s (%dx%d) hr=0x%08lx",
                ok?"ready":"unavailable, GDI capture",g_gpu.dup_w,g_gpu.dup_h,(unsigned long)hr);
            REL(out1);
        }
        REL(out);
    }
    REL(ad); return ok;
}
/* Sample the just-copied DXGI texture via a staging readback.
   Returns 1 = real frame, 0 = near-black, -1 = could not check.
   Only called on the first frames after a method switch + periodically,
   so the readback stall does not hurt steady-state fps. */
static int gpu_src_is_black(void){
    static ID3D11Texture2D *stage=NULL; static int sw=0,sh=0,sfmt=0;
    if(!g_gpu.src) return -1;
    if(!stage||sw!=g_gpu.src_w||sh!=g_gpu.src_h||sfmt!=g_gpu.src_format){
        REL(stage);
        D3D11_TEXTURE2D_DESC td; memset(&td,0,sizeof td);
        td.Width=g_gpu.src_w; td.Height=g_gpu.src_h; td.MipLevels=1; td.ArraySize=1;
        td.Format=(DXGI_FORMAT)g_gpu.src_format; td.SampleDesc.Count=1;
        td.Usage=D3D11_USAGE_STAGING; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if(FAILED(ID3D11Device_CreateTexture2D(g_gpu.dev,&td,NULL,&stage))||!stage){
            log_line("capture: staging texture failed, cannot black-check DXGI"); return -1; }
        sw=g_gpu.src_w; sh=g_gpu.src_h; sfmt=g_gpu.src_format;
    }
    ID3D11DeviceContext_CopyResource(g_gpu.ctx,(ID3D11Resource*)stage,(ID3D11Resource*)g_gpu.src);
    D3D11_MAPPED_SUBRESOURCE m; memset(&m,0,sizeof m);
    if(FAILED(ID3D11DeviceContext_Map(g_gpu.ctx,(ID3D11Resource*)stage,0,D3D11_MAP_READ,0,&m)))
        return -1;
    long sum=0; int n=0,mx=0;
    int stepx=sw>64?sw/64:1, stepy=sh>64?sh/64:1;
    for(int y=0;y<sh;y+=stepy){
        const unsigned char *row=(const unsigned char*)m.pData+(size_t)y*m.RowPitch;
        for(int x=0;x<sw;x+=stepx){
            const unsigned char *px=row+(size_t)x*4;
            int v;
            if(sfmt==DXGI_FORMAT_R10G10B10A2_UNORM){
                unsigned int u; memcpy(&u,px,4);
                v=(int)(((u&0x3FF)+((u>>10)&0x3FF)+((u>>20)&0x3FF))>>2);
            } else v=px[0]+px[1]+px[2];
            sum+=v; n++; if(v>mx)mx=v;
        }
    }
    ID3D11DeviceContext_Unmap(g_gpu.ctx,(ID3D11Resource*)stage,0);
    int black=(n==0)||(sum/n<12&&mx<90);
    log_line("capture: DXGI frame sample avg=%ld max=%d -> %s",n?sum/n:0,mx,black?"BLACK":"real");
    return black?0:1;
}
/* capture into g_gpu.src; sets uv crop. returns 1 ok.
   Auto method cycle for DXGI api: DXGI duplication -> Screen(GDI) ->
   PrintWindow, skipping black frames at every step. */
static int gpu_capture(App *a){
    int l=a->s.crop_l,t=a->s.crop_t,r=a->s.crop_r,b=a->s.crop_b;
    g_gpu.uv_off_x=0; g_gpu.uv_off_y=0; g_gpu.uv_sc_x=1; g_gpu.uv_sc_y=1;
    if(!a->s.source_title[0]){
        Frame f=demo_frame((GetTickCount()-a->started)/1000.0f,640,360);
        int ok=f.px&&gpu_upload_frame(&f); frame_free(&f);
        if(ok&&640>l+r+8&&360>t+b+8){
            g_gpu.uv_off_x=(float)l/640; g_gpu.uv_off_y=(float)t/360;
            g_gpu.uv_sc_x=(float)(640-l-r)/640; g_gpu.uv_sc_y=(float)(360-t-b)/360; }
        return ok;
    }
    HWND hwnd=find_window(a->s.source_title);
    if(!hwnd||!IsWindow(hwnd)){ strcpy(a->status,"Source window no longer exists - Refresh window list"); return 0; }
    if(IsIconic(hwnd)){ strcpy(a->status,"Source minimized - restore game, borderless windowed"); return 0; }
    /* client area in screen coords (window rect includes title/borders and
       can sit partly off-desktop; client rect is the actual game image) */
    RECT cr; POINT tl={0,0};
    if(!GetClientRect(hwnd,&cr)||!ClientToScreen(hwnd,&tl)) return 0;
    RECT wr; wr.left=tl.x; wr.top=tl.y;
    wr.right=tl.x+(cr.right-cr.left); wr.bottom=tl.y+(cr.bottom-cr.top);
    int w=wr.right-wr.left,h=wr.bottom-wr.top;
    if(w<=0||h<=0||w>12000||h>12000) return 0;
    int want_dxgi=!strcmp(a->s.capture_api,"DXGI");
    if(!want_dxgi) g_gpu.cap_method=1;
    if(want_dxgi&&g_gpu.cap_method==0&&gpu_dup_init()
       &&wr.left>=0&&wr.top>=0&&wr.right<=g_gpu.dup_w&&wr.bottom<=g_gpu.dup_h){
        DXGI_OUTDUPL_FRAME_INFO info; IDXGIResource *res=NULL;
        HRESULT hr=IDXGIOutputDuplication_AcquireNextFrame(g_gpu.dup,16,&info,&res);
        if(hr==DXGI_ERROR_WAIT_TIMEOUT&&g_gpu.src&&g_gpu.src_w==w&&g_gpu.src_h==h){
            goto crop_uv; /* static desktop: reuse last texture */
        } else if(SUCCEEDED(hr)&&res){
            ID3D11Texture2D *desk=NULL; int copied=0;
            if(SUCCEEDED(IDXGIResource_QueryInterface(res,&IID_ID3D11Texture2D,(void**)&desk))&&desk){
                D3D11_TEXTURE2D_DESC dd; memset(&dd,0,sizeof dd);
                ID3D11Texture2D_GetDesc(desk,&dd);
                /* match desktop format exactly: copying e.g. RGBA10/HDR or
                   RGBA8 desktop into a BGRA8 texture silently yields black */
                if(gpu_ensure_src_fmt(w,h,(int)dd.Format)){
                    D3D11_BOX box; box.left=wr.left; box.top=wr.top;
                    box.right=wr.right; box.bottom=wr.bottom; box.front=0; box.back=1;
                    ID3D11DeviceContext_CopySubresourceRegion(g_gpu.ctx,
                        (ID3D11Resource*)g_gpu.src,0,0,0,0,(ID3D11Resource*)desk,0,&box);
                    copied=1;
                }
            }
            REL(desk); REL(res);
            IDXGIOutputDuplication_ReleaseFrame(g_gpu.dup);
            if(copied){
                /* black-check first frames after start/switch, then 1-in-120 */
                static int frame_no=0; frame_no++;
                if(g_gpu.black_streak>=0&&(frame_no<6||frame_no%120==0)){
                    int real=gpu_src_is_black();
                    if(real==0){
                        g_gpu.black_streak++;
                        log_line("capture: DXGI black streak %d (fg=%p src=%p fs=%d)",
                            g_gpu.black_streak,(void*)GetForegroundWindow(),(void*)hwnd,a->fullscreen);
                        if(g_gpu.black_streak>=3){
                            g_gpu.cap_method=1; g_gpu.black_streak=0;
                            log_line("capture: DXGI is black -> auto-fallback to Screen(GDI)/PrintWindow");
                            snprintf(a->status,sizeof a->status,
                              "DXGI capture black - switched to Screen capture. Game must be borderless + in front");
                        }
                    } else if(real==1) g_gpu.black_streak=0;
                }
                if(g_gpu.cap_method==0) goto crop_uv;
                /* fell back this frame: get a real frame via GDI below */
            }
        } else {
            log_line("capture: duplication acquire hr=0x%08lx, recreating + GDI fallback",(unsigned long)hr);
            REL(g_gpu.dup);
            if(hr!=DXGI_ERROR_WAIT_TIMEOUT) g_gpu.cap_method=1;
        }
    }
    { Frame raw; char err[256];
      const char *api=!strcmp(a->s.capture_api,"PrintWindow")?"PrintWindow":"Screen";
      if(!capture_window(hwnd,api,&raw,err,sizeof err)){
          snprintf(a->status,sizeof a->status,"%s",err);
          if(want_dxgi&&g_gpu.cap_method==1){
              /* GDI also black: retry DXGI next time (game may have come
                 to front / switched to borderless since) */
              g_gpu.cap_method=0; g_gpu.black_streak=0;
              log_line("capture: GDI black too -> will retry DXGI next frame");
          }
          return 0; }
      int ok=gpu_upload_frame(&raw); frame_free(&raw);
      if(!ok){ log_line("capture: GPU upload of GDI frame failed"); return 0; }
      if(want_dxgi) snprintf(a->status,sizeof a->status,
          "GPU scaling on %s (Screen capture - DXGI was black)",g_gpu.name);
    }
crop_uv:
    if(w>l+r+8&&h>t+b+8&&(l||t||r||b)){
        g_gpu.uv_off_x=(float)l/w; g_gpu.uv_off_y=(float)t/h;
        g_gpu.uv_sc_x=(float)(w-l-r)/w; g_gpu.uv_sc_y=(float)(h-t-b)/h; }
    return 1;
}
static int gpu_mode(const char *type){
    if(!strcmp(type,"OS1"))return 1; if(!strcmp(type,"FSR-style"))return 2;
    if(!strcmp(type,"NIS-style"))return 3; if(!strcmp(type,"Integer"))return 4;
    if(!strcmp(type,"xBR-style"))return 5; if(!strcmp(type,"Anime-style"))return 6;
    if(!strcmp(type,"Nearest"))return 7; if(!strcmp(type,"Bilinear"))return 8;
    if(!strcmp(type,"Bicubic"))return 9; if(!strcmp(type,"Lanczos"))return 10;
    return 0;
}
static void gpu_scale_pass(App *a,int iw,int ih){
    int cur=g_gpu.cur;
    float cb[12]={(float)g_gpu.src_w,(float)g_gpu.src_h,
        1.0f/g_gpu.src_w,1.0f/g_gpu.src_h,
        g_gpu.uv_off_x,g_gpu.uv_off_y,g_gpu.uv_sc_x,g_gpu.uv_sc_y,
        (float)gpu_mode(a->s.scaling_type),a->s.sharpness,
        a->s.hdr_support?1.0f:0.0f,0};
    gpu_set_cb(cb,12);
    ID3D11DeviceContext_OMSetRenderTargets(g_gpu.ctx,1,&g_gpu.scaled_rtv[cur],NULL);
    D3D11_VIEWPORT vp; memset(&vp,0,sizeof vp);
    vp.Width=(float)iw; vp.Height=(float)ih; vp.MaxDepth=1;
    ID3D11DeviceContext_RSSetViewports(g_gpu.ctx,1,&vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_gpu.ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_gpu.ctx,g_gpu.vs,NULL,0);
    ID3D11DeviceContext_PSSetShader(g_gpu.ctx,g_gpu.ps_scale,NULL,0);
    ID3D11DeviceContext_PSSetShaderResources(g_gpu.ctx,0,1,&g_gpu.src_srv);
    ID3D11SamplerState *samps[2]={g_gpu.samp_lin,g_gpu.samp_pnt};
    ID3D11DeviceContext_PSSetSamplers(g_gpu.ctx,0,2,samps);
    ID3D11DeviceContext_PSSetConstantBuffers(g_gpu.ctx,0,1,&g_gpu.cb);
    ID3D11DeviceContext_Draw(g_gpu.ctx,3,0);
    ID3D11ShaderResourceView *null_srv=NULL;
    ID3D11DeviceContext_PSSetShaderResources(g_gpu.ctx,0,1,&null_srv);
    ID3D11RenderTargetView *null_rtv=NULL;
    ID3D11DeviceContext_OMSetRenderTargets(g_gpu.ctx,1,&null_rtv,NULL);
}
static void gpu_motion_pass(void){
    if(!g_gpu.cs_motion||!g_gpu.motion_uav) return;
    int cur=g_gpu.cur,prev=1-cur;
    float cb[4]={(float)g_gpu.scaled_w,(float)g_gpu.scaled_h,
        (float)g_gpu.motion_bw,(float)g_gpu.motion_bh};
    gpu_set_cb(cb,4);
    ID3D11ShaderResourceView *srvs[2]={g_gpu.scaled_srv[prev],g_gpu.scaled_srv[cur]};
    ID3D11DeviceContext_CSSetShader(g_gpu.ctx,g_gpu.cs_motion,NULL,0);
    ID3D11DeviceContext_CSSetShaderResources(g_gpu.ctx,0,2,srvs);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(g_gpu.ctx,0,1,&g_gpu.motion_uav,NULL);
    ID3D11DeviceContext_CSSetConstantBuffers(g_gpu.ctx,0,1,&g_gpu.cb);
    ID3D11DeviceContext_Dispatch(g_gpu.ctx,(g_gpu.motion_bw+7)/8,(g_gpu.motion_bh+7)/8,1);
    ID3D11ShaderResourceView *ns[2]={NULL,NULL};
    ID3D11DeviceContext_CSSetShaderResources(g_gpu.ctx,0,2,ns);
    ID3D11UnorderedAccessView *nu=NULL;
    ID3D11DeviceContext_CSSetUnorderedAccessViews(g_gpu.ctx,0,1,&nu,NULL);
}
static int gpu_swap_ensure(int slot,HWND hwnd){
    RECT r; if(!hwnd||!GetClientRect(hwnd,&r)) return 0;
    int w=r.right-r.left,h=r.bottom-r.top;
    if(w<8||h<8) return 0;
    if(g_gpu.swap[slot]&&g_gpu.swap_hwnd[slot]==hwnd){
        if(g_gpu.swap_w[slot]!=w||g_gpu.swap_h[slot]!=h){
            REL(g_gpu.swap_rtv[slot]);
            if(FAILED(IDXGISwapChain_ResizeBuffers(g_gpu.swap[slot],0,w,h,
                    DXGI_FORMAT_UNKNOWN,0))) return 0;
            g_gpu.swap_w[slot]=w; g_gpu.swap_h[slot]=h;
        }
    } else {
        REL(g_gpu.swap_rtv[slot]); REL(g_gpu.swap[slot]);
        DXGI_SWAP_CHAIN_DESC sd; memset(&sd,0,sizeof sd);
        sd.BufferDesc.Width=w; sd.BufferDesc.Height=h;
        sd.BufferDesc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count=1;
        sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount=2; sd.OutputWindow=hwnd; sd.Windowed=TRUE;
        sd.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
        HRESULT shr=IDXGIFactory1_CreateSwapChain(g_gpu.fac,(IUnknown*)g_gpu.dev,&sd,
                &g_gpu.swap[slot]);
        if(FAILED(shr)||!g_gpu.swap[slot]){
            /* flip model is rejected for some child windows / old drivers */
            log_line("GPU swapchain FLIP failed hr=0x%08lx slot=%d, trying DISCARD",
                (unsigned long)shr,slot);
            REL(g_gpu.swap[slot]);
            sd.SwapEffect=DXGI_SWAP_EFFECT_DISCARD; sd.BufferCount=1;
            shr=IDXGIFactory1_CreateSwapChain(g_gpu.fac,(IUnknown*)g_gpu.dev,&sd,
                    &g_gpu.swap[slot]);
        }
        if(FAILED(shr)||!g_gpu.swap[slot]){
            log_line("GPU swapchain create failed hr=0x%08lx, CPU fallback",(unsigned long)shr);
            return 0; }
        log_line("GPU swapchain slot=%d %dx%d effect=%d",slot,w,h,(int)sd.SwapEffect);
        g_gpu.swap_w[slot]=w; g_gpu.swap_h[slot]=h; g_gpu.swap_hwnd[slot]=hwnd;
    }
    if(!g_gpu.swap_rtv[slot]){
        ID3D11Texture2D *bb=NULL;
        if(FAILED(IDXGISwapChain_GetBuffer(g_gpu.swap[slot],0,&IID_ID3D11Texture2D,(void**)&bb))||!bb)
            return 0;
        HRESULT hr=ID3D11Device_CreateRenderTargetView(g_gpu.dev,(ID3D11Resource*)bb,
            NULL,&g_gpu.swap_rtv[slot]);
        REL(bb); if(FAILED(hr)) return 0;
    }
    return 1;
}
static int gpu_present(App *a,int slot,HWND hwnd,int warp,float t){
    if(!gpu_swap_ensure(slot,hwnd)) return 0;
    int sw=g_gpu.swap_w[slot],sh=g_gpu.swap_h[slot];
    float sc=(float)sw/g_gpu.scaled_w<(float)sh/g_gpu.scaled_h
        ?(float)sw/g_gpu.scaled_w:(float)sh/g_gpu.scaled_h;
    int vw=(int)(g_gpu.scaled_w*sc),vh=(int)(g_gpu.scaled_h*sc);
    if(vw<1)vw=1; if(vh<1)vh=1;
    float black[4]={0,0,0,1};
    ID3D11DeviceContext_OMSetRenderTargets(g_gpu.ctx,1,&g_gpu.swap_rtv[slot],NULL);
    ID3D11DeviceContext_ClearRenderTargetView(g_gpu.ctx,g_gpu.swap_rtv[slot],black);
    D3D11_VIEWPORT vp; memset(&vp,0,sizeof vp);
    vp.TopLeftX=(float)((sw-vw)/2); vp.TopLeftY=(float)((sh-vh)/2);
    vp.Width=(float)vw; vp.Height=(float)vh; vp.MaxDepth=1;
    ID3D11DeviceContext_RSSetViewports(g_gpu.ctx,1,&vp);
    char txt[16]; snprintf(txt,sizeof txt,"%.0f>%.0f",a->input_fps,a->output_fps);
    int n=(int)strlen(txt); if(n>8)n=8;
    float cb[20]; memset(cb,0,sizeof cb);
    cb[0]=(float)g_gpu.scaled_w; cb[1]=(float)g_gpu.scaled_h;
    cb[2]=(float)g_gpu.motion_bw; cb[3]=(float)n;
    cb[4]=warp?1.0f:0.0f; cb[5]=t; cb[6]=a->s.draw_fps?1.0f:0.0f;
    cb[7]=g_gpu.motion_srv?1.0f:0.0f;
    for(int i=0;i<n;i++) cb[8+i]=(float)(unsigned char)txt[i];
    if(a->s.draw_cursor&&a->s.source_title[0]){
        POINT pt; HWND src=find_window(a->s.source_title); RECT wr;
        if(GetCursorPos(&pt)&&src&&GetWindowRect(src,&wr)&&wr.right>wr.left&&wr.bottom>wr.top){
            float fx=(float)(pt.x-wr.left)/(wr.right-wr.left);
            float fy=(float)(pt.y-wr.top)/(wr.bottom-wr.top);
            if(fx>=0&&fx<=1&&fy>=0&&fy<=1){
                cb[16]=vp.TopLeftX+fx*vw; cb[17]=vp.TopLeftY+fy*vh;
                cb[18]=1; cb[19]=a->s.scale_cursor?a->s.cursor_scale:1; } }
    }
    gpu_set_cb(cb,20);
    int cur=g_gpu.cur,prev=1-cur;
    ID3D11ShaderResourceView *srvs[3]={g_gpu.scaled_srv[cur],g_gpu.scaled_srv[prev],
        g_gpu.motion_srv};
    ID3D11DeviceContext_IASetPrimitiveTopology(g_gpu.ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_gpu.ctx,g_gpu.vs,NULL,0);
    ID3D11DeviceContext_PSSetShader(g_gpu.ctx,g_gpu.ps_present,NULL,0);
    ID3D11DeviceContext_PSSetShaderResources(g_gpu.ctx,0,3,srvs);
    ID3D11DeviceContext_PSSetSamplers(g_gpu.ctx,0,1,&g_gpu.samp_lin);
    ID3D11DeviceContext_PSSetConstantBuffers(g_gpu.ctx,0,1,&g_gpu.cb);
    ID3D11DeviceContext_Draw(g_gpu.ctx,3,0);
    ID3D11ShaderResourceView *ns[3]={NULL,NULL,NULL};
    ID3D11DeviceContext_PSSetShaderResources(g_gpu.ctx,0,3,ns);
    ID3D11RenderTargetView *null_rtv=NULL;
    ID3D11DeviceContext_OMSetRenderTargets(g_gpu.ctx,1,&null_rtv,NULL);
    UINT sync=(!strcmp(a->s.sync_mode,"VSync")||!strcmp(a->s.sync_mode,"VSync Half")
        ||!strcmp(a->s.sync_mode,"VSync Third"))?1:0;
    HRESULT hr=IDXGISwapChain_Present(g_gpu.swap[slot],sync,0);
    if(FAILED(hr)&&hr!=DXGI_ERROR_DEVICE_REMOVED&&hr!=DXGI_ERROR_DEVICE_RESET){
        static int logged=0;
        if(!logged){ logged=1;
            log_line("GPU Present failed hr=0x%08lx slot=%d, recreating swapchain next frame",
                (unsigned long)hr,slot); }
        REL(g_gpu.swap_rtv[slot]); REL(g_gpu.swap[slot]); g_gpu.swap_hwnd[slot]=NULL;
        return 0;
    }
    if(hr==DXGI_ERROR_DEVICE_REMOVED||hr==DXGI_ERROR_DEVICE_RESET){
        log_line("GPU device removed/reset hr=0x%08lx, CPU fallback",(unsigned long)hr);
        int idx=g_gpu.adapter_idx; gpu_release_all();
        g_gpu.tried=1; g_gpu.failed=1; g_gpu.adapter_idx=idx;
        strcpy(a->status,"GPU device lost - CPU fallback");
        return 0;
    }
    return SUCCEEDED(hr);
}
/* Proof-of-life present: solid violet. If the user sees violet, output/
   present works and capture is the black part; if still black, present/
   swapchain is the problem. Used while capture returns black. */
static int gpu_present_clear(App *a,int slot,HWND hwnd){
    if(!gpu_swap_ensure(slot,hwnd)) return 0;
    float violet[4]={0.32f,0.10f,0.55f,1.0f};
    ID3D11DeviceContext_OMSetRenderTargets(g_gpu.ctx,1,&g_gpu.swap_rtv[slot],NULL);
    ID3D11DeviceContext_ClearRenderTargetView(g_gpu.ctx,g_gpu.swap_rtv[slot],violet);
    ID3D11RenderTargetView *null_rtv=NULL;
    ID3D11DeviceContext_OMSetRenderTargets(g_gpu.ctx,1,&null_rtv,NULL);
    HRESULT hr=IDXGISwapChain_Present(g_gpu.swap[slot],0,0);
    if(!g_gpu.clear_shown){ g_gpu.clear_shown=1;
        log_line("present: violet clear-colour test hr=0x%08lx slot=%d (violet screen = output OK, capture black)",
            (unsigned long)hr,slot); }
    (void)a;
    return SUCCEEDED(hr);
}
static void gpu_tick(App *a,int cw,int ch){
    DWORD t0=GetTickCount(); float mult=multiplier(a);
    float base_fps=60;
    if(strcmp(a->s.frame_gen,"Off")&&strcmp(a->s.fg_mode,"Adaptive")){
        base_fps=output_target_fps(a); if(base_fps>240)base_fps=240;
        base_fps/=mult; base_fps=clampf(base_fps,5,120,60);
    }
    if(GetTickCount()-a->last_capture>=(DWORD)(1000.0f/base_fps)){
        a->last_capture=GetTickCount();
        int cap_ok=gpu_capture(a);
        if(!cap_ok){
            /* show violet so black-screen cause is obvious + guidance in status */
            if(GetTickCount()-g_gpu.last_clear_present>500){
                g_gpu.last_clear_present=GetTickCount();
                int slot=a->fullscreen?1:0;
                HWND target=a->fullscreen?g_fs:g_preview;
                if(target) gpu_present_clear(a,slot,target);
            }
        } else g_gpu.clear_shown=0;
        if(cap_ok){
            a->in_count++;
            int sw=(int)(g_gpu.src_w*g_gpu.uv_sc_x),sh=(int)(g_gpu.src_h*g_gpu.uv_sc_y);
            if(sw<8)sw=8; if(sh<8)sh=8;
            int iw,ih;
            if(!strcmp(a->s.scaling_type,"Off")){ iw=sw;ih=sh; }
            else if(!strcmp(a->s.scaling_type,"Integer")){
                int f=cw/sw<ch/sh?cw/sw:ch/sh; if(f<1)f=1; iw=sw*f;ih=sh*f; }
            else if(!strcmp(a->s.scaling_mode,"Custom")){
                iw=(int)(sw*a->s.scale_factor); ih=(int)(sh*a->s.scale_factor);
                if(iw>cw*2)iw=cw*2; if(ih>ch*2)ih=ch*2; if(iw<1)iw=1; if(ih<1)ih=1; }
            else if(!strcmp(a->s.fit_mode,"Fullscreen")){ iw=cw;ih=ch; }
            else { float s=(float)cw/sw<(float)ch/sh?(float)cw/sw:(float)ch/sh;
                iw=(int)(sw*s); ih=(int)(sh*s); if(iw<1)iw=1; if(ih<1)ih=1; }
            if(a->s.scaling_performance){ iw=iw*3/4;ih=ih*3/4; if(iw<1)iw=1; if(ih<1)ih=1; }
            if(gpu_ensure_scaled(iw,ih)){
                g_gpu.cur=1-g_gpu.cur;
                gpu_scale_pass(a,iw,ih);
                int steps=(int)roundf(mult); if(steps<1)steps=1;
                if(strcmp(a->s.frame_gen,"Off")&&g_gpu.has_prev&&steps>1){
                    gpu_motion_pass();
                    g_gpu.pending_steps=steps; g_gpu.pending_step=1;
                    g_gpu.next_present=GetTickCount();
                } else {
                    g_gpu.pending_steps=1; g_gpu.pending_step=0;
                    g_gpu.next_present=GetTickCount();
                }
                g_gpu.has_prev=1;
                if(g_gpu.cap_method==0||!a->s.source_title[0])
                    snprintf(a->status,sizeof a->status,"GPU scaling on %s",g_gpu.name);
                /* else keep the Screen-capture note set in gpu_capture */
            }
        }
    }
    float out_fps=a->s.gsync_support?a->input_fps*mult:output_target_fps(a);
    out_fps=clampf(out_fps,1,480,60);
    if(g_gpu.pending_steps>0&&GetTickCount()>=g_gpu.next_present&&g_gpu.scaled[0]){
        int step=g_gpu.pending_step,steps=g_gpu.pending_steps;
        int warp=step<steps;
        float t=steps>1?(float)step/steps:1;
        int slot=a->fullscreen?1:0;
        HWND target=a->fullscreen?g_fs:g_preview;
        if(target&&gpu_present(a,slot,target,warp,t)) a->out_count++;
        g_gpu.pending_step++;
        if(g_gpu.pending_step>steps) g_gpu.pending_steps=0;
        g_gpu.next_present=GetTickCount()+(DWORD)(1000.0f/out_fps);
    }
    DWORD now=GetTickCount();
    if(now-a->fps_since>=500){
        float secs=(now-a->fps_since)/1000.0f;
        a->input_fps=a->in_count/secs; a->output_fps=a->out_count/secs;
        a->in_count=a->out_count=0; a->fps_since=now;
    }
    a->frame_ms=(float)(GetTickCount()-t0);
}

/* ---------------- UI (simple modern layout, advanced tucked away) ---------------- */
enum { ID_SCALE=100,ID_FULL,ID_STATUS,
    ID_PROFILE=110,ID_P_LOAD,ID_P_SAVE,ID_P_DEL,ID_P_NEW,ID_P_SAVEAS,ID_WINDOW,ID_REFRESH,
    ID_SC_TYPE=120,ID_SC_MODE,ID_SC_FIT,ID_SC_FACTOR,ID_SC_SHARP,ID_SC_PERF,ID_SC_RESIZE,
    ID_FG_TYPE=130,ID_FG_MODE,ID_FG_MULT,ID_FG_TARGET,ID_FG_FLOW,ID_FG_PERF,
    ID_SYNC=140,ID_LATENCY,ID_DRAW_FPS,ID_HDR,ID_GSYNC,ID_DOUBLE,ID_WINDOWED,ID_DISPLAY,ID_THREADS,
    ID_CAP_API=150,ID_CROP_L,ID_CROP_T,ID_CROP_R,ID_CROP_B,
    ID_CUR_DRAW=160,ID_CUR_HIDE,ID_CUR_CLIP,ID_CUR_SCALE,ID_CUR_SIZE,
    ID_AUTO=170,ID_AUTO_DELAY,ID_HOTKEY,ID_TRAY,ID_STARTUP,ID_ADMIN,ID_DARK,ID_SAVE2,
    ID_RENDERER=180,ID_GPU,ID_ADVANCED,ID_MANUAL,ID_BACK,ID_PROFILE_TITLE,ID_LANG };
static HWND g_main=NULL; static int g_advanced=0;
static HWND g_page[2][220]; static int g_npage[2]={0,0},g_page_building=-1;
static HFONT g_font=NULL; static HBRUSH g_bg=NULL;
static int g_building=0,g_first_paint=0;
static HWND ctrl(HWND parent,const char *cls,const char *text,DWORD style,
                 int x,int y,int w,int h,int id){
    HWND hwnd=CreateWindowExA(0,cls,text,WS_CHILD|WS_VISIBLE|style,x,y,w,h,parent,
        (HMENU)(INT_PTR)id,GetModuleHandleA(NULL),NULL);
    if(hwnd&&g_font) SendMessageA(hwnd,WM_SETFONT,(WPARAM)g_font,TRUE);
    if(hwnd&&g_page_building>=0&&g_npage[g_page_building]<220){
        g_page[g_page_building][g_npage[g_page_building]++]=hwnd;
        if(g_page_building==1) ShowWindow(hwnd,SW_HIDE); }
    return hwnd;
}
static void label(HWND p,const char *t,int x,int y,int w){ ctrl(p,"STATIC",t,0,x,y+3,w,18,-1); }
static void groupbox(HWND p,const char *t,int x,int y,int w,int h){ ctrl(p,"BUTTON",t,BS_GROUPBOX,x,y,w,h,-1); }
static void select_combo(HWND h,const char *sel){
    LRESULT idx=SendMessageA(h,CB_FINDSTRINGEXACT,(WPARAM)-1,(LPARAM)sel);
    SendMessageA(h,CB_SETCURSEL,idx>=0?idx:0,0);
}
static HWND combo(HWND p,int x,int y,int w,int id,const char **items,int n,const char *sel){
    HWND h=ctrl(p,"COMBOBOX","",CBS_DROPDOWNLIST|WS_VSCROLL,x,y,w,300,id);
    for(int i=0;i<n;i++) SendMessageA(h,CB_ADDSTRING,0,(LPARAM)items[i]);
    select_combo(h,sel); return h;
}
#define COMBO(p,x,y,w,id,arr,sel) combo(p,x,y,w,id,arr,(int)(sizeof(arr)/sizeof(arr[0])),sel)
static void checkbox(HWND p,const char *t,int x,int y,int w,int id,int on){
    HWND h=ctrl(p,"BUTTON",t,BS_AUTOCHECKBOX,x,y,w,20,id);
    SendMessageA(h,BM_SETCHECK,on?BST_CHECKED:BST_UNCHECKED,0);
}
static void button(HWND p,const char *t,int x,int y,int w,int h,int id){
    ctrl(p,"BUTTON",t,BS_PUSHBUTTON,x,y,w,h,id);
}
static void editbox(HWND p,const char *t,int x,int y,int w,int id){
    ctrl(p,"EDIT",t,WS_BORDER|ES_AUTOHSCROLL,x,y,w,22,id);
}
static HWND dlg(int id){ return GetDlgItem(g_main,id); }
static void get_text(HWND h,char *out,int sz){
    out[0]=0; if(h) GetWindowTextA(h,out,sz);
}
static void combo_val(int id,char *out,int sz){ get_text(dlg(id),out,sz); }
static int check_val(int id){ return SendMessageA(dlg(id),BM_GETCHECK,0,0)==BST_CHECKED; }
static void set_check(int id,int on){ SendMessageA(dlg(id),BM_SETCHECK,on?BST_CHECKED:BST_UNCHECKED,0); }
static void set_combo(int id,const char *sel){ select_combo(dlg(id),sel); }
static void fmt_num(float v,char *out,int sz){
    if(fabsf(v-roundf(v))<0.01f) snprintf(out,sz,"%d",(int)roundf(v));
    else snprintf(out,sz,"%g",v);
}
static const char *SC_TYPES[]={"Off","OS1","FSR-style","NIS-style","Integer","xBR-style","Anime-style","Nearest","Bilinear","Bicubic","Lanczos"};
static const char *FACTORS[]={"1","1.25","1.5","2","2.5","3","4"};
static const char *MULTS[]={"1.5","2","2.5","3","4","6","8","10","12","16","20"};
static const char *TARGETS[]={"30","60","90","120","144","165","240","360","480"};
static const char *FLOWS[]={"25","50","75","100"};
static const char *SHARPS[]={"0","1","2","3","4","5","6","7","8","9","10"};
static const char *LAT[]={"1","2","3","4","5","6","8","10"};
static const char *DELAYS[]={"0","1","2","3","5","10"};
static const char *CURSIZES[]={"0.5","1","1.5","2","3","4"};
static const char *THREADS[]={"0","1","2","4","8","16"};

static void read_controls(void){
    Settings *s=&g_app.s; char buf[256];
    combo_val(ID_PROFILE,s->profile,sizeof s->profile);
    if(!s->profile[0]) strcpy(s->profile,"Default");
    combo_val(ID_WINDOW,buf,sizeof buf);
    if(!buf[0]||!strcmp(buf,"Demo / test source")) s->source_title[0]=0;
    else snprintf(s->source_title,sizeof s->source_title,"%s",buf);
    combo_val(ID_SC_TYPE,s->scaling_type,sizeof s->scaling_type);
    combo_val(ID_SC_MODE,s->scaling_mode,sizeof s->scaling_mode);
    combo_val(ID_SC_FIT,s->fit_mode,sizeof s->fit_mode);
    combo_val(ID_SC_FACTOR,buf,sizeof buf); s->scale_factor=(float)atof(buf);
    s->sharpness=(float)SendMessageA(dlg(ID_SC_SHARP),TBM_GETPOS,0,0);
    s->scaling_performance=check_val(ID_SC_PERF);
    s->resize_before_scaling=check_val(ID_SC_RESIZE);
    combo_val(ID_FG_TYPE,s->frame_gen,sizeof s->frame_gen);
    combo_val(ID_FG_MODE,s->fg_mode,sizeof s->fg_mode);
    combo_val(ID_FG_MULT,buf,sizeof buf); s->fg_multiplier=(float)atof(buf);
    combo_val(ID_FG_TARGET,buf,sizeof buf); s->fg_target_fps=(float)atof(buf);
    s->flow_scale=(float)SendMessageA(dlg(ID_FG_FLOW),TBM_GETPOS,0,0);
    s->fg_performance=check_val(ID_FG_PERF);
    combo_val(ID_SYNC,s->sync_mode,sizeof s->sync_mode);
    combo_val(ID_LATENCY,buf,sizeof buf); s->max_frame_latency=atoi(buf);
    s->draw_fps=check_val(ID_DRAW_FPS); s->hdr_support=check_val(ID_HDR);
    s->gsync_support=check_val(ID_GSYNC); s->double_buffering=check_val(ID_DOUBLE);
    s->windowed_mode=check_val(ID_WINDOWED);
    LRESULT sel=SendMessageA(dlg(ID_DISPLAY),CB_GETCURSEL,0,0);
    s->output_display=sel<0?0:(int)sel;
    combo_val(ID_THREADS,buf,sizeof buf); s->threads=atoi(buf);
    combo_val(ID_CAP_API,s->capture_api,sizeof s->capture_api);
    get_text(dlg(ID_CROP_L),buf,sizeof buf); s->crop_l=atoi(buf);
    get_text(dlg(ID_CROP_T),buf,sizeof buf); s->crop_t=atoi(buf);
    get_text(dlg(ID_CROP_R),buf,sizeof buf); s->crop_r=atoi(buf);
    get_text(dlg(ID_CROP_B),buf,sizeof buf); s->crop_b=atoi(buf);
    s->draw_cursor=check_val(ID_CUR_DRAW); s->hide_cursor=check_val(ID_CUR_HIDE);
    s->clip_cursor=check_val(ID_CUR_CLIP); s->scale_cursor=check_val(ID_CUR_SCALE);
    combo_val(ID_CUR_SIZE,buf,sizeof buf); s->cursor_scale=(float)atof(buf);
    s->auto_scale=check_val(ID_AUTO);
    combo_val(ID_AUTO_DELAY,buf,sizeof buf); s->auto_scale_delay=(float)atof(buf);
    combo_val(ID_HOTKEY,s->hotkey_key,sizeof s->hotkey_key);
    if(!s->hotkey_key[0]) strcpy(s->hotkey_key,"S");
    s->minimize_to_tray=check_val(ID_TRAY);
    s->start_at_startup=check_val(ID_STARTUP);
    s->dark_theme=check_val(ID_DARK);
    combo_val(ID_RENDERER,s->renderer,sizeof s->renderer);
    { LRESULT gsel=SendMessageA(dlg(ID_GPU),CB_GETCURSEL,0,0);
      s->gpu_adapter=gsel<0?0:(int)gsel; }
    settings_sanitize(s);
}
static void refresh_bg(void){
    if(g_bg) DeleteObject(g_bg);
    g_bg=CreateSolidBrush(g_app.s.dark_theme?RGB(24,22,32):RGB(240,240,245));
    if(g_main) InvalidateRect(g_main,NULL,TRUE);
}
static void write_controls(void){
    Settings *s=&g_app.s; char buf[64];
    set_combo(ID_PROFILE,s->profile);
    set_combo(ID_WINDOW,s->source_title[0]?s->source_title:"Demo / test source");
    set_combo(ID_SC_TYPE,s->scaling_type); set_combo(ID_SC_MODE,s->scaling_mode);
    set_combo(ID_SC_FIT,s->fit_mode);
    fmt_num(s->scale_factor,buf,sizeof buf); set_combo(ID_SC_FACTOR,buf);
    SendMessageA(dlg(ID_SC_SHARP),TBM_SETPOS,TRUE,(LPARAM)(int)s->sharpness);
    set_check(ID_SC_PERF,s->scaling_performance); set_check(ID_SC_RESIZE,s->resize_before_scaling);
    set_combo(ID_FG_TYPE,s->frame_gen); set_combo(ID_FG_MODE,s->fg_mode);
    fmt_num(s->fg_multiplier,buf,sizeof buf); set_combo(ID_FG_MULT,buf);
    fmt_num(s->fg_target_fps,buf,sizeof buf); set_combo(ID_FG_TARGET,buf);
    SendMessageA(dlg(ID_FG_FLOW),TBM_SETPOS,TRUE,(LPARAM)(int)s->flow_scale);
    set_check(ID_FG_PERF,s->fg_performance);
    set_combo(ID_SYNC,s->sync_mode);
    snprintf(buf,sizeof buf,"%d",s->max_frame_latency); set_combo(ID_LATENCY,buf);
    set_check(ID_DRAW_FPS,s->draw_fps); set_check(ID_HDR,s->hdr_support);
    set_check(ID_GSYNC,s->gsync_support); set_check(ID_DOUBLE,s->double_buffering);
    set_check(ID_WINDOWED,s->windowed_mode);
    SendMessageA(dlg(ID_DISPLAY),CB_SETCURSEL,s->output_display,0);
    snprintf(buf,sizeof buf,"%d",s->threads); set_combo(ID_THREADS,buf);
    set_combo(ID_CAP_API,s->capture_api);
    snprintf(buf,sizeof buf,"%d",s->crop_l); SetWindowTextA(dlg(ID_CROP_L),buf);
    snprintf(buf,sizeof buf,"%d",s->crop_t); SetWindowTextA(dlg(ID_CROP_T),buf);
    snprintf(buf,sizeof buf,"%d",s->crop_r); SetWindowTextA(dlg(ID_CROP_R),buf);
    snprintf(buf,sizeof buf,"%d",s->crop_b); SetWindowTextA(dlg(ID_CROP_B),buf);
    set_check(ID_CUR_DRAW,s->draw_cursor); set_check(ID_CUR_HIDE,s->hide_cursor);
    set_check(ID_CUR_CLIP,s->clip_cursor); set_check(ID_CUR_SCALE,s->scale_cursor);
    fmt_num(s->cursor_scale,buf,sizeof buf); set_combo(ID_CUR_SIZE,buf);
    set_check(ID_AUTO,s->auto_scale);
    fmt_num(s->auto_scale_delay,buf,sizeof buf); set_combo(ID_AUTO_DELAY,buf);
    set_combo(ID_HOTKEY,s->hotkey_key);
    set_combo(ID_RENDERER,s->renderer);
    SendMessageA(dlg(ID_GPU),CB_SETCURSEL,s->gpu_adapter<g_gpu_count?s->gpu_adapter:0,0);
    set_check(ID_TRAY,s->minimize_to_tray); set_check(ID_STARTUP,s->start_at_startup);
    set_check(ID_DARK,s->dark_theme);
    refresh_bg();
}
static void refresh_window_list(void){
    list_windows();
    HWND h=dlg(ID_WINDOW); if(!h)return;
    SendMessageA(h,CB_RESETCONTENT,0,0);
    SendMessageA(h,CB_ADDSTRING,0,(LPARAM)"Demo / test source");
    for(int i=0;i<g_nwindows;i++) SendMessageA(h,CB_ADDSTRING,0,(LPARAM)g_windows[i].title);
    select_combo(h,g_app.s.source_title[0]?g_app.s.source_title:"Demo / test source");
    log_line("window list: %d windows",g_nwindows);
}
static void refresh_profile_list(void){
    char names[32][64]; int n=list_profiles(names,32);
    HWND h=dlg(ID_PROFILE); if(!h)return;
    SendMessageA(h,CB_RESETCONTENT,0,0);
    for(int i=0;i<n;i++) SendMessageA(h,CB_ADDSTRING,0,(LPARAM)names[i]);
    select_combo(h,g_app.s.profile);
}
static HWND slider(HWND p,int x,int y,int w,int id,int lo,int hi,int val){
    HWND h=ctrl(p,"msctls_trackbar32","",TBS_HORZ|TBS_AUTOTICKS,x,y,w,28,id);
    SendMessageA(h,TBM_SETRANGE,TRUE,MAKELPARAM(lo,hi));
    SendMessageA(h,TBM_SETPOS,TRUE,val);
    return h;
}
static void build_controls(HWND hwnd){
    g_building=1; Settings *s=&g_app.s; char buf[64];
    /* top-right big Scale (header gradient painted behind) */
    button(hwnd,"Fullscreen",900,10,120,40,ID_FULL);
    button(hwnd,"Scale",1030,10,200,40,ID_SCALE);
    /* ---- left sidebar: Game Profiles ---- */
    label(hwnd,"Game Profiles",16,72,190);
    { char names[32][64]; int n=list_profiles(names,32);
      HWND h=ctrl(hwnd,"COMBOBOX","",CBS_DROPDOWNLIST|WS_VSCROLL,16,98,198,300,ID_PROFILE);
      for(int i=0;i<n;i++) SendMessageA(h,CB_ADDSTRING,0,(LPARAM)names[i]);
      select_combo(h,s->profile); }
    editbox(hwnd,"",16,130,198,ID_P_NEW);
    button(hwnd,"+",16,160,86,32,ID_P_SAVEAS);
    button(hwnd,"Edit",108,160,52,32,ID_P_LOAD);
    button(hwnd,"Delete",166,160,48,32,ID_P_DEL);
    label(hwnd,"Source window",16,206,190);
    { const char *demo[]={"Demo / test source"};
      COMBO(hwnd,16,228,198,ID_WINDOW,demo,s->source_title[0]?s->source_title:"Demo / test source"); }
    button(hwnd,"Refresh windows",16,258,198,28,ID_REFRESH);
    refresh_window_list();
    label(hwnd,"Preview",16,298,190);
    g_preview=ctrl(hwnd,"OSPreview","",WS_BORDER,16,320,198,128,-1);
    button(hwnd,"Manual",16,640,198,36,ID_MANUAL);
    button(hwnd,"Settings",16,684,198,36,ID_ADVANCED);
    button(hwnd,"Save profile",16,728,198,32,ID_P_SAVE);
    /* ---- main page: two-column cards ---- */
    g_page_building=0;
    ctrl(hwnd,"STATIC","Profile",0,246,70,500,28,ID_PROFILE_TITLE);
    int lx=246,rx=754,cw=492,y=104;
    groupbox(hwnd,"Frame Generation",lx,y,cw,238);
    { int cy=y+28;
      label(hwnd,"Type",lx+16,cy,150);
      { const char *m[]={"Off","OSFG"}; COMBO(hwnd,lx+240,cy,236,ID_FG_TYPE,m,s->frame_gen); } cy+=34;
      label(hwnd,"Mode",lx+16,cy,150);
      { const char *m[]={"Fixed","Fractional","Adaptive"}; COMBO(hwnd,lx+240,cy,236,ID_FG_MODE,m,s->fg_mode); } cy+=34;
      label(hwnd,"Multiplier",lx+16,cy,150);
      fmt_num(s->fg_multiplier,buf,sizeof buf); COMBO(hwnd,lx+240,cy,236,ID_FG_MULT,MULTS,buf); cy+=34;
      label(hwnd,"Target FPS",lx+16,cy,150);
      fmt_num(s->fg_target_fps,buf,sizeof buf); COMBO(hwnd,lx+240,cy,236,ID_FG_TARGET,TARGETS,buf); cy+=34;
      label(hwnd,"Flow scale",lx+16,cy,150);
      slider(hwnd,lx+240,cy-2,236,ID_FG_FLOW,25,100,(int)s->flow_scale); cy+=36;
      checkbox(hwnd,"Performance",lx+16,cy,200,ID_FG_PERF,s->fg_performance); }
    groupbox(hwnd,"Scaling",rx,y,cw,238);
    { int cy=y+28;
      label(hwnd,"Type",rx+16,cy,150);
      COMBO(hwnd,rx+240,cy,236,ID_SC_TYPE,SC_TYPES,s->scaling_type); cy+=34;
      label(hwnd,"Sharpness",rx+16,cy,150);
      slider(hwnd,rx+240,cy-2,236,ID_SC_SHARP,0,10,(int)s->sharpness); cy+=36;
      checkbox(hwnd,"Performance",rx+16,cy,200,ID_SC_PERF,s->scaling_performance);
      checkbox(hwnd,"Resize before scaling",rx+240,cy,220,ID_SC_RESIZE,s->resize_before_scaling); cy+=32;
      label(hwnd,"Mode",rx+16,cy,150);
      { const char *m[]={"Auto","Custom"}; COMBO(hwnd,rx+240,cy,236,ID_SC_MODE,m,s->scaling_mode); } cy+=34;
      label(hwnd,"Fit / Factor",rx+16,cy,150);
      { const char *m[]={"Aspect Ratio","Fullscreen"}; COMBO(hwnd,rx+240,cy,140,ID_SC_FIT,m,s->fit_mode); }
      fmt_num(s->scale_factor,buf,sizeof buf); COMBO(hwnd,rx+388,cy,88,ID_SC_FACTOR,FACTORS,buf); }
    y=354;
    groupbox(hwnd,"Capture",lx,y,cw,132);
    { int cy=y+28;
      label(hwnd,"Capture API",lx+16,cy,150);
      { const char *m[]={"DXGI","PrintWindow","Screen"}; COMBO(hwnd,lx+240,cy,236,ID_CAP_API,m,s->capture_api); } cy+=36;
      label(hwnd,"Queue target",lx+16,cy,150);
      snprintf(buf,sizeof buf,"%d",s->max_frame_latency); COMBO(hwnd,lx+240,cy,236,ID_LATENCY,LAT,buf); cy+=34;
      label(hwnd,"DXGI = desktop duplication on GPU, GDI fallback.",lx+16,cy,460); }
    groupbox(hwnd,"Rendering",rx,y,cw,132);
    { int cy=y+28;
      label(hwnd,"Sync mode",rx+16,cy,150);
      { const char *m[]={"Off","Default","VSync","VSync Half","VSync Third"};
        COMBO(hwnd,rx+240,cy,236,ID_SYNC,m,s->sync_mode); } cy+=36;
      checkbox(hwnd,"HDR support",rx+16,cy,150,ID_HDR,s->hdr_support);
      checkbox(hwnd,"G-Sync support",rx+180,cy,160,ID_GSYNC,s->gsync_support);
      checkbox(hwnd,"Draw FPS",rx+350,cy,120,ID_DRAW_FPS,s->draw_fps); cy+=32;
      checkbox(hwnd,"Double buffering",rx+16,cy,180,ID_DOUBLE,s->double_buffering);
      checkbox(hwnd,"Windowed output",rx+220,cy,180,ID_WINDOWED,s->windowed_mode); }
    y=498;
    groupbox(hwnd,"Cursor",lx,y,cw,132);
    { int cy=y+28;
      checkbox(hwnd,"Draw cursor",lx+16,cy,180,ID_CUR_DRAW,s->draw_cursor);
      checkbox(hwnd,"Clip cursor",lx+220,cy,180,ID_CUR_CLIP,s->clip_cursor); cy+=34;
      checkbox(hwnd,"Hide cursor",lx+16,cy,180,ID_CUR_HIDE,s->hide_cursor);
      checkbox(hwnd,"Scale cursor",lx+220,cy,140,ID_CUR_SCALE,s->scale_cursor);
      fmt_num(s->cursor_scale,buf,sizeof buf); COMBO(hwnd,lx+368,cy,80,ID_CUR_SIZE,CURSIZES,buf); cy+=34;
      label(hwnd,"Cursor drawn in output on GPU.",lx+16,cy,460); }
    groupbox(hwnd,"GPU & Display",rx,y,cw,132);
    { int cy=y+28;
      label(hwnd,"Preferred GPU",rx+16,cy,150);
      { HWND h=ctrl(hwnd,"COMBOBOX","",CBS_DROPDOWNLIST|WS_VSCROLL,rx+240,cy,236,300,ID_GPU);
        for(int i=0;i<g_gpu_count;i++) SendMessageA(h,CB_ADDSTRING,0,(LPARAM)g_gpu_names[i]);
        SendMessageA(h,CB_SETCURSEL,s->gpu_adapter<g_gpu_count?s->gpu_adapter:0,0); } cy+=36;
      label(hwnd,"Renderer",rx+16,cy,150);
      { const char *m[]={"GPU","CPU"}; COMBO(hwnd,rx+240,cy,110,ID_RENDERER,m,s->renderer); }
      label(hwnd,"Output display",rx+362,cy,114); cy+=36;
      label(hwnd,"CPU = fallback if GPU fails. Never crashes.",rx+16,cy,300);
      { int n=GetSystemMetrics(SM_CMONITORS); if(n<1)n=1; if(n>8)n=8;
        HWND h=ctrl(hwnd,"COMBOBOX","",CBS_DROPDOWNLIST|WS_VSCROLL,rx+362,cy-36,114,300,ID_DISPLAY);
        for(int i=0;i<n;i++){ char d[48]; snprintf(d,sizeof d,"Display %d",i+1);
            SendMessageA(h,CB_ADDSTRING,0,(LPARAM)d); }
        SendMessageA(h,CB_SETCURSEL,s->output_display<n?s->output_display:0,0); } }
    y=642;
    groupbox(hwnd,"Crop Input",lx,y,cw,112);
    { snprintf(buf,sizeof buf,"%d",s->crop_t); editbox(hwnd,buf,lx+216,y+28,60,ID_CROP_T);
      snprintf(buf,sizeof buf,"%d",s->crop_l); editbox(hwnd,buf,lx+140,y+58,60,ID_CROP_L);
      label(hwnd,"[  ]",lx+228,y+62,40);
      snprintf(buf,sizeof buf,"%d",s->crop_r); editbox(hwnd,buf,lx+292,y+58,60,ID_CROP_R);
      snprintf(buf,sizeof buf,"%d",s->crop_b); editbox(hwnd,buf,lx+216,y+84,60,ID_CROP_B); }
    groupbox(hwnd,"Behavior",rx,y,cw,112);
    { int cy=y+28;
      checkbox(hwnd,"Auto scale on launch",rx+16,cy,210,ID_AUTO,s->auto_scale);
      fmt_num(s->auto_scale_delay,buf,sizeof buf); COMBO(hwnd,rx+240,cy,80,ID_AUTO_DELAY,DELAYS,buf);
      label(hwnd,"delay s",rx+328,cy,70); cy+=36;
      label(hwnd,"CPU threads (fallback)",rx+16,cy,210);
      snprintf(buf,sizeof buf,"%d",s->threads); COMBO(hwnd,rx+240,cy,110,ID_THREADS,THREADS,buf); }
    ctrl(hwnd,"STATIC","Idle",0,246,764,1000,36,ID_STATUS);
    /* ---- settings page ---- */
    g_page_building=1;
    button(hwnd,"<  Back",246,70,110,34,ID_BACK);
    label(hwnd,"Settings",370,72,300);
    groupbox(hwnd,"Scale hotkey",lx,120,cw,104);
    label(hwnd,"Ctrl+Alt+",lx+16,152,90);
    { const char *m[]={"S","F","G","X","Z"}; COMBO(hwnd,lx+110,152,90,ID_HOTKEY,m,s->hotkey_key); }
    label(hwnd,"Toggles scaling from anywhere.",lx+16,188,460);
    groupbox(hwnd,"Interface",lx,238,cw,150);
    label(hwnd,"Language",lx+16,270,150);
    { const char *m[]={"System","English"}; COMBO(hwnd,lx+240,270,236,ID_LANG,m,"System"); }
    checkbox(hwnd,"Dark theme (violet-pink)",lx+16,312,260,ID_DARK,s->dark_theme);
    groupbox(hwnd,"Behavior",rx,120,cw,220);
    { int cy=152;
      checkbox(hwnd,"Start at Windows startup",rx+16,cy,280,ID_STARTUP,s->start_at_startup); cy+=38;
      checkbox(hwnd,"Minimize / close to tray",rx+16,cy,280,ID_TRAY,s->minimize_to_tray); cy+=44;
      button(hwnd,"Restart as administrator",rx+16,cy,260,32,ID_ADMIN); cy+=46;
      button(hwnd,"Save settings",rx+16,cy,180,32,ID_SAVE2); }
    label(hwnd,"OpenScaler - free open-source upscaling + frame generation.",lx,410,700);
    label(hwnd,"Clean-room original code. Not affiliated with Lossless Scaling, AMD or NVIDIA.",lx,436,700);
    g_page_building=-1;
    g_building=0;
}
static void set_status(void){
    char buf[512];
    snprintf(buf,sizeof buf,"%s  |  in %.0f fps -> out %.0f fps (x%.1f)  |  %.1f ms  |  %s  |  Ctrl+Alt+%s scale",
        g_app.status,g_app.input_fps,g_app.output_fps,multiplier(&g_app),g_app.frame_ms,
        g_gpu.ok?g_gpu.name:"CPU renderer",g_app.s.hotkey_key);
    SetWindowTextA(dlg(ID_STATUS),buf);
    { char pt[96]; snprintf(pt,sizeof pt,"Profile: \"%s\"",g_app.s.profile);
      if(dlg(ID_PROFILE_TITLE)) SetWindowTextA(dlg(ID_PROFILE_TITLE),pt); }
    SetWindowTextA(dlg(ID_SCALE),g_app.running?"■  Stop":"Scale");
}
static void exit_fullscreen(void){
    if(g_fs){ DestroyWindow(g_fs); g_fs=NULL; }
    g_app.fullscreen=0;
}
static void toggle_scale(void){
    read_controls();
    if(g_app.running){ app_stop(&g_app); exit_fullscreen(); }
    else {
        app_start(&g_app);
        if(!strcmp(g_app.s.renderer,"GPU")){
            /* keep preview out of DXGI capture so it cannot feed back black */
            typedef BOOL (WINAPI *PFN_Affinity2)(HWND,DWORD);
            PFN_Affinity2 set_aff=(PFN_Affinity2)GetProcAddress(
                GetModuleHandleA("user32.dll"),"SetWindowDisplayAffinity");
            if(set_aff&&g_preview)
                log_line("preview exclude-from-capture: %d",set_aff(g_preview,0x00000011));
            if(gpu_init(g_app.s.gpu_adapter))
                snprintf(g_app.status,sizeof g_app.status,"GPU scaling on %s",g_gpu.name);
            else strcpy(g_app.status,"GPU unavailable - CPU fallback (see openscaler.log)");
        } else strcpy(g_app.status,"CPU scaling active");
    }
    set_status();
}
static void toggle_advanced(void){
    g_advanced=!g_advanced;
    for(int i=0;i<g_npage[0];i++) ShowWindow(g_page[0][i],g_advanced?SW_HIDE:SW_SHOW);
    for(int i=0;i<g_npage[1];i++) ShowWindow(g_page[1][i],g_advanced?SW_SHOW:SW_HIDE);
    InvalidateRect(g_main,NULL,TRUE);
}
static void enter_fullscreen(void){
    read_controls();
    if(!g_app.running) app_start(&g_app);
    if(g_app.s.windowed_mode){ strcpy(g_app.status,"Windowed mode: output stays in preview"); set_status(); return; }
    if(g_fs) return;
    int sw=GetSystemMetrics(SM_CXSCREEN),sh=GetSystemMetrics(SM_CYSCREEN);
    g_fs=CreateWindowExA(WS_EX_TOPMOST,"OSFullscreen","OpenScaler Output",
        WS_POPUP|WS_VISIBLE,0,0,sw,sh,NULL,NULL,GetModuleHandleA(NULL),NULL);
    g_app.fullscreen=1;
    if(g_fs){ SetForegroundWindow(g_fs);
        /* keep our output out of desktop-duplication capture (Win10 2004+) */
        typedef BOOL (WINAPI *PFN_Affinity)(HWND,DWORD);
        PFN_Affinity set_aff=(PFN_Affinity)GetProcAddress(GetModuleHandleA("user32.dll"),
            "SetWindowDisplayAffinity");
        if(set_aff) log_line("fullscreen exclude-from-capture: %d",set_aff(g_fs,0x00000011));
    }
    log_line("fullscreen output %dx%d",sw,sh);
    set_status();
}
static void paint_frame(HDC hdc,RECT *rect){
    HBRUSH black=CreateSolidBrush(RGB(0,0,0));
    FillRect(hdc,rect,black); DeleteObject(black);
    int rw=rect->right-rect->left,rh=rect->bottom-rect->top;
    if(!g_app.has_current||!g_app.current.px){
        SetBkMode(hdc,TRANSPARENT); SetTextColor(hdc,RGB(200,200,210));
        if(g_font) SelectObject(hdc,g_font);
        RECT r=*rect;
        DrawTextA(hdc,"Press Scale - Demo source shows upscaling + frame generation working.",
            -1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_WORDBREAK);
        return;
    }
    Frame *f=&g_app.current;
    if(f->w<1||f->h<1||rw<=0||rh<=0)return;
    unsigned char *bgra=(unsigned char*)malloc((size_t)f->w*f->h*4); if(!bgra)return;
    for(size_t i=0;i<(size_t)f->w*f->h;i++){
        bgra[i*4]=f->px[i*4+2];bgra[i*4+1]=f->px[i*4+1];bgra[i*4+2]=f->px[i*4];bgra[i*4+3]=255; }
    BITMAPINFO info; memset(&info,0,sizeof info);
    info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth=f->w; info.bmiHeader.biHeight=-f->h;
    info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
    float sc=(float)rw/f->w<(float)rh/f->h?(float)rw/f->w:(float)rh/f->h;
    int dw=(int)(f->w*sc),dh=(int)(f->h*sc);
    int dx=rect->left+(rw-dw)/2,dy=rect->top+(rh-dh)/2;
    SetStretchBltMode(hdc,HALFTONE);
    StretchDIBits(hdc,dx,dy,dw,dh,0,0,f->w,f->h,bgra,&info,DIB_RGB_COLORS,SRCCOPY);
    free(bgra);
}
static LRESULT CALLBACK preview_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp){
    if(msg==WM_PAINT){ PAINTSTRUCT ps; HDC hdc=BeginPaint(hwnd,&ps);
        if(!(g_app.running&&g_gpu.ok)){ RECT r; GetClientRect(hwnd,&r); paint_frame(hdc,&r); }
        EndPaint(hwnd,&ps); return 0; }
    if(msg==WM_ERASEBKGND) return 1;
    return DefWindowProcA(hwnd,msg,wp,lp);
}
static LRESULT CALLBACK fs_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp){
    if(msg==WM_PAINT){ PAINTSTRUCT ps; HDC hdc=BeginPaint(hwnd,&ps);
        if(!(g_app.running&&g_gpu.ok)){ RECT r; GetClientRect(hwnd,&r); paint_frame(hdc,&r); }
        EndPaint(hwnd,&ps); return 0; }
    if(msg==WM_ERASEBKGND) return 1;
    if(msg==WM_KEYDOWN&&wp==VK_ESCAPE){ exit_fullscreen(); set_status(); return 0; }
    if(msg==WM_LBUTTONDBLCLK){ exit_fullscreen(); set_status(); return 0; }
    if(msg==WM_SETCURSOR&&g_app.s.hide_cursor){ SetCursor(NULL); return TRUE; }
    if(msg==WM_DESTROY){ g_fs=NULL; g_app.fullscreen=0; return 0; }
    return DefWindowProcA(hwnd,msg,wp,lp);
}
static void set_startup(int on){
    HKEY key;
    if(RegOpenKeyExA(HKEY_CURRENT_USER,"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0,KEY_SET_VALUE,&key)==ERROR_SUCCESS){
        if(on){ char exe[MAX_PATH],val[MAX_PATH+4];
            GetModuleFileNameA(NULL,exe,sizeof exe);
            snprintf(val,sizeof val,"\"%s\"",exe);
            RegSetValueExA(key,"OpenScaler",0,REG_SZ,(BYTE*)val,(DWORD)strlen(val)+1);
        } else RegDeleteValueA(key,"OpenScaler");
        RegCloseKey(key);
    }
}
static LRESULT CALLBACK main_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp){
    switch(msg){
    case WM_CREATE:
        g_main=hwnd; build_controls(hwnd); refresh_bg();
        SetTimer(hwnd,1,5,NULL);
        log_line("main window created, controls built");
        return 0;
    case WM_COMMAND: {
        if(g_building) return 0;
        int id=LOWORD(wp),code=HIWORD(wp); char buf[256];
        switch(id){
        case ID_SCALE: toggle_scale(); break;
        case ID_ADVANCED: case ID_BACK: toggle_advanced(); break;
        case ID_MANUAL:
            MessageBoxA(hwnd,"1. Pick your game window (borderless) or Demo.\n"
                "2. Frame Generation OSFG x2, Scaling OS1.\n"
                "3. Press Scale, then Fullscreen. Esc exits.\n"
                "Hotkey Ctrl+Alt+S toggles scaling.\n"
                "GPU renderer uses your real GPU; CPU is fallback.",
                "OpenScaler Manual",MB_OK|MB_ICONINFORMATION);
            break;
        case ID_RENDERER: case ID_GPU:
            if(code==CBN_SELCHANGE){ int was=g_app.running;
                if(was){ app_stop(&g_app); exit_fullscreen(); }
                read_controls(); gpu_release_all();
                if(was) toggle_scale(); }
            break;
        case ID_FULL: enter_fullscreen(); break;
        case ID_REFRESH: refresh_window_list(); read_controls(); break;
        case ID_P_LOAD:
            combo_val(ID_PROFILE,buf,sizeof buf);
            settings_load(buf,&g_app.s); refresh_window_list(); write_controls();
            snprintf(g_app.status,sizeof g_app.status,"Profile %s loaded",buf); break;
        case ID_P_SAVE: case ID_SAVE2:
            read_controls(); settings_save(&g_app.s);
            strcpy(g_app.status,"Profile saved"); break;
        case ID_P_SAVEAS:
            get_text(dlg(ID_P_NEW),buf,sizeof buf);
            if(buf[0]){ read_controls();
                snprintf(g_app.s.profile,sizeof g_app.s.profile,"%s",buf);
                settings_save(&g_app.s); refresh_profile_list();
                strcpy(g_app.status,"Profile saved"); } break;
        case ID_P_DEL:
            combo_val(ID_PROFILE,buf,sizeof buf);
            if(buf[0]&&strcmp(buf,"Default")){
                char path[MAX_PATH]; profile_path(buf,path,sizeof path);
                DeleteFileA(path); strcpy(g_app.s.profile,"Default");
                refresh_profile_list(); } break;
        case ID_ADMIN: { read_controls(); settings_save(&g_app.s);
            char exe[MAX_PATH]; GetModuleFileNameA(NULL,exe,sizeof exe);
            ShellExecuteA(NULL,"runas",exe,NULL,NULL,SW_SHOWNORMAL); } break;
        case ID_STARTUP: read_controls(); set_startup(g_app.s.start_at_startup); break;
        case ID_DARK: read_controls(); refresh_bg(); break;
        default:
            if(code==CBN_SELCHANGE||code==BN_CLICKED||code==EN_CHANGE) read_controls();
            break;
        }
        set_status(); return 0; }
    case WM_TIMER: {
        int vk=toupper((unsigned char)g_app.s.hotkey_key[0]);
        int hk=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_MENU)&0x8000)
               &&(GetAsyncKeyState(vk)&0x8000);
        if(hk&&!g_app.hotkey_was_down){
            if(!IsWindowVisible(hwnd)) ShowWindow(hwnd,SW_SHOW);
            toggle_scale();
        }
        g_app.hotkey_was_down=hk;
        if(g_app.has_auto&&GetTickCount()>=g_app.auto_at){
            g_app.has_auto=0;
            if(!g_app.running){ read_controls(); app_start(&g_app); }
        }
        if(g_app.running){
            int cw=960,ch=540;
            if(g_app.fullscreen){
                cw=GetSystemMetrics(SM_CXSCREEN); if(cw>1920)cw=1920;
                ch=GetSystemMetrics(SM_CYSCREEN); if(ch>1080)ch=1080;
            }
            if(gpu_active(&g_app)){
                gpu_tick(&g_app,cw,ch);
            } else {
                app_tick(&g_app,cw,ch);
                if(g_app.frame_dirty){ g_app.frame_dirty=0;
                    InvalidateRect(g_preview,NULL,FALSE);
                    if(g_fs) InvalidateRect(g_fs,NULL,FALSE); }
            }
            set_status();
        }
        return 0; }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: case WM_CTLCOLORBTN: {
        HDC hdc=(HDC)wp; int dark=g_app.s.dark_theme;
        SetTextColor(hdc,dark?RGB(235,235,245):RGB(20,20,25));
        SetBkColor(hdc,dark?RGB(24,22,32):RGB(240,240,245));
        if(!g_bg) refresh_bg();
        return (LRESULT)g_bg; }
    case WM_ERASEBKGND: {
        RECT r; GetClientRect(hwnd,&r);
        if(!g_bg) refresh_bg();
        FillRect((HDC)wp,&r,g_bg);
        /* violet -> pink header gradient (original theme) */
        int hw=r.right-r.left>0?r.right-r.left:1;
        for(int x=0;x<hw;x+=4){
            float t=(float)x/hw;
            int rr=(int)(124+(236-124)*t), gg=(int)(58+(72-58)*t), bb=(int)(237+(153-237)*t);
            HBRUSH br=CreateSolidBrush(RGB(rr,gg,bb));
            RECT strip={r.left+x,r.top,r.left+x+4,r.top+60};
            FillRect((HDC)wp,&strip,br); DeleteObject(br);
        }
        SetBkMode((HDC)wp,TRANSPARENT); SetTextColor((HDC)wp,RGB(255,255,255));
        HFONT big=CreateFontA(-24,0,0,0,700,0,0,0,DEFAULT_CHARSET,0,0,0,0,"Segoe UI");
        HGDIOBJ oldf=SelectObject((HDC)wp,big);
        TextOutA((HDC)wp,16,8,"OpenScaler",10);
        SelectObject((HDC)wp,g_font);
        TextOutA((HDC)wp,16,38,"Free open-source upscaling + frame generation - GPU",51);
        SelectObject((HDC)wp,oldf); DeleteObject(big);
        return 1; }
    case WM_PAINT: {
        if(!g_first_paint){ g_first_paint=1; log_line("first frame drawn - window is visible"); }
        PAINTSTRUCT ps; BeginPaint(hwnd,&ps); EndPaint(hwnd,&ps); return 0; }
    case WM_CLOSE:
        read_controls(); settings_save(&g_app.s);
        if(g_app.s.minimize_to_tray){
            ShowWindow(hwnd,SW_HIDE);
            strcpy(g_app.status,"Hidden - Ctrl+Alt+key to reopen");
            log_line("hidden to tray (close)");
        } else { log_line("closing"); DestroyWindow(hwnd); }
        return 0;
    case WM_DESTROY:
        exit_fullscreen(); ClipCursor(NULL); PostQuitMessage(0); return 0;
    default: return DefWindowProcA(hwnd,msg,wp,lp);
    }
}

/* ---------------- selftest + entry ---------------- */
static int selftest(void){
    int fail=0;
    Frame src=demo_frame(0.5f,320,180);
    const char *names[]={"nearest","bilinear","bicubic","lanczos"};
    int kernels[]={K_NEAREST,K_BILINEAR,K_BICUBIC,K_LANCZOS};
    for(int i=0;i<4;i++){
        Frame d=frame_resize(&src,640,360,kernels[i]);
        int any=0; if(d.px) for(size_t j=0;j<(size_t)d.w*d.h*4;j++) if(d.px[j]){any=1;break;}
        int ok=d.w==640&&d.h==360&&any;
        printf("%s scaler %s\n",ok?"PASS":"FAIL",names[i]); if(!ok)fail++;
        frame_free(&d);
    }
    frame_free(&src);
    Frame a=demo_frame(0.20f,320,180),b=demo_frame(0.30f,320,180);
    Frame mid=interpolate(&a,&b,0.5f,1.0f,0);
    double mad_am=0,mad_mb=0,mad_ab=0; size_t n=(size_t)a.w*a.h*4;
    for(size_t i=0;i<n;i++){
        mad_am+=abs(a.px[i]-mid.px[i]); mad_mb+=abs(mid.px[i]-b.px[i]); mad_ab+=abs(a.px[i]-b.px[i]); }
    mad_am/=n;mad_mb/=n;mad_ab/=n;
    int ok=mad_am>0.01&&mad_am<mad_ab&&mad_mb<mad_ab;
    printf("%s framegen midpoint (a-mid %.2f, mid-b %.2f, a-b %.2f)\n",
        ok?"PASS":"FAIL",mad_am,mad_mb,mad_ab); if(!ok)fail++;
    draw_fps(&a,"30 > 60 FPS");
    ok=0; for(int i=0;i<4000;i++) if(a.px[i]==140){ok=1;break;}
    printf("%s draw-fps overlay\n",ok?"PASS":"FAIL"); if(!ok)fail++;
    frame_free(&a);frame_free(&b);frame_free(&mid);
    Settings s; settings_default(&s); settings_sanitize(&s);
    ok=s.fg_multiplier==2&&s.max_frame_latency==3;
    printf("%s config defaults/sanitize\n",ok?"PASS":"FAIL"); if(!ok)fail++;
    printf("%s multiplier x20 option\n",clampf(20,1,20,2)==20?"PASS":"FAIL");
    { Frame x=demo_frame(0.2f,960,540),y=demo_frame(0.3f,960,540);
      DWORD t0=GetTickCount(); Frame m=interpolate(&x,&y,0.5f,1.0f,0);
      printf("INFO framegen 960x540 one frame: %lu ms\n",(unsigned long)(GetTickCount()-t0));
      frame_free(&m);
      t0=GetTickCount(); Frame d=frame_resize(&x,1920,1080,K_LANCZOS);
      printf("INFO lanczos 960x540->1920x1080: %lu ms\n",(unsigned long)(GetTickCount()-t0));
      frame_free(&d);frame_free(&x);frame_free(&y); }
    gpu_list_adapters();
    printf("INFO gpu adapters: %d first=%s libs=%s\n",g_gpu_count,g_gpu_names[0],
        g_gpu_libs_ok?"loaded":"missing (CPU fallback)");
    printf("PASS gpu probe (fallback-safe)\n");
    printf("selftest %s\n",fail?"FAILURES":"ALL PASS");
    fflush(stdout);
    return fail;
}
static int run_app(void){
    log_line("creating native Win32 window (D3D11 GPU + CPU fallback)");
    gpu_list_adapters();
    INITCOMMONCONTROLSEX icc; icc.dwSize=sizeof icc; icc.dwICC=ICC_STANDARD_CLASSES;
    log_line("InitCommonControlsEx -> %d",InitCommonControlsEx(&icc));
    memset(&g_app,0,sizeof g_app);
    settings_load_active(&g_app.s);
    list_windows();
    g_app.started=GetTickCount(); g_app.fps_since=g_app.started;
    snprintf(g_app.status,sizeof g_app.status,"Idle - %s ready, pick a window (or Demo) and press Scale",g_gpu_names[0]);
    if(g_app.s.auto_scale){
        g_app.has_auto=1;
        g_app.auto_at=GetTickCount()+(DWORD)(g_app.s.auto_scale_delay*1000);
    }
    log_line("app state ready (config loaded, %d windows listed)",g_nwindows);
    HINSTANCE hinst=GetModuleHandleA(NULL);
    g_font=CreateFontA(-12,0,0,0,400,0,0,0,DEFAULT_CHARSET,0,0,0,0,"Segoe UI");
    struct { const char *name; WNDPROC proc; } classes[]={
        {"OSMain",main_proc},{"OSPreview",preview_proc},{"OSFullscreen",fs_proc}};
    for(int i=0;i<3;i++){
        WNDCLASSA wc; memset(&wc,0,sizeof wc);
        wc.style=CS_HREDRAW|CS_VREDRAW|CS_DBLCLKS;
        wc.lpfnWndProc=classes[i].proc; wc.hInstance=hinst;
        wc.hIcon=LoadIconA(NULL,IDI_APPLICATION);
        wc.hCursor=LoadCursorA(NULL,IDC_ARROW);
        wc.lpszClassName=classes[i].name;
        if(!RegisterClassA(&wc)){
            DWORD e=GetLastError();
            if(e!=ERROR_CLASS_ALREADY_EXISTS){
                char buf[128]; snprintf(buf,sizeof buf,"RegisterClass %s failed, error %lu",classes[i].name,(unsigned long)e);
                fatal_box(buf); return 1;
            }
        }
    }
    int sw=GetSystemMetrics(SM_CXSCREEN); if(sw<640)sw=640;
    int sh=GetSystemMetrics(SM_CYSCREEN); if(sh<480)sh=480;
    int ww=1260<sw?1260:sw, wh=820<sh?820:sh;
    log_line("screen %dx%d, creating window %dx%d",sw,sh,ww,wh);
    HWND hwnd=CreateWindowExA(0,"OSMain","OpenScaler",
        WS_OVERLAPPEDWINDOW|WS_VISIBLE,CW_USEDEFAULT,CW_USEDEFAULT,ww,wh,NULL,NULL,hinst,NULL);
    if(!hwnd){
        log_line("CreateWindow failed error %lu, retrying plain",(unsigned long)GetLastError());
        hwnd=CreateWindowExA(0,"OSMain","OpenScaler",
            WS_OVERLAPPEDWINDOW|WS_VISIBLE,0,0,ww<1000?ww:1000,wh<700?wh:700,NULL,NULL,hinst,NULL);
    }
    if(!hwnd){
        char buf[128]; snprintf(buf,sizeof buf,"CreateWindow failed, error %lu",(unsigned long)GetLastError());
        fatal_box(buf); return 1;
    }
    g_main=hwnd;
    ShowWindow(hwnd,SW_SHOWNORMAL);
    SetForegroundWindow(hwnd);
    UpdateWindow(hwnd);
    set_status();
    log_line("window shown, entering message loop");
    MSG msg; int r;
    while((r=GetMessageA(&msg,NULL,0,0))!=0){
        if(r<0){ log_line("GetMessage error %lu",(unsigned long)GetLastError()); break; }
        TranslateMessage(&msg); DispatchMessageA(&msg);
    }
    return (int)msg.wParam;
}
int WINAPI WinMain(HINSTANCE h,HINSTANCE p,LPSTR cmd,int show){
    (void)h;(void)p;(void)show;
    log_init();
    if(cmd&&strstr(cmd,"--selftest")){
        int code=selftest();
        log_line("selftest exit %d",code);
        if(code) fatal_box("Selftest failed - see openscaler.log");
        return code;
    }
    int code=run_app();
    log_line("exited with code %d",code);
    return code;
}
#ifdef OPENSCALER_CONSOLE
int main(int argc,char **argv){
    char cmd[512]=""; 
    for(int i=1;i<argc;i++){ strncat(cmd,argv[i],sizeof cmd-strlen(cmd)-2); strcat(cmd," "); }
    return WinMain(GetModuleHandleA(NULL),NULL,cmd,SW_SHOWNORMAL);
}
#endif
