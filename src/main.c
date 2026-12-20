// StirlingFix - winspool.drv proxy for Stirling 1.31
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <imm.h>

extern const char *const g_exp_names[];
extern const int g_exp_count, g_ord_first, g_ord_count;
extern void *g_exp_tbl[], *g_ord_tbl[];
void prof_common(void); void prof_exit(void);

#define F_IME    1
#define F_CARET  2
#define F_SINFO  4
#define F_DBUF   8
#define F_COAL   16
#define F_TEXT   32
#define F_PUMP   64
#define F_ALWAYS 0x8000

static HMODULE g_real, g_self, g_exe;
static DWORD g_mainTid;
static char g_dir[MAX_PATH], g_ini[MAX_PATH];
static unsigned g_cfg;
static int g_bench;

static int __cdecl missing_stub(void){ return 0; }

/* ------------------------------------------------------------ util */
static LONGLONG g_qpf;
static LONGLONG now(void){ LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static int us(LONGLONG t){ return (int)((double)t*1000000.0/(double)g_qpf); }

static HANDLE g_log=INVALID_HANDLE_VALUE;
static void logs(const char *s){ DWORD n; if(g_log!=INVALID_HANDLE_VALUE) WriteFile(g_log,s,lstrlenA(s),&n,0); }
static void logf(const char *fmt,...){ char b[1024]; va_list a; va_start(a,fmt); wvsprintfA(b,fmt,a); va_end(a); logs(b); }

/* ------------------------------------------------------------ profiler slots */
typedef struct { const char *dll,*name; void *target,*orig; void **iat; unsigned cnt; LONGLONG incl,excl,mx; } SLOT;
#define MAXSLOT 800
static SLOT g_slots[MAXSLOT]; static int g_nslots;
typedef struct { void *ret; int idx; DWORD esp; LONGLONG t0,child; } SH;
#define MAXSH 256
static SH g_sh[MAXSH]; static int g_sp;

void* __cdecl prof_enter(int idx, void **pret){
    SLOT *s=&g_slots[idx];
    if(GetCurrentThreadId()!=g_mainTid) return s->target;
    DWORD esp=(DWORD)pret;
    while(g_sp>0 && g_sh[g_sp-1].esp<=esp) g_sp--;
    if(g_sp>=MAXSH) return s->target;
    SH *e=&g_sh[g_sp++]; e->ret=*pret; e->idx=idx; e->esp=esp; e->child=0;
    *pret=(void*)prof_exit; e->t0=now();
    return s->target;
}
void* __cdecl prof_leave(DWORD esp){
    LONGLONG t=now();
    while(g_sp>1 && g_sh[g_sp-2].esp<esp) g_sp--;
    SH *e=&g_sh[--g_sp]; SLOT *s=&g_slots[e->idx];
    LONGLONG dt=t-e->t0;
    s->cnt++; s->incl+=dt; s->excl+=dt-e->child; if(dt>s->mx) s->mx=dt;
    if(g_sp>0) g_sh[g_sp-1].child+=dt;
    return e->ret;
}

/* ------------------------------------------------------------ IAT */
typedef struct { const char *dll,*name; void *hook; void **porig; unsigned flag; void **iat; int slot; void *orig; } HOOK;

static void iat_write(void **p, void *v){ DWORD o; VirtualProtect(p,4,PAGE_READWRITE,&o); *p=v; VirtualProtect(p,4,o,&o); }

typedef void (*IMPCB)(const char *dll,const char *name,void **iat,void *ctx);
static void enum_imports(IMPCB cb, void *ctx){
    BYTE *b=(BYTE*)g_exe; IMAGE_NT_HEADERS *nt=(IMAGE_NT_HEADERS*)(b+((IMAGE_DOS_HEADER*)b)->e_lfanew);
    DWORD rva=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress; if(!rva) return;
    for(IMAGE_IMPORT_DESCRIPTOR *d=(IMAGE_IMPORT_DESCRIPTOR*)(b+rva); d->Name; d++){
        const char *dll=(const char*)(b+d->Name);
        IMAGE_THUNK_DATA *ilt=(IMAGE_THUNK_DATA*)(b+(d->OriginalFirstThunk?d->OriginalFirstThunk:d->FirstThunk));
        void **iat=(void**)(b+d->FirstThunk);
        for(;ilt->u1.AddressOfData;ilt++,iat++){
            if(ilt->u1.Ordinal&IMAGE_ORDINAL_FLAG) continue;
            cb(dll,(const char*)((IMAGE_IMPORT_BY_NAME*)(b+ilt->u1.AddressOfData))->Name,iat,ctx);
        }
    }
}

/* ------------------------------------------------------------ fix: IME */
static BOOL (WINAPI *o_ImmSetCompositionWindow)(HIMC,LPCOMPOSITIONFORM);
static HIMC (WINAPI *o_ImmGetContext)(HWND);
static BOOL (WINAPI *o_ImmReleaseContext)(HWND,HIMC);
static LRESULT (WINAPI *o_DefWindowProcA)(HWND,UINT,WPARAM,LPARAM);
static LRESULT (WINAPI *o_CallWindowProcA)(WNDPROC,HWND,UINT,WPARAM,LPARAM);
static HWND ime_last_hwnd, ime_hwnd; static HIMC ime_last_imc, ime_applied_imc;
static COMPOSITIONFORM ime_pending, ime_applied; static int ime_has_pending, ime_has_applied;
static UINT_PTR ime_timer; static int g_imeDelay=120;

static int cf_same(const COMPOSITIONFORM *a,const COMPOSITIONFORM *b){
    return a->dwStyle==b->dwStyle && a->ptCurrentPos.x==b->ptCurrentPos.x && a->ptCurrentPos.y==b->ptCurrentPos.y &&
           (!(a->dwStyle&(CFS_RECT|CFS_EXCLUDE)) || EqualRect(&a->rcArea,&b->rcArea));
}
static void ime_flush(void){
    if(ime_timer){ KillTimer(NULL,ime_timer); ime_timer=0; }
    if(!ime_has_pending) return;
    ime_has_pending=0;
    if(!IsWindow(ime_hwnd)) return;
    HIMC h=o_ImmGetContext(ime_hwnd);
    if(h){ o_ImmSetCompositionWindow(h,&ime_pending); ime_applied=ime_pending; ime_applied_imc=h; ime_has_applied=1; o_ImmReleaseContext(ime_hwnd,h); }
}
static VOID CALLBACK ime_timerproc(HWND w,UINT m,UINT_PTR id,DWORD t){ ime_flush(); }
static DWORD ime_ctx_tick;
static HIMC WINAPI h_ImmGetContext(HWND w){
    if(GetCurrentThreadId()!=g_mainTid) return o_ImmGetContext(w);
    DWORD t=GetTickCount();
    if(w && w==ime_last_hwnd && ime_last_imc && t-ime_ctx_tick<1000) return ime_last_imc;
    HIMC h=o_ImmGetContext(w); ime_last_hwnd=w; ime_last_imc=h; ime_ctx_tick=t; return h;
}
static BOOL WINAPI h_ImmReleaseContext(HWND w,HIMC h){
    if(h && h==ime_last_imc && w==ime_last_hwnd) return TRUE;   /* real one is a no-op as well */
    return o_ImmReleaseContext(w,h);
}
static BOOL WINAPI h_ImmSetCompositionWindow(HIMC h,LPCOMPOSITIONFORM f){
    if(!f || !h || h!=ime_last_imc || GetCurrentThreadId()!=g_mainTid) return o_ImmSetCompositionWindow(h,f);
    if(!ime_has_pending && ime_has_applied && h==ime_applied_imc && cf_same(f,&ime_applied)) return TRUE;
    ime_pending=*f; ime_hwnd=ime_last_hwnd; ime_has_pending=1;
    ime_timer=SetTimer(NULL,ime_timer,g_imeDelay,ime_timerproc);
    return TRUE;
}
static LRESULT WINAPI h_DefWindowProcA(HWND w,UINT m,WPARAM wp,LPARAM lp){
    if(m==WM_IME_STARTCOMPOSITION && ime_has_pending) ime_flush();
    return o_DefWindowProcA(w,m,wp,lp);
}
static LRESULT WINAPI h_CallWindowProcA(WNDPROC p,HWND w,UINT m,WPARAM wp,LPARAM lp){
    if(m==WM_IME_STARTCOMPOSITION && ime_has_pending) ime_flush();
    return o_CallWindowProcA(p,w,m,wp,lp);
}

/* ------------------------------------------------------------ fix: caret */
static BOOL (WINAPI *o_CreateCaret)(HWND,HBITMAP,int,int);
static BOOL (WINAPI *o_DestroyCaret)(void);
static BOOL (WINAPI *o_ShowCaret)(HWND);
static BOOL (WINAPI *o_HideCaret)(HWND);
static HWND car_hwnd; static HBITMAP car_bmp; static int car_w,car_h,car_valid,car_L,car_P;

static BOOL WINAPI h_CreateCaret(HWND w,HBITMAP b,int cw,int ch){
    if(car_valid && w==car_hwnd && b==car_bmp && cw==car_w && ch==car_h && car_L<=1 && car_P<=1){
        GUITHREADINFO g; g.cbSize=sizeof g;
        if(GetGUIThreadInfo(GetCurrentThreadId(),&g) && g.hwndCaret==w){
            if(car_P<car_L && car_P==0 && car_L==1){ /* was left logically hidden: really hide */ if(o_HideCaret(w)) car_P=1; }
            car_L=1; return TRUE;
        }
    }
    BOOL r=o_CreateCaret(w,b,cw,ch);
    car_valid=r; car_hwnd=w; car_bmp=b; car_w=cw; car_h=ch; car_L=car_P=1;
    return r;
}
static BOOL WINAPI h_DestroyCaret(void){ car_valid=0; return o_DestroyCaret(); }
static BOOL WINAPI h_ShowCaret(HWND w){
    if(!car_valid || (w && w!=car_hwnd)) return o_ShowCaret(w);
    if(car_L>0) car_L--;
    if(car_P>car_L){ BOOL r=o_ShowCaret(w); if(r) car_P--; return r; }
    return TRUE;
}
static BOOL WINAPI h_HideCaret(HWND w){
    if(!car_valid || (w && w!=car_hwnd)) return o_HideCaret(w);
    BOOL r=o_HideCaret(w); if(r){ car_L++; car_P++; } return r;
}

/* ------------------------------------------------------------ fix: scroll info */
static int (WINAPI *o_SetScrollInfo)(HWND,int,LPCSCROLLINFO,BOOL);
static int WINAPI h_SetScrollInfo(HWND w,int bar,LPCSCROLLINFO si,BOOL redraw){
    if(si && si->cbSize>=sizeof(SCROLLINFO) && (si->fMask&~SIF_TRACKPOS)==(SIF_RANGE|SIF_PAGE|SIF_POS)){
        SCROLLINFO c; c.cbSize=sizeof c; c.fMask=SIF_RANGE|SIF_PAGE|SIF_POS;
        if(GetScrollInfo(w,bar,&c) && c.nMin==si->nMin && c.nMax==si->nMax && c.nPage==si->nPage && c.nPos==si->nPos) return c.nPos;
    }
    return o_SetScrollInfo(w,bar,si,redraw);
}

/* ------------------------------------------------------------ fix: double buffered WM_PAINT */
static HDC (WINAPI *o_BeginPaint)(HWND,LPPAINTSTRUCT);
static BOOL (WINAPI *o_EndPaint)(HWND,const PAINTSTRUCT*);
static HDC db_dc, db_real; static HBITMAP db_bmp, db_oldbmp; static int db_w,db_h,db_save,db_active; static HWND db_hwnd;

static HDC WINAPI h_BeginPaint(HWND w,LPPAINTSTRUCT ps){
    HDC dc=o_BeginPaint(w,ps);
    if(!dc || db_active || GetCurrentThreadId()!=g_mainTid) return dc;
    if(!(GetWindowLongA(w,GWL_STYLE)&WS_VSCROLL)) return dc;
    RECT rc=ps->rcPaint; if(rc.right<=rc.left || rc.bottom<=rc.top) return dc;
    RECT cl; GetClientRect(w,&cl);
    if(cl.right>db_w || cl.bottom>db_h || !db_dc){
        if(!db_dc){ db_dc=CreateCompatibleDC(dc); if(!db_dc) return dc; }
        int nw=cl.right>db_w?cl.right+64:db_w, nh=cl.bottom>db_h?cl.bottom+64:db_h;
        HBITMAP nb=CreateCompatibleBitmap(dc,nw,nh); if(!nb) return dc;
        HBITMAP ob=(HBITMAP)SelectObject(db_dc,nb);
        if(db_bmp) DeleteObject(db_bmp); else db_oldbmp=ob;
        db_bmp=nb; db_w=nw; db_h=nh;
    }
    db_save=SaveDC(db_dc);
    BitBlt(db_dc,rc.left,rc.top,rc.right-rc.left,rc.bottom-rc.top,dc,rc.left,rc.top,SRCCOPY);
    IntersectClipRect(db_dc,rc.left,rc.top,rc.right,rc.bottom);
    db_real=dc; db_hwnd=w; db_active=1; ps->hdc=db_dc;
    return db_dc;
}
static BOOL WINAPI h_EndPaint(HWND w,const PAINTSTRUCT *ps){
    if(db_active && w==db_hwnd && ps && ps->hdc==db_dc){
        RECT rc=ps->rcPaint;
        RestoreDC(db_dc,db_save);
        BitBlt(db_real,rc.left,rc.top,rc.right-rc.left,rc.bottom-rc.top,db_dc,rc.left,rc.top,SRCCOPY);
        ((PAINTSTRUCT*)ps)->hdc=db_real; db_active=0;
    }
    return o_EndPaint(w,ps);
}

/* ------------------------------------------------------------ fix: coalesce UpdateWindow while input is pending */
static BOOL (WINAPI *o_UpdateWindow)(HWND);
static DWORD coal_last; static int g_coalMs=33;
static BOOL WINAPI h_UpdateWindow(HWND w){
    if(GetCurrentThreadId()==g_mainTid){
        DWORD t=GetTickCount();
        if(t-coal_last<(DWORD)g_coalMs && (HIWORD(GetQueueStatus(QS_KEY|QS_MOUSEBUTTON))&(QS_KEY|QS_MOUSEBUTTON))) return TRUE;
        coal_last=t;
    }
    return o_UpdateWindow(w);
}


/* ------------------------------------------------------------ fix: text (glyph-index output, no font linking / EUDC / Uniscribe) */
static BOOL (WINAPI *o_ExtTextOutA)(HDC,int,int,UINT,const RECT*,LPCSTR,UINT,const INT*);
static int g_atlas=1;
/* mode 0 = leave alone
   mode 1 = antialiased TrueType font: draw by glyph index (no font linking / EUDC / Uniscribe)
   mode 3 = bilevel font (bitmap font, or TrueType drawn from embedded bitmaps): own glyph atlas.
            Every character is rendered by GDI exactly once into a monochrome atlas; after that a line
            is composed from the atlas and sent to the window with a single BitBlt. */
#define AT_COLS 128
#define AT_ROWS 96
typedef struct { LOGFONTA lf; int mode; UINT cp; WORD *tbl,*tblU; WORD gDot,gMid; int cw,ch,tt; HDC adc; HBITMAP abmp,aold; int nslot; } FONTC;
#define NFONTC 4
static FONTC g_fc[NFONTC]; static int g_fcNext;
static HDC g_lineDC; static HBITMAP g_lineBmp;
#define LINE_W 4096
#define LINE_H 64
#define G_UNKNOWN 0xFFFE
#define G_MISSING 0xFFFF
static int bytes_eq(const void *a,const void *b,int n){ const BYTE *p=a,*q=b; while(n--) if(*p++!=*q++) return 0; return 1; }
static WORD glyph_of(HDC dc,WCHAR wc){ WORD g=G_MISSING; if(GetGlyphIndicesW(dc,&wc,1,&g,GGI_MARK_NONEXISTING_GLYPHS)==GDI_ERROR) return G_MISSING; return g>=G_UNKNOWN?G_MISSING:g; }

/* does this font render with gray / coloured (antialiased) pixels? */
static int font_is_aa(HDC dc,HFONT hf,int w,int h){
    int aa=0; HDC m=CreateCompatibleDC(dc); if(!m) return 1;
    HBITMAP b=CreateCompatibleBitmap(dc,w*4,h); if(!b){ DeleteDC(m); return 1; }
    HBITMAP ob=(HBITMAP)SelectObject(m,b); HFONT of=(HFONT)SelectObject(m,hf);
    RECT r={0,0,w*4,h}; SetTextColor(m,0); SetBkColor(m,0xFFFFFF);
    o_ExtTextOutA(m,0,0,ETO_OPAQUE,&r,"W8\x82\xA0",4,0);
    for(int y=0;y<h && !aa;y++) for(int x=0;x<w*4;x++){ COLORREF c=GetPixel(m,x,y); if(c!=0 && c!=0xFFFFFF){ aa=1; break; } }
    SelectObject(m,of); SelectObject(m,ob); DeleteObject(b); DeleteDC(m);
    return aa;
}
static FONTC *font_cache(HDC dc){
    HFONT hf=(HFONT)GetCurrentObject(dc,OBJ_FONT); if(!hf) return 0;
    LOGFONTA lf; int i; for(i=0;i<(int)sizeof lf;i++) ((BYTE*)&lf)[i]=0;
    if(!GetObjectA(hf,sizeof lf,&lf)) return 0;
    for(i=0;i<NFONTC;i++) if(g_fc[i].tbl && bytes_eq(&lf,&g_fc[i].lf,sizeof lf)) return &g_fc[i];
    FONTC *f=&g_fc[g_fcNext]; g_fcNext=(g_fcNext+1)%NFONTC;
    f->lf=lf; f->mode=0; f->nslot=0;
    if(lf.lfCharSet==SHIFTJIS_CHARSET) f->cp=932;
    else { CHARSETINFO ci; f->cp=(lf.lfCharSet!=DEFAULT_CHARSET && lf.lfCharSet!=ANSI_CHARSET && TranslateCharsetInfo((DWORD*)(ULONG_PTR)lf.lfCharSet,&ci,TCI_SRCCHARSET))?ci.ciACP:GetACP(); }
    if(!f->tbl){ f->tbl=(WORD*)VirtualAlloc(0,65536*sizeof(WORD),MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE); if(!f->tbl) return 0; }
    for(i=0;i<65536;i++) f->tbl[i]=G_UNKNOWN;
    if(!f->tblU) f->tblU=(WORD*)VirtualAlloc(0,65536*sizeof(WORD),MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    if(f->tblU) for(i=0;i<65536;i++) f->tblU[i]=G_UNKNOWN;
    CPINFO cpi; if(!GetCPInfo(f->cp,&cpi) || cpi.MaxCharSize>2) return f;
    TEXTMETRICA tm; if(!GetTextMetricsA(dc,&tm)) return f;
    f->cw=tm.tmAveCharWidth; f->ch=tm.tmHeight; f->tt=0;
    int fixed=!(tm.tmPitchAndFamily&TMPF_FIXED_PITCH);
    if(tm.tmPitchAndFamily&(TMPF_TRUETYPE|TMPF_VECTOR)){
        WORD a=glyph_of(dc,L'A'); f->gDot=glyph_of(dc,L'.'); f->gMid=glyph_of(dc,0x30FB);
        if(f->gMid==G_MISSING) f->gMid=glyph_of(dc,0x3000);
        if(a!=G_MISSING && f->gDot!=G_MISSING && a!=f->gDot && f->gMid!=G_MISSING) f->tt=1;
    }
    int aa=1;
    if(g_atlas && !f->tt && fixed && f->cw>=3 && f->cw*2<=LINE_H && f->ch>=4 && f->ch<=LINE_H) aa=0;      /* bitmap font: always bilevel enough */
    else if(g_atlas && fixed && f->cw>=3 && f->cw*2<=LINE_H && f->ch>=4 && f->ch<=LINE_H && !lf.lfEscapement && !lf.lfOrientation) aa=font_is_aa(dc,hf,f->cw,f->ch);
    if(!aa){
        if(!f->adc) f->adc=CreateCompatibleDC(0);
        if(f->adc){ HBITMAP nb=CreateBitmap(AT_COLS*2*f->cw,AT_ROWS*f->ch,1,1,0);      /* atlas for this cell size */
            if(nb){ HBITMAP ob=(HBITMAP)SelectObject(f->adc,nb); if(f->abmp) DeleteObject(f->abmp); else f->aold=ob; f->abmp=nb; f->mode=3; } }
        if(!g_lineDC){ g_lineDC=CreateCompatibleDC(0); g_lineBmp=CreateBitmap(LINE_W,LINE_H,1,1,0); if(g_lineDC && g_lineBmp) SelectObject(g_lineDC,g_lineBmp); else f->mode=0; }
    }
    if(f->mode==0 && f->tt) f->mode=1;
    if(g_bench) logf("font: face=\"%s\" h=%d w=%d weight=%d charset=%d quality=%d | tm h=%d avew=%d maxw=%d pitchfam=%02x | cp=%d tt=%d aa=%d mode=%d\r\n",lf.lfFaceName,lf.lfHeight,lf.lfWidth,lf.lfWeight,lf.lfCharSet,lf.lfQuality,tm.tmHeight,tm.tmAveCharWidth,tm.tmMaxCharWidth,tm.tmPitchAndFamily,f->cp,f->tt,aa,f->mode);
    return f;
}
/* render one character into a new atlas slot; returns slot number or G_MISSING when the atlas is full */
static WORD atlas_add(FONTC *f,HDC dc,LPCSTR p,int len){
    if(f->nslot>=AT_COLS*AT_ROWS) return G_MISSING;
    int slot=f->nslot++, sx=(slot%AT_COLS)*2*f->cw, sy=(slot/AT_COLS)*f->ch;
    RECT r={sx,sy,sx+2*f->cw,sy+f->ch};
    HFONT hf=(HFONT)GetCurrentObject(dc,OBJ_FONT), of=(HFONT)SelectObject(f->adc,hf);
    SetTextColor(f->adc,0); SetBkColor(f->adc,0xFFFFFF); SetBkMode(f->adc,OPAQUE);
    int done=0;
    if(f->tt){   /* TrueType: by glyph index, so font linking / EUDC are never consulted */
        WCHAR wc[4]; WORD g=G_MISSING; int n=MultiByteToWideChar(f->cp,MB_ERR_INVALID_CHARS,p,len,wc,4);
        if(n==1 && !(wc[0]>=0xE000 && wc[0]<=0xF8FF) && wc[0]>=0x20 && !(wc[0]>=0x7F && wc[0]<0xA0)) g=glyph_of(f->adc,wc[0]);
        if(g==G_MISSING) g=len==2?f->gMid:f->gDot;
        done=ExtTextOutW(f->adc,sx,sy,ETO_OPAQUE|ETO_CLIPPED|ETO_GLYPH_INDEX,&r,(LPCWSTR)&g,1,0);
    }
    if(!done) o_ExtTextOutA(f->adc,sx,sy,ETO_OPAQUE|ETO_CLIPPED,&r,p,len,0);     /* bitmap font: exactly what Stirling would have drawn */
    SelectObject(f->adc,of);
    return (WORD)slot;
}
/* send the first w pixels of the composed monochrome line to the device */
static void line_blit(HDC dc,FONTC *f,int x,int y,UINT opt,const RECT *rc,int w){
    if((opt&ETO_OPAQUE) && rc) o_ExtTextOutA(dc,0,0,ETO_OPAQUE,rc,"",0,0);
    int l=x,t=y,r=x+w,bt=y+f->ch;
    if((opt&ETO_CLIPPED) && rc){ if(l<rc->left) l=rc->left; if(t<rc->top) t=rc->top; if(r>rc->right) r=rc->right; if(bt>rc->bottom) bt=rc->bottom; }
    if(r<=l || bt<=t) return;
    if(GetBkMode(dc)==OPAQUE) BitBlt(dc,l,t,r-l,bt-t,g_lineDC,l-x,t-y,SRCCOPY);          /* 0 bits -> text colour, 1 bits -> background colour */
    else { COLORREF tc=SetTextColor(dc,0), bc=SetBkColor(dc,0xFFFFFF);
        BitBlt(dc,l,t,r-l,bt-t,g_lineDC,l-x,t-y,SRCAND);
        SetTextColor(dc,tc); SetBkColor(dc,0);
        BitBlt(dc,l,t,r-l,bt-t,g_lineDC,l-x,t-y,SRCPAINT);
        SetBkColor(dc,bc); }
}
static BOOL WINAPI h_ExtTextOutA(HDC dc,int x,int y,UINT opt,const RECT *rc,LPCSTR str,UINT n,const INT *dx){
    UINT i,k;
    if(!str || !n || n>120 || (opt&(ETO_GLYPH_INDEX|ETO_PDY)) || GetCurrentThreadId()!=g_mainTid) return o_ExtTextOutA(dc,x,y,opt,rc,str,n,dx);
    for(i=0;i<n;i++) if((BYTE)str[i]>=0x80) break;
    if(i==n) return o_ExtTextOutA(dc,x,y,opt,rc,str,n,dx);          /* pure ASCII: already fast */
    FONTC *f=font_cache(dc);
    if(!f || !f->mode) return o_ExtTextOutA(dc,x,y,opt,rc,str,n,dx);
    if(f->mode==3){
        if(GetTextAlign(dc)&(TA_UPDATECP|TA_RIGHT|TA_CENTER|TA_BOTTOM|TA_BASELINE)) return o_ExtTextOutA(dc,x,y,opt,rc,str,n,dx);
        WORD sl[128]; int xo[128],wd[128],cum=0,cnt=0;
        for(i=0;i<n;){
            BYTE b=(BYTE)str[i]; int len=(b>=0x80 && i+1<n && IsDBCSLeadByteEx(f->cp,b))?2:1;
            UINT code=len==2?((UINT)b<<8)|(BYTE)str[i+1]:b;
            WORD g=f->tbl[code];
            if(g==G_UNKNOWN){ g=atlas_add(f,dc,str+i,len); if(g==G_MISSING) return o_ExtTextOutA(dc,x,y,opt,rc,str,n,dx); f->tbl[code]=g; }
            sl[cnt]=g; xo[cnt]=cum; wd[cnt]=len*f->cw; cnt++;
            cum+=dx?dx[i]+(len==2?dx[i+1]:0):f->cw*len; i+=len;
        }
        int w=xo[cnt-1]+wd[cnt-1]; if(cum>w) w=cum;
        if(w<=0 || w>LINE_W) return o_ExtTextOutA(dc,x,y,opt,rc,str,n,dx);
        PatBlt(g_lineDC,0,0,w,f->ch,WHITENESS);
        for(k=0;k<(UINT)cnt;k++) if(xo[k]>=0) BitBlt(g_lineDC,xo[k],0,wd[k],f->ch,f->adc,(sl[k]%AT_COLS)*2*f->cw,(sl[k]/AT_COLS)*f->ch,SRCCOPY);
        line_blit(dc,f,x,y,opt,rc,w);
        return TRUE;
    }
    /* mode 1 */
    WORD gl[128]; INT adv[128];
    for(i=0,k=0;i<n;k++){
        BYTE b=(BYTE)str[i]; int len=(b>=0x80 && i+1<n && IsDBCSLeadByteEx(f->cp,b))?2:1;
        UINT code=len==2?((UINT)b<<8)|(BYTE)str[i+1]:b;
        WORD g=f->tbl[code];
        if(g==G_UNKNOWN){
            WCHAR wc[4]; int r=MultiByteToWideChar(f->cp,MB_ERR_INVALID_CHARS,str+i,len,wc,4);
            if(r!=1 || (wc[0]>=0xE000 && wc[0]<=0xF8FF) || wc[0]<0x20 || (wc[0]>=0x7F && wc[0]<0xA0)) g=G_MISSING; else g=glyph_of(dc,wc[0]);
            f->tbl[code]=g;
        }
        if(g==G_MISSING) g=len==2?f->gMid:f->gDot;
        gl[k]=g; adv[k]=dx?dx[i]+(len==2?dx[i+1]:0):0; i+=len;
    }
    return ExtTextOutW(dc,x,y,opt|ETO_GLYPH_INDEX,rc,(LPCWSTR)gl,k,dx?adv:0);
}


/* ------------------------------------------------------------ fix: PeekMessage(PM_NOREMOVE) -> PumpMessage() race
   Stirling's replace/search loop does  if(PeekMessage(..,PM_NOREMOVE)) AfxGetApp()->PumpMessage();
   PumpMessage() calls the blocking GetMessage().  If the message that was peeked is gone by then (the progress
   dialog lives in another thread whose input queue is attached to ours), GetMessage() sleeps until some other
   message arrives and the loop appears frozen.  Here the GetMessage() that directly follows a successful
   non-removing peek never blocks: if nothing is there any more it returns a harmless WM_NULL. */
static BOOL (WINAPI *o_PeekMessageA)(LPMSG,HWND,UINT,UINT,UINT);
static BOOL (WINAPI *o_GetMessageA)(LPMSG,HWND,UINT,UINT);
static int pump_peeked; static unsigned pump_saved;
static BOOL WINAPI h_PeekMessageA(LPMSG m,HWND w,UINT a,UINT b,UINT fl){
    BOOL r=o_PeekMessageA(m,w,a,b,fl);
    if(GetCurrentThreadId()==g_mainTid) pump_peeked=(r && !(fl&PM_REMOVE));
    return r;
}
static BOOL WINAPI h_GetMessageA(LPMSG m,HWND w,UINT a,UINT b){
    if(m && pump_peeked && GetCurrentThreadId()==g_mainTid){
        pump_peeked=0;
        if(o_PeekMessageA(m,w,a,b,PM_REMOVE)) return m->message!=WM_QUIT;
        for(int i=0;i<(int)sizeof *m;i++) ((BYTE*)m)[i]=0;      /* the peeked message vanished: do not block */
        m->message=WM_NULL; pump_saved++;
        OutputDebugStringA("StirlingFix: PumpFix avoided a blocking GetMessage\n");
        return TRUE;
    }
    return o_GetMessageA(m,w,a,b);
}


/* ------------------------------------------------------------ fix: backward search never ends (code patches, Stirling 1.31 only)
   (1) 0x41D2D5 backward pattern search.  When the search gets down to offset 0 and the first bytes of the file
       match the beginning of the pattern but not all of it, the original code computes "step back by min(shift,pos)"
       from the position *after* the partial match, lands on offset 0 again and repeats for ever
       (its end test is "pos==0", but pos has already advanced by the number of matched bytes).
       Patch: test "pos - matched == 0" instead, i.e. stop once offset 0 itself has been tried.
   (2) 0x41D6BF backward "first byte that differs" search.  The position is decremented below 0 (wraps to
       0xFFFFFFFF) and the unsigned "pos < limit" test never fires.  Patch: stop on the wrap. */
typedef struct { DWORD va; int n; const BYTE *orig,*repl; } CPATCH;
static const BYTE p1o[]={0x83,0xbd,0xf0,0xfb,0xff,0xff,0x00,0x75,0x05,0xe9,0xce,0x00,0x00,0x00};
static const BYTE p1n[]={0x8b,0x85,0xf0,0xfb,0xff,0xff,0x2b,0x85,0xec,0xfb,0xff,0xff,0x74,0x5e};   /* mov eax,[pos]; sub eax,[matched]; je ret0 */
static const BYTE p2o[]={0x8b,0x95,0xf0,0xfb,0xff,0xff,0x89,0x95,0xc8,0xfb,0xff,0xff,0xeb,0x53};
static const BYTE p2n[]={0x89,0x8d,0xc8,0xfb,0xff,0xff,0xeb,0x59,0xe9,0x6b,0x00,0x00,0x00,0x90};   /* same clamp in 8 bytes + "jmp return-0" stub */
static const BYTE p3o[]={0x8b,0x4d,0xf8,0x83,0xe9,0x01,0x89,0x4d,0xf8,0xeb,0xb9};
static const BYTE p3n[]={0x83,0x6d,0xf8,0x01,0x72,0x05,0xeb,0xbc,0x90,0x90,0x90};                  /* sub [pos],1; jb ret0; jmp loop */
static const CPATCH g_patches[]={ {0x41d476,14,p1o,p1n},{0x41d4da,14,p2o,p2n},{0x41d749,11,p3o,p3n} };

/* fix: "copy as text" from the ASCII pane uses an uninitialised length (code patches, Stirling 1.31 only)
   0x45FECB converts the selected bytes to text and returns the text length, which the copy routine (0x45C53F)
   passes to GlobalAlloc()/memcpy().  Only the Shift-JIS, EUC/JIS and Unicode cases set the return value;
   the ASCII case and the two table-filtered cases (jump-table entries 0, 4, 5) return whatever was left on
   the stack.  A large value makes memcpy() run off the end of the string (or GlobalAlloc() fail and memcpy()
   write to NULL) and Stirling crashes.
   (1) set the return value to the input length on entry (those three cases emit exactly one character per byte);
       the other cases overwrite it as before.
   (2) the Unicode case treats a WideCharToMultiByte() result of exactly 1113 (the numeric value of
       ERROR_NO_UNICODE_TRANSLATION) as an error and returns -1, which then crashes the same way.  Remove that test. */
static const BYTE p4o[]={0x8b,0x45,0x08,0x89,0x45,0xdc,0x83,0x7d,0xdc,0x05,0x0f,0x87,0xe9,0x01,0x00,0x00,0x8b,0x4d,0xdc,0xff,0x24,0x8d,0xde,0x00,0x46,0x00};
static const BYTE p4n[]={0x8b,0x45,0x10,0x89,0x45,0xf4,0x8b,0x4d,0x08,0x83,0xf9,0x05,0x0f,0x87,0xe7,0x01,0x00,0x00,0xff,0x24,0x8d,0xde,0x00,0x46,0x00,0x90};
static const BYTE p5o[]={0x75,0x09};
static const BYTE p5n[]={0xeb,0x09};
static const CPATCH g_patches2[]={ {0x45fedc,26,p4o,p4n},{0x46000f,2,p5o,p5n} };

static int apply_patches(const CPATCH *pt,int n){      /* all or nothing; only when every original byte matches */
    BYTE *b=(BYTE*)g_exe; int i; DWORD o[8];
    if((DWORD)(ULONG_PTR)b!=0x400000 || n>8) return 0;
    IMAGE_NT_HEADERS *nt=(IMAGE_NT_HEADERS*)(b+((IMAGE_DOS_HEADER*)b)->e_lfanew);
    for(i=0;i<n;i++) if(pt[i].va+pt[i].n > 0x400000+nt->OptionalHeader.SizeOfImage || !bytes_eq((void*)(ULONG_PTR)pt[i].va,pt[i].orig,pt[i].n)) return 0;
    for(i=0;i<n;i++) if(!VirtualProtect((void*)(ULONG_PTR)pt[i].va,pt[i].n,PAGE_EXECUTE_READWRITE,&o[i])){
        while(i-->0) VirtualProtect((void*)(ULONG_PTR)pt[i].va,pt[i].n,o[i],&o[i]); return 0; }
    for(i=0;i<n;i++){ BYTE *d=(BYTE*)(ULONG_PTR)pt[i].va; for(int k=0;k<pt[i].n;k++) d[k]=pt[i].repl[k]; }
    for(i=0;i<n;i++){ VirtualProtect((void*)(ULONG_PTR)pt[i].va,pt[i].n,o[i],&o[i]); FlushInstructionCache(GetCurrentProcess(),(void*)(ULONG_PTR)pt[i].va,pt[i].n); }
    return 1;
}


/* ============================================================ UTF-8 character set (replaces Stirling's "EBCDIC", mode 4)
   Stirling keeps everything that depends on the character set in per-mode routines, so mode 4 is re-pointed:
     - ASCII pane line drawing : function pointer written at 0x45B2CE (view+0x344)        -> u8_draw
     - bytes -> text (copy etc.): jump table entry 4 of 0x45FECB (table at 0x4600DE)        -> u8_copy_case
     - text -> bytes (search)  : jump table entry 4 of 0x4600F6 (table at 0x460269)        -> u8_search_case
     - typed character -> bytes: jump table entry 4 of 0x445EF5 (table at 0x446155)        -> u8_input_case
     - print / text dump       : their EBCDIC filter call is replaced by an ASCII-only filter (0x444655, 0x45E841)
     - the name "EBCDIC" in the resources (menus, dialogs, string table) is overwritten with "UTF-8" */
#define THISCALL __attribute__((thiscall))
typedef int  (THISCALL *RD_NEXT)(void *rd,BYTE *out);          /* 0x41BBB8  sequential reader: 0 at end of data */
typedef HDC  (THISCALL *CDC_HDC)(void *cdc);                     /* 0x405110 */
typedef void (THISCALL *CSTR_ADDCH)(void *cstr,char c);          /* 0x47CA2B  CString::operator+=(char) */
typedef void (THISCALL *DRAW_FN)(void *view,void *cdc,void *rd,int first,int end,char *buf,int *dx);
void u8_copy_case(void); void u8_search_case(void); void u8_input_case(void);

/* decode one UTF-8 sequence; returns its length (1..4) or 0 when p[0..n) does not start with a valid one */
static int u8_dec(const BYTE *p,int n,unsigned *cp){
    unsigned c=p[0];
    if(c<0x80){ *cp=c; return 1; }
    int len; unsigned min;
    if(c>=0xC2 && c<=0xDF){ len=2; min=0x80; c&=0x1F; }
    else if(c>=0xE0 && c<=0xEF){ len=3; min=0x800; c&=0x0F; }
    else if(c>=0xF0 && c<=0xF4){ len=4; min=0x10000; c&=0x07; }
    else return 0;
    if(n<len) return 0;
    for(int i=1;i<len;i++){ if((p[i]&0xC0)!=0x80) return 0; c=(c<<6)|(p[i]&0x3F); }
    if(c<min || c>0x10FFFF || (c>=0xD800 && c<=0xDFFF)) return 0;
    *cp=c; return len;
}
static int u8_enc(unsigned c,BYTE *o){
    if(c<0x80){ o[0]=(BYTE)c; return 1; }
    if(c<0x800){ o[0]=0xC0|(c>>6); o[1]=0x80|(c&0x3F); return 2; }
    if(c<0x10000){ o[0]=0xE0|(c>>12); o[1]=0x80|((c>>6)&0x3F); o[2]=0x80|(c&0x3F); return 3; }
    o[0]=0xF0|(c>>18); o[1]=0x80|((c>>12)&0x3F); o[2]=0x80|((c>>6)&0x3F); o[3]=0x80|(c&0x3F); return 4;
}
#define U_WIDE 0x8000
/* atlas slot for a BMP character (bit 15 = glyph is two cells wide) */
static WORD atlas_addW(FONTC *f,HDC dc,WCHAR wc){
    if(f->nslot>=AT_COLS*AT_ROWS) return G_MISSING;
    int slot=f->nslot++, sx=(slot%AT_COLS)*2*f->cw, sy=(slot/AT_COLS)*f->ch;
    RECT r={sx,sy,sx+2*f->cw,sy+f->ch};
    HFONT hf=(HFONT)GetCurrentObject(dc,OBJ_FONT), of=(HFONT)SelectObject(f->adc,hf);
    SetTextColor(f->adc,0); SetBkColor(f->adc,0xFFFFFF); SetBkMode(f->adc,OPAQUE);
    int done=0,wpx=0; INT cwid=0;
    if(f->tt){ WORD g=glyph_of(f->adc,wc); if(g==G_MISSING){ g=f->gMid; wc=0x30FB; }
        done=ExtTextOutW(f->adc,sx,sy,ETO_OPAQUE|ETO_CLIPPED|ETO_GLYPH_INDEX,&r,(LPCWSTR)&g,1,0); }
    if(!done) ExtTextOutW(f->adc,sx,sy,ETO_OPAQUE|ETO_CLIPPED,&r,&wc,1,0);
    if(GetCharWidth32W(f->adc,wc,wc,&cwid)) wpx=cwid;
    else { SIZE z; if(GetTextExtentPoint32W(f->adc,&wc,1,&z)) wpx=z.cx; }
    SelectObject(f->adc,of);
    return (WORD)(slot | (wpx>f->cw+f->cw/2 ? U_WIDE : 0));
}
static int u8_lineN;                 /* bytes per line of the draw in progress */
/* draw one ASCII-pane line.  b[0..m) are this line's bytes, la[0..nla) the bytes that follow it,
   skip = leading bytes that belong to a character started on the previous line.  Returns the skip for the next line. */
static int u8_line(HDC dc,FONTC *f,int x,int y,const BYTE *b,int m,const BYTE *la,int nla,int skip,const int *dx){
    static BYTE t[256+4]; int i,k,cnt=0,next=0;      /* main thread only, never re-entered */
    static int xoff[257]; static WORD sl[256]; static int xo[256],wd[256]; static WCHAR ws[256]; static INT wdx[256];
    for(i=0;i<m;i++) t[i]=b[i];
    for(k=0;k<nla && k<3;k++) t[m+k]=la[k];
    int avail=m+k;
    xoff[0]=0; for(i=0;i<m;i++) xoff[i+1]=xoff[i]+(dx?dx[i]:(f?f->cw:8));
    int atlas=(f && f->mode==3 && f->tblU);
    for(i=skip<m?skip:m;i<m;){
        unsigned cp; int len=u8_dec(t+i,avail-i,&cp);
        if(len==0 || cp<0x20 || cp==0x7F){ cp='.'; len=1; }
        WCHAR wc=cp>0xFFFF?0x3013:(WCHAR)cp;                    /* outside the BMP: geta mark */
        if(atlas){
            WORD g;
            if(cp<0x80){ g=f->tbl[cp]; if(g==G_UNKNOWN){ char ch=(char)cp; g=atlas_add(f,dc,&ch,1); if(g!=G_MISSING) f->tbl[cp]=g; } wd[cnt]=f->cw; }
            else { g=f->tblU[wc]; if(g==G_UNKNOWN){ g=atlas_addW(f,dc,wc); if(g!=G_MISSING) f->tblU[wc]=g; } wd[cnt]=(g&U_WIDE)?2*f->cw:f->cw; g&=~U_WIDE; }
            if(g==G_MISSING){ atlas=0; i=skip<m?skip:m; cnt=0; continue; }      /* atlas full: redo this line through GDI */
            sl[cnt]=g; xo[cnt]=xoff[i];
        }
        ws[cnt]=wc; wdx[cnt]=xoff[(i+len<m)?i+len:m]-xoff[i];
        cnt++;
        if(i+len>m) next=i+len-m;
        i+=len;
    }
    int w=xoff[m];
    if(atlas){
        if(cnt && xo[cnt-1]+wd[cnt-1]>w) w=xo[cnt-1]+wd[cnt-1];
        if(w>0 && w<=LINE_W){
            PatBlt(g_lineDC,0,0,w,f->ch,WHITENESS);
            for(k=0;k<cnt;k++) BitBlt(g_lineDC,xo[k],0,wd[k],f->ch,f->adc,(sl[k]%AT_COLS)*2*f->cw,(sl[k]/AT_COLS)*f->ch,SRCCOPY);
            line_blit(dc,f,x,y,0,0,w);
            return next;
        }
    }
    /* no atlas (antialiased font): blank the line with spaces, then place the characters with explicit advances */
    { static char sp[256]; for(i=0;i<m;i++) sp[i]=' '; if(m) o_ExtTextOutA(dc,x,y,0,0,sp,m,dx); }
    int first=skip<m?skip:m;
    if(cnt) ExtTextOutW(dc,x+xoff[first],y,0,0,ws,cnt,wdx);
    return next;
}
static void THISCALL u8_draw(void *view,void *cdc,void *rd,int first,int end,char *buf,int *dx){
    BYTE *v=(BYTE*)view;
    int N=*(int*)(*(BYTE**)(v+0x248)+0xa0);
    if(N<1 || N>256 || !rd){ ((DRAW_FN)0x442551)(view,cdc,rd,first,end,buf,dx); return; }
    HDC dc=((CDC_HDC)0x405110)(cdc);
    int lineH=*(int*)(v+0xac), top=*(int*)(v+0xf4), x=*(int*)(v+0xf0);
    FONTC *f=g_atlas?font_cache(dc):0;
    static BYTE A[256],B[256]; BYTE *cur=A,*nxt=B,la[3]; int m=0,nm=0,k,skip=0,line;
    RD_NEXT rdnext=(RD_NEXT)0x41bbb8;
    u8_lineN=N;
    while(m<N && rdnext(rd,&cur[m])) m++;
    /* bytes at the very start that continue a character from the line above (not visible to this call) stay blank */
    while(skip<3 && skip<m && (cur[skip]&0xC0)==0x80) skip++;
    for(line=first;line<end && m>0;line++){
        int nla=0; nm=0;
        if(m==N){
            if(line+1<end){ nm=0; while(nm<N && rdnext(rd,&nxt[nm])) nm++; for(k=0;k<3 && k<nm;k++) la[nla++]=nxt[k]; }
            else { for(k=0;k<3 && rdnext(rd,&la[k]);k++) nla++; }               /* peek past the last line */
        }
        skip=u8_line(dc,f,x,top+line*lineH,cur,m,la,nla,skip,dx);
        if(m<N) break;
        { BYTE *t=cur; cur=nxt; nxt=t; } m=nm;
    }
}
/* bytes -> text for copy / info display: result is ANSI (code page 932 on Japanese Windows) appended to a CString */
int __cdecl u8_copy_c(const BYTE *p,int n,void *cstr){
    CSTR_ADDCH add=(CSTR_ADDCH)0x47ca2b; int out=0,i;
    for(i=0;i<n;){
        unsigned cp; int len=u8_dec(p+i,n-i,&cp); char mb[8]; int k,nmb=0;
        if(len==0 || cp<0x20 || cp==0x7F){ mb[0]='.'; nmb=1; len=len?len:1; }
        else if(cp<0x80){ mb[0]=(char)cp; nmb=1; }
        else { WCHAR w[2]; int nw=1; if(cp>0xFFFF){ cp-=0x10000; w[0]=0xD800|(cp>>10); w[1]=0xDC00|(cp&0x3FF); nw=2; } else w[0]=(WCHAR)cp;
            nmb=WideCharToMultiByte(CP_ACP,0,w,nw,mb,sizeof mb,0,0); if(nmb<=0){ mb[0]='?'; nmb=1; } }
        for(k=0;k<nmb;k++){ add(cstr,mb[k]); out++; }
        i+=len;
    }
    return out;
}
/* text (ANSI) -> bytes for search / replace */
int __cdecl u8_search_c(const char *src,int n,BYTE *dst,int max){
    static WCHAR w[4096]; if(n<=0 || max<=0) return 0;
    int nw=MultiByteToWideChar(CP_ACP,0,src,n,w,4096); if(nw<=0) return 0;
    int r=WideCharToMultiByte(CP_UTF8,0,w,nw,(char*)dst,max,0,0);
    while(r<=0 && nw>0){ nw--; r=WideCharToMultiByte(CP_UTF8,0,w,nw,(char*)dst,max,0,0); }     /* does not fit: drop characters from the end */
    return r>0?r:0;
}
/* typed character -> bytes.  *pc is the character as Stirling collected it (0..0xFF, or lead<<8|trail).
   The caller can store at most two bytes; *out receives them (count 2: first<<8|second, count 1: the byte). */
int __cdecl u8_input_c(const DWORD *pc,DWORD *out){
    DWORD c=*pc; char mb[2]; int nmb; WCHAR w[2]; BYTE u[8];
    if((c>>24)==0x7F){ *out=c&0xFFFF; return 2; }          /* two raw bytes from u8_inputchar: first<<8|second */
    if((c>>24)==0x7E){ *out=c&0xFF; return 1; }            /* one raw byte from u8_inputchar */
    if(c<0x80){ *out=c; return 1; }
    if(c<0x100){ mb[0]=(char)c; nmb=1; } else { mb[0]=(char)(c>>8); mb[1]=(char)c; nmb=2; }
    if(MultiByteToWideChar(CP_ACP,0,mb,nmb,w,2)==1){ int n=u8_enc(w[0],u);
        if(n==1){ *out=u[0]; return 1; }
        if(n==2){ *out=((DWORD)u[0]<<8)|u[1]; return 2; } }
    MessageBeep(0); *out='?'; return 1;          /* not convertible (3-byte and longer characters are split up by u8_inputchar before they get here) */
}
static int __cdecl u8_ascii_filter(BYTE *p){ return *p>=0x20 && *p<0x7F; }


/* typed characters that need three or four UTF-8 bytes.
   Stirling's character input (0x445BAC) carries at most two bytes per call, so the character is fed to it in
   pieces: the original routine is called once per piece with a marker value that u8_input_c turns back into raw bytes. */
typedef void (THISCALL *INPUT_FN)(void *view,UINT ch,UINT rep,UINT flags);
typedef void*(THISCALL *GETDOC_FN)(void *view);
static BYTE g_inTramp[16];
static void THISCALL u8_inputchar(void *view,UINT ch,UINT rep,UINT flags){
    INPUT_FN orig=(INPUT_FN)(void*)g_inTramp;
    if(ch>=0x80 && ch<0x10000 && *(int*)((BYTE*)view+0x11c)!=0){
        void *doc=((GETDOC_FN)0x405c80)(view);
        if(doc && *(int*)((BYTE*)doc+0x744)==4){
            char mb[2]; int nmb; WCHAR w[2]; BYTE u[8];
            if(ch<0x100){ mb[0]=(char)ch; nmb=1; } else { mb[0]=(char)(ch>>8); mb[1]=(char)ch; nmb=2; }
            if(MultiByteToWideChar(CP_ACP,MB_ERR_INVALID_CHARS,mb,nmb,w,2)==1){
                int n=u8_enc(w[0],u);
                if(n==2){ orig(view,0x7F000000|((UINT)u[0]<<8)|u[1],rep,flags); return; }
                if(n==3){ orig(view,0x7F000000|((UINT)u[0]<<8)|u[1],rep,flags); orig(view,0x7E000000|u[2],rep,flags); return; }
            }
        }
    }
    orig(view,ch,rep,flags);
}

/* text dump: one line of the character column (replaces 0x45E7F1 for mode 4).
   Reads up to n bytes and writes exactly one output byte per input byte (ANSI text, padded with spaces) so the
   columns stay aligned.  A character that straddles two lines is written on the line that holds at least two of
   its bytes, so a full-width character always has the two columns it needs. */
typedef int (THISCALL *DUMP_FN)(void *self,void *rd,char *buf,int n);
static int THISCALL u8_dump(void *self,void *rd,char *buf,int n){
    static DWORD *lastRd; static DWORD lastSt[4]; static BYTE tail[3]; static int ntail;
    static BYTE t[3+256+3];
    DWORD *r=(DWORD*)rd; RD_NEXT rdnext=(RD_NEXT)0x41bbb8;
    if(n<1 || n>256 || !rd) return ((DUMP_FN)0x45e7f1)(self,rd,buf,n);
    int pre=0,m=0,nla=0,i,k,eof=0;
    if(r==lastRd && r[0]==lastSt[0] && r[1]==lastSt[1] && r[2]==lastSt[2] && r[3]==lastSt[3]){ pre=ntail; for(i=0;i<pre;i++) t[i]=tail[i]; }
    while(m<n){ if(!rdnext(rd,&t[pre+m])){ eof=1; break; } m++; }
    if(m==n){ DWORD sv[4]; for(i=0;i<4;i++) sv[i]=r[i];                       /* look ahead without consuming */
        while(nla<3 && rdnext(rd,&t[pre+m+nla])) nla++;
        for(i=0;i<4;i++) r[i]=sv[i]; }
    int total=pre+m+nla, pos=pre, lead=0;
    /* a character begun on the previous line? */
    if(pre){ unsigned cp; for(k=0;k<pre;k++){ int len=u8_dec(t+k,total-k,&cp);
            if(len>pre-k){ int h=pre-k;                                         /* h bytes above, len-h bytes here */
                char mb[4]; WCHAR w=(WCHAR)(cp>0xFFFF?0x3013:cp); int nmb=WideCharToMultiByte(CP_ACP,0,&w,1,mb,4,0,0); if(nmb<1||nmb>2){ mb[0]='.'; nmb=1; }
                int cells=len-h; if(cells>m) cells=m;
                if(h==1 && len>=3 && nmb<=cells){ for(i=0;i<nmb;i++) buf[i]=mb[i]; for(;i<cells;i++) buf[i]=' '; }
                else for(i=0;i<cells;i++) buf[i]=' ';
                lead=cells; break; }
            if(len>0) k+=len-1; } }
    else { while(lead<3 && lead<m && (t[lead]&0xC0)==0x80){ buf[lead]=' '; lead++; } }          /* previous line unknown */
    for(i=lead;i<m;){
        unsigned cp; int len=u8_dec(t+pos+i,total-pos-i,&cp); char mb[4]; int nmb=1;
        if(len==0 || cp<0x20 || cp==0x7F){ mb[0]='.'; len=1; }
        else if(cp<0x80) mb[0]=(char)cp;
        else { WCHAR w=(WCHAR)(cp>0xFFFF?0x3013:cp); nmb=WideCharToMultiByte(CP_ACP,0,&w,1,mb,4,0,0); if(nmb<1||nmb>2){ mb[0]='?'; nmb=1; } }
        int cells=len; if(i+len>m) cells=m-i;                                   /* straddles into the next line */
        if(cells<len && !(cells>=2 || (len==2 && nmb==1))){ for(k=0;k<cells;k++) buf[i+k]=' '; }     /* shown on the next line */
        else { if(nmb>cells){ mb[0]='.'; nmb=1; } for(k=0;k<nmb;k++) buf[i+k]=mb[k]; for(;k<cells;k++) buf[i+k]=' '; }
        i+=cells;
    }
    if(eof && m>0) buf[m+1]=0;                                                  /* as the original does */
    lastRd=r; for(i=0;i<4;i++) lastSt[i]=r[i];
    ntail=m<3?m:3; for(i=0;i<ntail;i++) tail[i]=t[pre+m-ntail+i];
    return m+1;
}

static const BYTE u8o_draw[]={0xc7,0x81,0x44,0x03,0x00,0x00,0x51,0x25,0x44,0x00};
static const BYTE u8o_call1[]={0xe8,0x46,0xcb,0xfc,0xff};
static const BYTE u8o_call2[]={0xe8,0x5a,0x29,0xfb,0xff};
static const BYTE u8o_t1[]={0x45,0x00,0x46,0x00};
static const BYTE u8o_t2[]={0xaa,0x01,0x46,0x00};
static const BYTE u8o_t3[]={0x35,0x60,0x44,0x00};
static const BYTE u8o_in[]={0x55,0x8b,0xec,0x83,0xec,0x3c};
static const BYTE u8o_dump[]={0xc7,0x45,0x8c,0xf1,0xe7,0x45,0x00};
static void put32(BYTE *d,DWORD v){ d[0]=(BYTE)v; d[1]=(BYTE)(v>>8); d[2]=(BYTE)(v>>16); d[3]=(BYTE)(v>>24); }
static int utf8_install(void){
    static BYTE r_draw[10],r_c1[5],r_c2[5],r_t1[4],r_t2[4],r_t3[4],r_in[6],r_dump[7];
    int i; for(i=0;i<6;i++) r_draw[i]=u8o_draw[i];
    put32(r_draw+6,(DWORD)(ULONG_PTR)u8_draw);
    r_c1[0]=0xe8; put32(r_c1+1,(DWORD)(ULONG_PTR)u8_ascii_filter-(0x444655+5));
    r_c2[0]=0xe8; put32(r_c2+1,(DWORD)(ULONG_PTR)u8_ascii_filter-(0x45e841+5));
    put32(r_t1,(DWORD)(ULONG_PTR)u8_copy_case); put32(r_t2,(DWORD)(ULONG_PTR)u8_search_case); put32(r_t3,(DWORD)(ULONG_PTR)u8_input_case);
    /* trampoline = the six bytes overwritten at 0x445BAC + jmp back */
    { DWORD o; for(i=0;i<6;i++) g_inTramp[i]=u8o_in[i]; g_inTramp[6]=0xe9; put32(g_inTramp+7,0x445bb2-((DWORD)(ULONG_PTR)g_inTramp+11));
      if(!VirtualProtect(g_inTramp,sizeof g_inTramp,PAGE_EXECUTE_READWRITE,&o)) return 0; }
    r_in[0]=0xe9; put32(r_in+1,(DWORD)(ULONG_PTR)u8_inputchar-(0x445bac+5)); r_in[5]=0x90;
    r_dump[0]=0xc7; r_dump[1]=0x45; r_dump[2]=0x8c; put32(r_dump+3,(DWORD)(ULONG_PTR)u8_dump);
    CPATCH pt[8]={ {0x445bac,6,u8o_in,r_in},{0x45d510,7,u8o_dump,r_dump},{0x45b2ce,10,u8o_draw,r_draw},{0x444655,5,u8o_call1,r_c1},{0x45e841,5,u8o_call2,r_c2},
                   {0x4600ee,4,u8o_t1,r_t1},{0x460279,4,u8o_t2,r_t2},{0x446165,4,u8o_t3,r_t3} };
    if(!apply_patches(pt,8)) return 0;
    /* rename "EBCDIC" in the resources */
    BYTE *b=(BYTE*)g_exe; IMAGE_NT_HEADERS *nt=(IMAGE_NT_HEADERS*)(b+((IMAGE_DOS_HEADER*)b)->e_lfanew);
    IMAGE_SECTION_HEADER *sh=IMAGE_FIRST_SECTION(nt);
    for(i=0;i<nt->FileHeader.NumberOfSections;i++,sh++) if(bytes_eq(sh->Name,".rsrc",6)){
        BYTE *p=b+sh->VirtualAddress; DWORD n=sh->Misc.VirtualSize,o,j;
        static const BYTE wo[]={'E',0,'B',0,'C',0,'D',0,'I',0,'C',0}, wn[]={'U',0,'T',0,'F',0,'-',0,'8',0,' ',0};
        static const BYTE ao[]={'E','B','C','D','I','C',0}, an[]={'U','T','F','-','8',0,0};
        if(n<16 || !VirtualProtect(p,n,PAGE_READWRITE,&o)) break;
        for(j=0;j+12<=n;j++){
            if(bytes_eq(p+j,wo,12)){ for(int k=0;k<12;k++) p[j+k]=wn[k]; j+=11; }
            else if(bytes_eq(p+j,ao,7)){ for(int k=0;k<7;k++) p[j+k]=an[k]; j+=6; }
        }
        VirtualProtect(p,n,o,&o);
    }
    return 1;
}

/* ------------------------------------------------------------ bench */
static LPSTR (WINAPI *o_GetCommandLineA)(void);
static char g_cmd[1024], g_benchfile[MAX_PATH];
static LPSTR WINAPI h_GetCommandLineA(void){ return g_cmd; }

static HOOK g_hooks[]={
    {"IMM32.dll","ImmGetContext",h_ImmGetContext,(void**)&o_ImmGetContext,F_IME},
    {"IMM32.dll","ImmSetCompositionWindow",h_ImmSetCompositionWindow,(void**)&o_ImmSetCompositionWindow,F_IME},
    {"IMM32.dll","ImmReleaseContext",h_ImmReleaseContext,(void**)&o_ImmReleaseContext,F_IME},
    {"USER32.dll","DefWindowProcA",h_DefWindowProcA,(void**)&o_DefWindowProcA,F_IME},
    {"USER32.dll","CallWindowProcA",h_CallWindowProcA,(void**)&o_CallWindowProcA,F_IME},
    {"USER32.dll","CreateCaret",h_CreateCaret,(void**)&o_CreateCaret,F_CARET},
    {"USER32.dll","DestroyCaret",h_DestroyCaret,(void**)&o_DestroyCaret,F_CARET},
    {"USER32.dll","ShowCaret",h_ShowCaret,(void**)&o_ShowCaret,F_CARET},
    {"USER32.dll","HideCaret",h_HideCaret,(void**)&o_HideCaret,F_CARET},
    {"USER32.dll","SetScrollInfo",h_SetScrollInfo,(void**)&o_SetScrollInfo,F_SINFO},
    {"USER32.dll","BeginPaint",h_BeginPaint,(void**)&o_BeginPaint,F_DBUF},
    {"USER32.dll","EndPaint",h_EndPaint,(void**)&o_EndPaint,F_DBUF},
    {"GDI32.dll","ExtTextOutA",h_ExtTextOutA,(void**)&o_ExtTextOutA,F_TEXT},
    {"USER32.dll","PeekMessageA",h_PeekMessageA,(void**)&o_PeekMessageA,F_PUMP},
    {"USER32.dll","GetMessageA",h_GetMessageA,(void**)&o_GetMessageA,F_PUMP},
    {"USER32.dll","UpdateWindow",h_UpdateWindow,(void**)&o_UpdateWindow,F_COAL},
    {"KERNEL32.dll","GetCommandLineA",h_GetCommandLineA,(void**)&o_GetCommandLineA,F_ALWAYS},
};
#define NHOOKS (sizeof g_hooks/sizeof g_hooks[0])

static void cb_find(const char *dll,const char *name,void **iat,void *ctx){
    for(unsigned i=0;i<NHOOKS;i++) if(!g_hooks[i].iat && !lstrcmpiA(dll,g_hooks[i].dll) && !lstrcmpA(name,g_hooks[i].name)){
        g_hooks[i].iat=iat; g_hooks[i].orig=*iat; *g_hooks[i].porig=*iat; g_hooks[i].slot=-1;
    }
}
static BYTE *g_stubs;
static void cb_prof(const char *dll,const char *name,void **iat,void *ctx){
    if(lstrcmpiA(dll,"USER32.dll") && lstrcmpiA(dll,"GDI32.dll") && lstrcmpiA(dll,"IMM32.dll")) return;
    if(g_nslots>=MAXSLOT) return;
    int i=g_nslots++; SLOT *s=&g_slots[i]; s->dll=dll; s->name=name; s->orig=s->target=*iat; s->iat=iat;
    for(unsigned k=0;k<NHOOKS;k++) if(g_hooks[k].iat==iat) g_hooks[k].slot=i;
    BYTE *p=g_stubs+i*16; p[0]=0x68; *(DWORD*)(p+1)=i; p[5]=0xE9; *(DWORD*)(p+6)=(DWORD)((BYTE*)prof_common-(p+10));
    iat_write(iat,p);
}
static void apply_cfg(unsigned cfg){
    g_cfg=cfg;
    if(ime_has_pending) ime_flush();
    for(unsigned i=0;i<NHOOKS;i++){ HOOK *h=&g_hooks[i]; if(!h->iat || !h->hook) continue;
        int on=(h->flag&F_ALWAYS)? g_bench : (cfg&h->flag)!=0;
        void *t=on?h->hook:h->orig;
        if(h->slot>=0) g_slots[h->slot].target=t; else iat_write(h->iat,t);
    }
    car_valid=0; ime_has_applied=0; ime_last_hwnd=0; ime_last_imc=0;
}

/* bench state machine */
typedef struct { const char *name; UINT msg; WPARAM wp; LPARAM lp; int steps; int prep; } SCEN;
static SCEN g_scen[]={
    {"PageDown key",  WM_KEYDOWN, VK_NEXT, 0x01510001, 30, 0},
    {"wheel(-120)",   WM_MOUSEWHEEL, (WPARAM)(0xFF88<<16), 0, 40, 0},
    {"vscroll line",  WM_VSCROLL, SB_LINEDOWN, 0, 40, 0},
    {"Down key",      WM_KEYDOWN, VK_DOWN, 0x01500001, 50, 40},
};
#define NSCEN (sizeof g_scen/sizeof g_scen[0])
static struct { const char *name; unsigned cfg; } g_cfgs[]={
    {"0:none",0},{"1:text",F_TEXT},{"2:text+ime+caret+sinfo",F_IME|F_CARET|F_SINFO|F_TEXT},{"3:all+dbuf",F_IME|F_CARET|F_SINFO|F_TEXT|F_DBUF},{"4:none again",0},
};
#define NCFG (sizeof g_cfgs/sizeof g_cfgs[0])
static int b_ticks,b_cfg,b_scen,b_step,b_state; static HWND b_view,b_main; static LONGLONG b_t0;

static BOOL CALLBACK enum_main(HWND w,LPARAM lp){ DWORD pid; GetWindowThreadProcessId(w,&pid);
    if(pid==GetCurrentProcessId() && IsWindowVisible(w) && !GetWindow(w,GW_OWNER)){ char c[64]; GetClassNameA(w,c,64); if(c[0]!='#'){ b_main=w; return FALSE; } } return TRUE; }

static void reset_stats(void){ for(int i=0;i<g_nslots;i++){ g_slots[i].cnt=0; g_slots[i].incl=g_slots[i].excl=g_slots[i].mx=0; } }
static void dump_stats(void){
    LONGLONG wall=now()-b_t0, blocked=0; int dmax=0;
    for(int i=0;i<g_nslots;i++){ SLOT *s=&g_slots[i];
        if(!lstrcmpA(s->name,"GetMessageA")||!lstrcmpA(s->name,"WaitMessage")) blocked+=s->excl;
        if(!lstrcmpA(s->name,"DispatchMessageA")) dmax=us(s->mx); }
    SCEN *sc=&g_scen[b_scen]; int busy=us(wall-blocked);
    logf("\r\n[cfg %s] %-14s steps=%d busy=%d us  => %d us/step   (wall %d ms, DispatchMessage max %d us, GDI objs %d, USER objs %d)\r\n",
         g_cfgs[b_cfg].name,sc->name,sc->steps,busy,busy/sc->steps,us(wall)/1000,dmax,
         (int)GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS),(int)GetGuiResources(GetCurrentProcess(),GR_USEROBJECTS));
    static char used[MAXSLOT]; for(int i=0;i<g_nslots;i++) used[i]=0;
    for(int k=0;k<14;k++){ int best=-1; for(int i=0;i<g_nslots;i++){ SLOT *s=&g_slots[i];
            if(used[i]||!s->cnt||!lstrcmpA(s->name,"GetMessageA")) continue; if(best<0||s->excl>g_slots[best].excl) best=i; }
        if(best<0) break; used[best]=1; SLOT *s=&g_slots[best];
        logf("    %-26s n=%-6u excl=%7d us  incl=%7d us  max=%6d us\r\n",s->name,s->cnt,us(s->excl),us(s->incl),us(s->mx)); }
}
static void post_step(SCEN *sc){
    LPARAM lp=sc->lp;
    if(sc->msg==WM_MOUSEWHEEL){ RECT r; GetWindowRect(b_view,&r); lp=MAKELPARAM((r.left+r.right)/2,(r.top+r.bottom)/2); }
    PostMessageA(b_view,sc->msg,sc->wp,lp);
}
static VOID CALLBACK bench_timer(HWND w,UINT m,UINT_PTR id,DWORD t){
    b_ticks++;
    if(b_state==0){
        if(b_ticks<120) return;
        EnumWindows(enum_main,0);
        GUITHREADINFO g; g.cbSize=sizeof g; GetGUIThreadInfo(GetCurrentThreadId(),&g);
        b_view=g.hwndFocus?g.hwndFocus:GetFocus();
        char c[80]="",tt[200]=""; if(b_view) GetClassNameA(b_view,c,80); if(b_main) GetWindowTextA(b_main,tt,200);
        RECT r={0}; if(b_view) GetClientRect(b_view,&r);
        logf("main=%08x \"%s\" view=%08x class=%s client=%dx%d style=%08x foreground=%d\r\n",(unsigned)b_main,tt,(unsigned)b_view,c,r.right,r.bottom,
             b_view?GetWindowLongA(b_view,GWL_STYLE):0, GetForegroundWindow()==b_main);
        if(!b_view){ logs("no focused view; abort\r\n"); b_state=9; return; }
        b_cfg=0; b_scen=0; b_step=-1; b_state=1; apply_cfg(g_cfgs[0].cfg); return;
    }
    if(b_state==1){
        SCEN *sc=&g_scen[b_scen];
        if(b_step<0){ /* prep */
            if(b_step==-1){ for(int i=0;i<sc->prep;i++) post_step(sc); }
            if(--b_step<-12){ b_step=0; reset_stats(); b_t0=now(); post_step(sc); b_step=1; }
            return;
        }
        if(b_step<sc->steps){ post_step(sc); b_step++; return; }
        dump_stats();
        b_step=-1;
        if(++b_scen>=(int)NSCEN){ b_scen=0; if(++b_cfg>=(int)NCFG){ b_state=9; return; } apply_cfg(g_cfgs[b_cfg].cfg); }
        return;
    }
    if(b_state==9){
        logs("\r\ndone\r\n"); CloseHandle(g_log); g_log=INVALID_HANDLE_VALUE; b_state=10;
        KillTimer(NULL,id); if(b_main) PostMessageA(b_main,WM_CLOSE,0,0);
    }
}

static void bench_init(void){
    char p[MAX_PATH]; lstrcpyA(p,g_dir); lstrcatA(p,"StirlingFix_bench.log");
    g_log=CreateFileA(p,GENERIC_WRITE,FILE_SHARE_READ,0,CREATE_ALWAYS,0,0);
    if(g_log==INVALID_HANDLE_VALUE){ GetTempPathA(MAX_PATH,p); lstrcatA(p,"StirlingFix_bench.log"); g_log=CreateFileA(p,GENERIC_WRITE,FILE_SHARE_READ,0,CREATE_ALWAYS,0,0); }
    /* environment */
    typedef LONG (WINAPI *RGV)(OSVERSIONINFOW*); OSVERSIONINFOW v; v.dwOSVersionInfoSize=sizeof v;
    RGV rgv=(RGV)GetProcAddress(GetModuleHandleA("ntdll.dll"),"RtlGetVersion"); if(rgv) rgv(&v);
    HDC dc=GetDC(0); int dpi=GetDeviceCaps(dc,LOGPIXELSX), bpp=GetDeviceCaps(dc,BITSPIXEL); ReleaseDC(0,dc);
    logf("StirlingFix bench  Windows %d.%d.%d  dpi(virtual)=%d bpp=%d screen=%dx%d  hkl=%08x\r\n",v.dwMajorVersion,v.dwMinorVersion,v.dwBuildNumber,dpi,bpp,
         GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),(unsigned)GetKeyboardLayout(0));
    /* which names are missing / uncovered in the real winspool */
    int miss=0; for(int i=0;i<g_exp_count;i++) if(g_exp_tbl[i]==(void*)missing_stub){ if(!miss++) logs("missing in real winspool:"); logf(" %s",g_exp_names[i]); } if(miss) logs("\r\n");
    { BYTE *b=(BYTE*)g_real; IMAGE_NT_HEADERS *nt=(IMAGE_NT_HEADERS*)(b+((IMAGE_DOS_HEADER*)b)->e_lfanew);
      IMAGE_EXPORT_DIRECTORY *e=(IMAGE_EXPORT_DIRECTORY*)(b+nt->OptionalHeader.DataDirectory[0].VirtualAddress);
      DWORD *nm=(DWORD*)(b+e->AddressOfNames); int unc=0;
      logf("real winspool: base ord=%d funcs=%d names=%d\r\n",e->Base,e->NumberOfFunctions,e->NumberOfNames);
      for(DWORD i=0;i<e->NumberOfNames;i++){ const char *n=(const char*)(b+nm[i]); int f=0;
          for(int k=0;k<g_exp_count;k++) if(!lstrcmpA(n,g_exp_names[k])){ f=1; break; }
          if(!f){ if(!unc++) logs("NOT covered by proxy:"); logf(" %s",n); } }
      if(unc) logs("\r\n"); }
    /* open a copy of the exe as the document */
    char exe[MAX_PATH]; GetModuleFileNameA(0,exe,MAX_PATH);
    GetTempPathA(MAX_PATH,g_benchfile); lstrcatA(g_benchfile,"StirlingFix_bench.bin"); CopyFileA(exe,g_benchfile,FALSE);
    SetFileAttributesA(g_benchfile,FILE_ATTRIBUTE_NORMAL);
    wsprintfA(g_cmd,"\"%s\" \"%s\"",exe,g_benchfile);
    /* profiler stubs */
    g_stubs=(BYTE*)VirtualAlloc(0,MAXSLOT*16,MEM_COMMIT|MEM_RESERVE,PAGE_EXECUTE_READWRITE);
    enum_imports(cb_prof,0);
    logf("profiling %d imports\r\n",g_nslots);
    SetTimer(NULL,0,10,bench_timer);
}

