/* wgl_shim.c */
#ifdef WINE_ABI
#define WINAPI __attribute__((ms_abi))
#else
#define WINAPI
#endif
#define WGL GLX_EXPORT WINAPI
typedef int BOOL; typedef unsigned UINT; typedef void *HDC, *HGLRC; typedef void (*PROC)(void);

/* Host must provide this: HDC -> X11 client window XID */
__attribute__((weak)) unsigned long wgl_dc_to_window(HDC dc) { return (unsigned long)dc; }

typedef struct wctx { glx_ctx g; struct wctx* share; } wctx;  /* g FIRST: (glx_ctx*)w == w */
static void* wgl_cfg;
static __thread HDC wgl_cur_dc;

/* ---- debug & EGL error helpers ---- */
static int wgl_dbg(void) {
    static int v = -1;
    if (v < 0) { const char* e = getenv("WGL_DEBUG"); v = (e && e[0] != '0') || glx_debug_enabled(); }
    return v;
}
static inline int wglinfo_dbg(void) { return wgl_dbg(); }

static const char* egl_errname(int e) {
    switch (e) {
    case 0x3000: return "EGL_SUCCESS";           case 0x3001: return "EGL_NOT_INITIALIZED";
    case 0x3002: return "EGL_BAD_ACCESS";        case 0x3003: return "EGL_BAD_ALLOC";
    case 0x3004: return "EGL_BAD_ATTRIBUTE";     case 0x3005: return "EGL_BAD_CONFIG";
    case 0x3006: return "EGL_BAD_CONTEXT";       case 0x3007: return "EGL_BAD_CURRENT_SURFACE";
    case 0x3008: return "EGL_BAD_DISPLAY";       case 0x3009: return "EGL_BAD_MATCH";
    case 0x300A: return "EGL_BAD_NATIVE_PIXMAP"; case 0x300B: return "EGL_BAD_NATIVE_WINDOW";
    case 0x300C: return "EGL_BAD_PARAMETER";     case 0x300D: return "EGL_BAD_SURFACE";
    default: return "?";
    }
}
#define WLOG(...) do { if (wgl_dbg()) { fprintf(stderr, "[wgl] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define WEGL(what) do { if (wgl_dbg()) { int e_ = eglGetError(); \
    fprintf(stderr, "[wgl] %s -> %s (0x%x)\n", what, egl_errname(e_), e_); } } while (0)

/* ---- pixel format enumeration & per-DC format mapping ---- */
#define WGL_MAXFMT 64
static struct { void* cfg; int r,g,b,a,depth,stencil,samples,sbuf; } wf[WGL_MAXFMT];
static int wf_n;
static struct { HDC dc; int fmt; } wdc[64];

static int cfga(void* ed, void* c, int a) { int v = 0; eglGetConfigAttrib(ed, c, a, &v); return v; }

/* Lower score is preferred: RGBA8 D24S8 first, 565 pushed to the end */
static int wf_score_of(const typeof(wf[0])* w) {
    int s = 0;
    if (w->r < 8)       s += 100;
    if (w->a < 8)       s += 20;
    if (w->depth < 24)  s += 10;
    if (w->stencil < 8) s += 5;
    return s;
}

static int wf_is_dup(int r, int g, int b, int a, int depth, int stencil, int samples, int sbuf) {
    for (int i = 0; i < wf_n; i++) {
        if (wf[i].r == r && wf[i].g == g && wf[i].b == b && wf[i].a == a &&
            wf[i].depth == depth && wf[i].stencil == stencil &&
            wf[i].samples == samples && wf[i].sbuf == sbuf) {
            return 1;
        }
    }
    return 0;
}

