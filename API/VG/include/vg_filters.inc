/* Image filters, computed on the CPU in float RGBA. Included by libOpenVG_shim.c.
 * Channels outside VG_FILTER_CHANNEL_MASK keep the destination's values. VG_FILTER_FORMAT_LINEAR is
 * ignored (no gamma conversion); VG_FILTER_FORMAT_PREMULTIPLIED is honoured. */

static const VGuint flt_chan_bits[4] = { VG_RED, VG_GREEN, VG_BLUE, VG_ALPHA };

typedef void (*FltFn)(const float *in, float *out, int w, int h, void *ctx);

static int rects_overlap(const SHImage *a, const SHImage *b){
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* in_pre / out_pre: -1 = use VG_FILTER_FORMAT_PREMULTIPLIED */
static void flt_run(VGImage dh, VGImage sh, FltFn fn, void *ctx, int in_pre, int out_pre){
    SHImage *d = h_get(dh, K_IMAGE), *s = h_get(sh, K_IMAGE);
    if(!d || !s){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(d->t == s->t && rects_overlap(d, s)){ seterr(VG_IMAGE_IN_USE_ERROR); return; }
    int gpre = C->gi[VG_FILTER_FORMAT_PREMULTIPLIED - GI_BASE] != 0;
    if(in_pre < 0) in_pre = gpre;
    if(out_pre < 0) out_pre = gpre;
    int w = s->w < d->w ? s->w : d->w, h = s->h < d->h ? s->h : d->h;
    size_t n = (size_t)w * h;
    uint8_t *sb = malloc(n * 4), *db = malloc(n * 4);
    float *in = malloc(n * 16), *out = malloc(n * 16);
    if(!sb || !db || !in || !out){ free(sb); free(db); free(in); free(out); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    tex_read(s, 0, 0, w, h, sb); tex_read(d, 0, 0, w, h, db);
    for(size_t i = 0; i < n; i++){
        float a = sb[i*4+3] / 255.f;
        for(int k = 0; k < 4; k++) in[i*4+k] = sb[i*4+k] / 255.f;
        if(in_pre) for(int k = 0; k < 3; k++) in[i*4+k] *= a;
    }
    fn(in, out, w, h, ctx);
    int mask = C->gi[VG_FILTER_CHANNEL_MASK - GI_BASE];
    for(size_t i = 0; i < n; i++){
        float *o = out + i*4;
        for(int k = 0; k < 4; k++) o[k] = o[k] < 0 ? 0 : (o[k] > 1 ? 1 : o[k]);
        if(out_pre){
            for(int k = 0; k < 3; k++) if(o[k] > o[3]) o[k] = o[3];
            if(o[3] > 0) for(int k = 0; k < 3; k++) o[k] /= o[3]; else o[0] = o[1] = o[2] = 0;
        }
        for(int k = 0; k < 4; k++) if(mask & (int)flt_chan_bits[k]) db[i*4+k] = (uint8_t)(o[k] * 255.f + 0.5f);
    }
    tex_write(d, 0, 0, w, h, db);
    free(sb); free(db); free(in); free(out);
}

/* ---- colour matrix ---- */
static void f_cmatrix(const float *in, float *out, int w, int h, void *c){
    const float *m = c;
    for(size_t i = 0; i < (size_t)w * h; i++){
        const float *p = in + i*4; float *o = out + i*4;
        for(int r = 0; r < 4; r++) o[r] = m[r]*p[0] + m[4+r]*p[1] + m[8+r]*p[2] + m[12+r]*p[3] + m[16+r];
    }
}
SHAPI void vgColorMatrix(VGImage dst, VGImage src, const VGfloat *matrix){
    if(!C) return;
    if(!matrix || ((uintptr_t)matrix & 3)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    float m[20]; memcpy(m, matrix, sizeof m);
    if(gf_colormatrix(dst, src, m)) return;                      /* GPU path, see vg_gpufilter.inc */
    flt_run(dst, src, f_cmatrix, m, -1, -1);
}

/* ---- convolution ---- */
static void fetch(const float *in, int w, int h, int x, int y, int tiling, const float *fill, float *o){
    if(x < 0 || x >= w || y < 0 || y >= h){
        switch(tiling){
        case VG_TILE_FILL: memcpy(o, fill, 16); return;
        case VG_TILE_PAD:  x = x < 0 ? 0 : (x >= w ? w - 1 : x); y = y < 0 ? 0 : (y >= h ? h - 1 : y); break;
        case VG_TILE_REPEAT: x = ((x % w) + w) % w; y = ((y % h) + h) % h; break;
        default: {                                                          /* REFLECT */
            int mx = ((x % (2*w)) + 2*w) % (2*w), my = ((y % (2*h)) + 2*h) % (2*h);
            x = mx < w ? mx : 2*w - 1 - mx; y = my < h ? my : 2*h - 1 - my; break; }
        }
    }
    memcpy(o, in + ((size_t)y * w + x) * 4, 16);
}
static void tile_fill_color(float *f){
    for(int k = 0; k < 4; k++) f[k] = C->tile[k];
    if(C->gi[VG_FILTER_FORMAT_PREMULTIPLIED - GI_BASE]) for(int k = 0; k < 3; k++) f[k] *= f[3];
}

typedef struct {
    int kw, kh, sx, sy, tiling; float scale, bias, fill[4];
    const VGshort *k, *kx, *ky;            /* general kernel, or separable pair */
} ConvCtx;

static void f_conv(const float *in, float *out, int w, int h, void *c){
    const ConvCtx *cc = c; float px[4];
    for(int y = 0; y < h; y++) for(int x = 0; x < w; x++){
        float acc[4] = {0, 0, 0, 0};
        for(int i = 0; i < cc->kw; i++) for(int j = 0; j < cc->kh; j++){
            float kv = cc->k ? (float)cc->k[(cc->kw - 1 - i) * cc->kh + (cc->kh - 1 - j)]
                             : (float)cc->kx[cc->kw - 1 - i] * (float)cc->ky[cc->kh - 1 - j];
            if(kv == 0) continue;
            fetch(in, w, h, x + i - cc->sx, y + j - cc->sy, cc->tiling, cc->fill, px);
            for(int k = 0; k < 4; k++) acc[k] += kv * px[k];
        }
        for(int k = 0; k < 4; k++) out[((size_t)y * w + x) * 4 + k] = acc[k] * cc->scale + cc->bias;
    }
}

static int conv_args_ok(VGint kw, VGint kh, VGTilingMode t, const void *k1, const void *k2){
    return kw > 0 && kh > 0 && kw <= MAXKERNEL && kh <= MAXKERNEL && k1 && ((uintptr_t)k1 & 1) == 0 &&
           (!k2 || (((uintptr_t)k2 & 1) == 0)) && t >= VG_TILE_FILL && t <= VG_TILE_REFLECT;
}

SHAPI void vgConvolve(VGImage dst, VGImage src, VGint kw, VGint kh, VGint sx, VGint sy, const VGshort *kernel,
                      VGfloat scale, VGfloat bias, VGTilingMode tiling){
    if(!C) return;
    if(!conv_args_ok(kw, kh, tiling, kernel, kernel)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    ConvCtx c = { kw, kh, sx, sy, (int)tiling, scale, bias, {0,0,0,0}, kernel, NULL, NULL };
    tile_fill_color(c.fill);
    flt_run(dst, src, f_conv, &c, -1, -1);
}
SHAPI void vgSeparableConvolve(VGImage dst, VGImage src, VGint kw, VGint kh, VGint sx, VGint sy,
                               const VGshort *kernelX, const VGshort *kernelY, VGfloat scale, VGfloat bias,
                               VGTilingMode tiling){
    if(!C) return;
    if(!conv_args_ok(kw, kh, tiling, kernelX, kernelY) || !kernelY){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    ConvCtx c = { kw, kh, sx, sy, (int)tiling, scale, bias, {0,0,0,0}, NULL, kernelX, kernelY };
    tile_fill_color(c.fill);
    flt_run(dst, src, f_conv, &c, -1, -1);
}

/* ---- gaussian blur: two 1-D passes ---- */
typedef struct { float *kx, *ky; int nx, ny, tiling; float fill[4]; } GaussCtx;

static void gauss_pass(const float *in, float *out, int w, int h, const float *k, int n, int horiz, int tiling, const float *fill){
    int r = n / 2; float px[4];
    for(int y = 0; y < h; y++) for(int x = 0; x < w; x++){
        float acc[4] = {0, 0, 0, 0};
        for(int i = 0; i < n; i++){
            fetch(in, w, h, horiz ? x + i - r : x, horiz ? y : y + i - r, tiling, fill, px);
            for(int c = 0; c < 4; c++) acc[c] += k[i] * px[c];
        }
        memcpy(out + ((size_t)y * w + x) * 4, acc, 16);
    }
}
static void f_gauss(const float *in, float *out, int w, int h, void *c){
    GaussCtx *g = c;
    float *tmp = malloc((size_t)w * h * 16);
    if(!tmp){ memcpy(out, in, (size_t)w * h * 16); return; }
    gauss_pass(in, tmp, w, h, g->kx, g->nx, 1, g->tiling, g->fill);
    gauss_pass(tmp, out, w, h, g->ky, g->ny, 0, g->tiling, g->fill);
    free(tmp);
}
static int gauss_kernel(float sigma, float **k){
    int r = (int)ceilf(3.f * sigma); if(r < 1) r = 1;
    int n = 2*r + 1; float *v = malloc(n * sizeof *v); if(!v) return 0;
    float sum = 0;
    for(int i = 0; i < n; i++){ float d = (float)(i - r); v[i] = expf(-d*d / (2.f*sigma*sigma)); sum += v[i]; }
    for(int i = 0; i < n; i++) v[i] /= sum;
    *k = v; return n;
}
SHAPI void vgGaussianBlur(VGImage dst, VGImage src, VGfloat sx, VGfloat sy, VGTilingMode tiling){
    if(!C) return;
    if(sx <= 0 || sy <= 0 || sx > MAXSIGMA || sy > MAXSIGMA || tiling < VG_TILE_FILL || tiling > VG_TILE_REFLECT){
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    GaussCtx g; memset(&g, 0, sizeof g); g.tiling = (int)tiling; tile_fill_color(g.fill);
    g.nx = gauss_kernel(sx, &g.kx); g.ny = gauss_kernel(sy, &g.ky);
    if(!g.nx || !g.ny){ free(g.kx); free(g.ky); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    if(!gf_blur(dst, src, g.kx, g.nx, g.ky, g.ny, 1, g.tiling)) flt_run(dst, src, f_gauss, &g, -1, -1);
    free(g.kx); free(g.ky);
}

/* ---- lookup tables ---- */
typedef struct { const VGubyte *t[4]; const VGuint *single; int chan; } LutCtx;
static int idx8(float v){ int i = (int)(v * 255.f + 0.5f); return i < 0 ? 0 : (i > 255 ? 255 : i); }
static void f_lut(const float *in, float *out, int w, int h, void *c){
    const LutCtx *l = c;
    for(size_t i = 0; i < (size_t)w * h; i++) for(int k = 0; k < 4; k++) out[i*4+k] = l->t[k][idx8(in[i*4+k])] / 255.f;
}
static void f_lut1(const float *in, float *out, int w, int h, void *c){
    const LutCtx *l = c;
    for(size_t i = 0; i < (size_t)w * h; i++){
        VGuint v = l->single[idx8(in[i*4 + l->chan])];
        out[i*4+0] = ((v >> 24) & 255) / 255.f; out[i*4+1] = ((v >> 16) & 255) / 255.f;
        out[i*4+2] = ((v >> 8) & 255) / 255.f;  out[i*4+3] = (v & 255) / 255.f;
    }
}
SHAPI void vgLookup(VGImage dst, VGImage src, const VGubyte *r, const VGubyte *g, const VGubyte *b, const VGubyte *a,
                    VGboolean outLinear, VGboolean outPre){
    (void)outLinear;
    if(!C) return;
    if(!r || !g || !b || !a){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    LutCtx l = { { r, g, b, a }, NULL, 0 };
    flt_run(dst, src, f_lut, &l, -1, outPre ? 1 : 0);
}
SHAPI void vgLookupSingle(VGImage dst, VGImage src, const VGuint *table, VGImageChannel chan,
                          VGboolean outLinear, VGboolean outPre){
    (void)outLinear;
    if(!C) return;
    int ci = chan == VG_RED ? 0 : chan == VG_GREEN ? 1 : chan == VG_BLUE ? 2 : chan == VG_ALPHA ? 3 : -1;
    if(!table || ((uintptr_t)table & 3) || ci < 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    LutCtx l = { { NULL, NULL, NULL, NULL }, table, ci };
    flt_run(dst, src, f_lut1, &l, -1, outPre ? 1 : 0);
}