/* ------------------------------------------------------------ init */
static int ini_int(const char *k,int d){ return (int)GetPrivateProfileIntA("StirlingFix",k,d,g_ini); }

static void init(void){
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpf=f.QuadPart;
    g_mainTid=GetCurrentThreadId(); g_exe=GetModuleHandleA(0);
    char sys[MAX_PATH]; GetSystemDirectoryA(sys,MAX_PATH-16); lstrcatA(sys,"\\winspool.drv");
    g_real=LoadLibraryA(sys);
    for(int i=0;i<g_exp_count;i++){ void *p=g_real?(void*)GetProcAddress(g_real,g_exp_names[i]):0; g_exp_tbl[i]=p?p:(void*)missing_stub; }
    for(int i=0;i<g_ord_count;i++){ void *p=g_real?(void*)GetProcAddress(g_real,(LPCSTR)(ULONG_PTR)(g_ord_first+i)):0; g_ord_tbl[i]=p?p:(void*)missing_stub; }

    GetModuleFileNameA(g_self,g_dir,MAX_PATH); { char *s=g_dir+lstrlenA(g_dir); while(s>g_dir && s[-1]!='\\') s--; *s=0; }
    /* only act inside Stirling.exe */
    char exe[MAX_PATH]; GetModuleFileNameA(0,exe,MAX_PATH); { char *s=exe+lstrlenA(exe); while(s>exe && s[-1]!='\\') s--; if(lstrcmpiA(s,"Stirling.exe")) return; }
    lstrcpyA(g_ini,g_dir); lstrcatA(g_ini,"StirlingFix.ini");
    if(!ini_int("Enable",1)) return;
    enum_imports(cb_find,0);
    g_imeDelay=ini_int("ImeDelayMs",120); g_atlas=ini_int("Atlas",1); g_coalMs=ini_int("CoalesceMs",33);
    unsigned cfg=0;
    if(ini_int("Ime",DEF_IME)) cfg|=F_IME;
    if(ini_int("Caret",DEF_CARET)) cfg|=F_CARET;
    if(ini_int("ScrollInfo",DEF_SINFO)) cfg|=F_SINFO;
    if(ini_int("DoubleBuffer",DEF_DBUF)) cfg|=F_DBUF;
    if(ini_int("Coalesce",DEF_COAL)) cfg|=F_COAL;
    if(ini_int("Text",1)) cfg|=F_TEXT;
    if(ini_int("PumpFix",1)) cfg|=F_PUMP;
    if(ini_int("SearchFix",1)) apply_patches(g_patches,3);
    if(ini_int("CopyFix",1)) apply_patches(g_patches2,2);
    if(ini_int("Utf8",1)) utf8_install();
    g_bench=ini_int("Bench",0);
    if(g_bench) bench_init();
    apply_cfg(cfg);
}

BOOL WINAPI DllMain(HINSTANCE h,DWORD r,LPVOID x){
    if(r==DLL_PROCESS_ATTACH){ g_self=h; DisableThreadLibraryCalls(h); init(); }
    return TRUE;
}