static void wgl_enum(void* ed) {
    if (wf_n) return;
    void* all[128]; int n = 0;
    int msaa = getenv("WGL_MSAA") != NULL;
    int allfmt = getenv("WGL_ALLFMT") != NULL;
    if (!eglGetConfigs(ed, all, 128, &n)) return;
    for (int i = 0; i < n && wf_n < WGL_MAXFMT; i++) {
        void* c = all[i];
        if (!(cfga(ed, c, 0x3033) & 4)) continue;        /* WINDOW_BIT */
        if (!(cfga(ed, c, 0x3040) & 4)) continue;        /* ES2 */
        int r = cfga(ed,c,0x3024), g = cfga(ed,c,0x3023), b = cfga(ed,c,0x3022);
        int sb = cfga(ed, c, 0x3032);
        if (r < 5 || (sb && !msaa)) continue;
        if (r < 8 && !allfmt) continue;                 /* hide 565 unless WGL_ALLFMT is set */
        int a = cfga(ed,c,0x3021), depth = cfga(ed,c,0x3025);
        int stencil = cfga(ed,c,0x3026), samples = cfga(ed,c,0x3031);
        /* Skip duplicate configs differing only in attributes we ignore (e.g. native visual ID) */
        if (wf_is_dup(r, g, b, a, depth, stencil, samples, sb)) continue;
        wf[wf_n].cfg = c; wf[wf_n].r = r; wf[wf_n].g = g; wf[wf_n].b = b;
        wf[wf_n].a = a; wf[wf_n].depth = depth;
        wf[wf_n].stencil = stencil;
        wf[wf_n].sbuf = sb; wf[wf_n].samples = samples;
        wf_n++;
    }
    /* Stable insertion sort by preference before logging */
    for (int i = 1; i < wf_n; i++) {
        typeof(wf[0]) t = wf[i];
        int j = i;
        while (j > 0 && wf_score_of(&wf[j-1]) > wf_score_of(&t)) {
            wf[j] = wf[j-1];
            j--;
        }
        wf[j] = t;
    }
    if (wglinfo_dbg()) for (int i = 0; i < wf_n; i++)
        fprintf(stderr, "[wgl] fmt %d: %d%d%d%d d%d s%d ms%d\n", i+1, wf[i].r, wf[i].g,
                wf[i].b, wf[i].a, wf[i].depth, wf[i].stencil, wf[i].samples);
}

static void* wgl_dpy(void) {
    void* ed = glx_display(NULL);
    if (!ed) return NULL;
    wgl_enum(ed);
    if (!wf_n) return NULL;
    if (!wgl_cfg) wgl_cfg = wf[0].cfg;
    return ed;
}

static int wgl_fmt_of(HDC dc) {
    int f = 1;
    pthread_mutex_lock(&glx_mu);
    for (int i = 0; i < 64; i++) if (wdc[i].dc == dc) { f = wdc[i].fmt; break; }
    pthread_mutex_unlock(&glx_mu);
    return f;
}
static void* wgl_cfg_of(HDC dc) { int f = wgl_fmt_of(dc); return wf[(f >= 1 && f <= wf_n) ? f-1 : 0].cfg; }

typedef struct { uint16_t nSize, nVersion; uint32_t dwFlags; uint8_t iPixelType, cColorBits,
    cRedBits, cRedShift, cGreenBits, cGreenShift, cBlueBits, cBlueShift, cAlphaBits, cAlphaShift,
    cAccumBits, cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits,
    cDepthBits, cStencilBits, cAuxBuffers, iLayerType, bReserved;
    uint32_t dwLayerMask, dwVisibleMask, dwDamageMask; } PFD;

BOOL WGL SetPixelFormat(HDC dc, int f, const void* p) {
    (void)p;
    if (!wgl_dpy() || f < 1 || f > wf_n) return 0;
    pthread_mutex_lock(&glx_mu);
    int k = -1;
    for (int i = 0; i < 64; i++) { if (wdc[i].dc == dc) { k = i; break; } if (k < 0 && !wdc[i].dc) k = i; }
    if (k >= 0) { wdc[k].dc = dc; wdc[k].fmt = f; }
    pthread_mutex_unlock(&glx_mu);
    return k >= 0;
}
int WGL GetPixelFormat(HDC dc) {
    int f = 0;
    pthread_mutex_lock(&glx_mu);
    for (int i = 0; i < 64; i++) if (wdc[i].dc == dc) { f = wdc[i].fmt; break; }
    pthread_mutex_unlock(&glx_mu);
    return f;
}

static int pen(int req, int have) { return req > have ? 1000 + (req - have) : (have - req) / 8; }

int WGL ChoosePixelFormat(HDC dc, const PFD* p) {
    (void)dc;
    if (!wgl_dpy() || !p) return 0;
    int best = 1, bs = 1 << 30;
    for (int i = 0; i < wf_n; i++) {
        int rgb = wf[i].r + wf[i].g + wf[i].b;
        int cb = p->cColorBits > 24 ? 24 : p->cColorBits;
        int s = pen(cb, rgb) + pen(p->cAlphaBits, wf[i].a) +
                pen(p->cDepthBits, wf[i].depth) + pen(p->cStencilBits, wf[i].stencil);
        if (s < bs) { bs = s; best = i + 1; }
    }
    return best;
}

int WGL DescribePixelFormat(HDC dc, int f, UINT sz, PFD* p) {
    (void)dc;
    if (!wgl_dpy()) return 0;
    if (p && f >= 1 && f <= wf_n && sz >= sizeof *p) {
        memset(p, 0, sizeof *p);
        p->nSize = sizeof *p; p->nVersion = 1;
        p->dwFlags = 0x25;
        p->cRedBits = wf[f-1].r; p->cGreenBits = wf[f-1].g;
        p->cBlueBits = wf[f-1].b; p->cAlphaBits = wf[f-1].a;
        p->cColorBits = p->cRedBits + p->cGreenBits + p->cBlueBits;
        p->cGreenShift = p->cBlueBits; p->cRedShift = 0;
        p->cBlueShift = p->cRedBits + p->cGreenBits; p->cAlphaShift = p->cColorBits;
        p->cDepthBits = wf[f-1].depth; p->cStencilBits = wf[f-1].stencil;
    }
    return wf_n;
}

/* ---- WGL_ARB_pixel_format ---- */
BOOL WGL wglGetPixelFormatAttribivARB(HDC dc, int f, int layer, UINT n, const int* a, int* v) {
    (void)dc; (void)layer;
    if (!wgl_dpy()) return 0;
    for (UINT i = 0; i < n; i++) {
        if (a[i] == 0x2000) { v[i] = wf_n; continue; }
        if (f < 1 || f > wf_n) return 0;
        typeof(wf[0])* w = &wf[f-1];
        switch (a[i]) {
        case 0x2001: case 0x2010: case 0x2011: v[i] = 1; break;
        case 0x2003: v[i] = 0x2027; break;
        case 0x2007: v[i] = 0x202A; break;
        case 0x2013: v[i] = 0x202B; break;
        case 0x2014: v[i] = w->r + w->g + w->b; break;
        case 0x2015: v[i] = w->r; break;  case 0x2017: v[i] = w->g; break;
        case 0x2019: v[i] = w->b; break;  case 0x201B: v[i] = w->a; break;
        case 0x2022: v[i] = w->depth; break;  case 0x2023: v[i] = w->stencil; break;
        case 0x2041: v[i] = w->sbuf; break;   case 0x2042: v[i] = w->samples; break;
        default: v[i] = 0; break;
        }
    }
    return 1;
}

BOOL WGL wglChoosePixelFormatARB(HDC dc, const int* ia, const float* fa, UINT max, int* fm, UINT* n) {
    (void)dc; (void)fa;
    if (!wgl_dpy() || !max) return 0;
    int cb = 0, ab = 0, db = 0, sb = 0, ms = 0, msb = 0;
    for (; ia && ia[0]; ia += 2) switch (ia[0]) {
        case 0x2014: cb = ia[1]; break; case 0x201B: ab = ia[1]; break;
        case 0x2022: db = ia[1]; break; case 0x2023: sb = ia[1]; break;
        case 0x2041: msb = ia[1]; break; case 0x2042: ms = ia[1]; break;
    }
    int idx[WGL_MAXFMT], sc[WGL_MAXFMT], m = 0;
    for (int i = 0; i < wf_n; i++) {
        int rgb = wf[i].r + wf[i].g + wf[i].b;
        if (rgb < (cb > 24 ? 24 : cb) || wf[i].a < ab || wf[i].depth < db ||
            wf[i].stencil < sb || wf[i].samples < ms || wf[i].sbuf < msb) continue;
        int s = pen(cb, rgb) + pen(ab, wf[i].a) + pen(db, wf[i].depth) + pen(sb, wf[i].stencil);
        int j = m++;
        while (j > 0 && sc[j-1] > s) { sc[j] = sc[j-1]; idx[j] = idx[j-1]; j--; }
        sc[j] = s; idx[j] = i + 1;
    }
    UINT k = 0;
    for (; k < max && k < (UINT)m; k++) fm[k] = idx[k];
    *n = k;
    return 1;
}

/* ---- contexts: lazy creation (for wglShareLists) ---- */
static wctx* wgl_new(int major, int minor, int profile, int flags, int have) {
    wctx* c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->g.es_native = (profile & 4) ? 1 : 0;
    /* Underlying ES version: GLX_ES env > ES profile > ES3 for desktop GL */
    const char* e = getenv("GLX_ES");
    c->g.ver = (e && *e) ? atoi(e)
             : (profile & 4) ? (major >= 3 ? 3 : major == 2 ? 2 : 1)
             : 3;
    /* Target OpenGL 4.6 (46) by default unless an explicit version is requested */
    c->g.want_ver = (major > 1 || minor > 0 || have) ? (major * 10 + minor) : 46;
    c->g.want4 = (c->g.want_ver >= 40 || major >= 4) && !c->g.es_native;
    /* Default to core profile (1) unless compatibility profile (2) is explicitly requested */
    c->g.profile_mask = (profile & 2) ? 2 : 1;
    c->g.flags = flags;
    return c;
}

static int wgl_realize(wctx* c, HDC dc) {
    if (c->g.ectx) return 0;
    void* sh = NULL;
    if (c->share) { if (wgl_realize(c->share, dc)) return -1; sh = c->share->g.ectx; }
    int api = c->g.es_native ? 0x30A0 : 0x30A2;
    int okb = eglBindAPI(api);
    /* Default desktop GL context realization to 4.6 if want_ver is unset */
    int wv = c->g.want_ver ? c->g.want_ver : 46;
    int maj = c->g.es_native ? c->g.ver : (wv / 10);
    int min = c->g.es_native ? 0        : (wv % 10);
    /* 1 = core profile, 2 = compatibility profile */
    int pm  = (c->g.profile_mask == 2) ? 2 : 1;
    const int at[] = { 0x3098, maj, 0x30FB, min, 0x30FD, pm, 0x3038 };
    c->g.cfg = wgl_cfg_of(dc);
    c->g.ectx = eglCreateContext(glx_edpy, c->g.cfg, sh, at);
    WLOG("realize: bindAPI(0x%x)=%d ver=%d want_ver=%d es_native=%d profile=%d -> attribs maj=%d min=%d pm=%d cfg=%p share=%p => ectx=%p",
         api, okb, c->g.ver, c->g.want_ver, c->g.es_native, c->g.profile_mask, maj, min, pm, c->g.cfg, sh, c->g.ectx);
    if (!c->g.ectx) {
        WEGL("eglCreateContext");
        /* Retry with major version only to see if minor/profile attributes are rejected */
        const int at2[] = { 0x3098, maj, 0x3038 };
        c->g.ectx = eglCreateContext(glx_edpy, c->g.cfg, sh, at2);
        WLOG("retry with only MAJOR => ectx=%p", c->g.ectx);
        if (!c->g.ectx) WEGL("eglCreateContext(retry)");
    }
    return c->g.ectx ? 0 : -1;
}

HGLRC WGL wglCreateContext(HDC dc) { (void)dc; return wgl_new(1, 0, 0, 0, 0); }
HGLRC WGL wglCreateContextAttribsARB(HDC dc, HGLRC share, const int* at) {
    (void)dc;
    int major = 1, minor = 0, profile = 0, flags = 0;
    for (; at && at[0]; at += 2) switch (at[0]) {
        case 0x2091: major = at[1]; break;  case 0x2092: minor = at[1]; break;
        case 0x9126: profile = at[1]; break; case 0x2094: flags = at[1]; break;
    }
    if (profile && ((profile & ~0x7) || (profile & (profile - 1)))) return NULL;
    wctx* c = wgl_new(major, minor, profile, flags, 1);
    if (c) c->share = share;
    return c;
}
BOOL WGL wglShareLists(HGLRC a, HGLRC b) {
    wctx *src = a, *dst = b;
    if (!src || !dst || dst->g.ectx) return 0;
    dst->share = src; return 1;
}
BOOL WGL wglDeleteContext(HGLRC rc) {
    wctx* c = rc;
    if (!c) return 0;
    if (c->g.ectx) glXDestroyContext(NULL, &c->g);   /* calls free(&c->g) == free(c) */
    else free(c);
    return 1;
}
BOOL WGL wglMakeCurrent(HDC dc, HGLRC rc) {
    if (!wgl_dpy()) { WLOG("MakeCurrent: wgl_dpy failed"); return 0; }
    if (!rc) { wgl_cur_dc = NULL; return glXMakeContextCurrent(NULL, 0, 0, NULL); }
    if (wgl_realize(rc, dc)) { WLOG("MakeCurrent: realize failed"); return 0; }
    unsigned long w = wgl_dc_to_window(dc);
    WLOG("MakeCurrent: hdc=%p window=0x%lx rc=%p", dc, w, rc);
    if (!glXMakeContextCurrent(NULL, w, w, rc)) { WLOG("MakeCurrent: glXMakeContextCurrent failed"); return 0; }
    wgl_cur_dc = dc; return 1;
}
BOOL WGL wglMakeContextCurrentARB(HDC d, HDC r, HGLRC rc) { (void)r; return wglMakeCurrent(d, rc); }
HGLRC WGL wglGetCurrentContext(void) { return glXGetCurrentContext(); }
HDC   WGL wglGetCurrentDC(void)      { return wgl_cur_dc; }
HDC   WGL wglGetCurrentReadDCARB(void) { return wgl_cur_dc; }

BOOL WGL SwapBuffers(HDC dc)     { glXSwapBuffers(NULL, wgl_dc_to_window(dc)); return 1; }
BOOL WGL wglSwapBuffers(HDC dc)  { return SwapBuffers(dc); }
BOOL WGL wglSwapLayerBuffers(HDC dc, UINT p) { (void)p; return SwapBuffers(dc); }
BOOL WGL wglSwapIntervalEXT(int i) { glXSwapIntervalEXT(NULL, 0, i); return 1; }
int  WGL wglGetSwapIntervalEXT(void) { return glXGetSwapIntervalMESA(); }

/* common stubs */
BOOL WGL wglUseFontBitmapsA(HDC d, unsigned f, unsigned c, unsigned l) { (void)d;(void)f;(void)c;(void)l; return 0; }
BOOL WGL wglUseFontBitmapsW(HDC d, unsigned f, unsigned c, unsigned l) { (void)d;(void)f;(void)c;(void)l; return 0; }
HGLRC WGL wglCreateLayerContext(HDC d, int l) { (void)l; return wglCreateContext(d); }

const char* WGL wglGetExtensionsStringARB(HDC dc) {
    (void)dc;
    return "WGL_ARB_extensions_string WGL_EXT_extensions_string WGL_ARB_pixel_format "
           "WGL_ARB_make_current_read WGL_ARB_create_context WGL_ARB_create_context_profile "
           "WGL_EXT_create_context_es_profile WGL_EXT_create_context_es2_profile WGL_EXT_swap_control";
}
const char* WGL wglGetExtensionsStringEXT(void) { return wglGetExtensionsStringARB(NULL); }

PROC WGL wglGetProcAddress(const char* n) {
    static const struct { const char* n; void* f; } t[] = {
        GPA(wglCreateContextAttribsARB), GPA(wglSwapIntervalEXT), GPA(wglGetSwapIntervalEXT),
        GPA(wglGetExtensionsStringARB), GPA(wglGetExtensionsStringEXT),
        GPA(wglChoosePixelFormatARB), GPA(wglGetPixelFormatAttribivARB),
        GPA(wglMakeContextCurrentARB), GPA(wglGetCurrentReadDCARB),
    };
    if (!n) return NULL;
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++)
        if (!strcmp(n, t[i].n)) return (PROC)t[i].f;
    return (PROC)glx_gpa(n);           /* gl* from own lib, then eglGetProcAddress */
}
