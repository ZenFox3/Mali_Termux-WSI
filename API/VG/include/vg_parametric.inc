/* VG_KHR_parametric_filter: vgParametricFilterKHR. Included by libOpenVG_shim.c after vg_filters.inc.
 *
 * CPU implementation in float, like the other filters. The VGU helpers (vguDropShadowKHR, vguGlowKHR,
 * vguBevelKHR, vguGradientGlowKHR, vguGradientBevelKHR) live in libvgu_shim.c; they only use public calls.
 *
 * Choices where the extension text is silent or inconsistent:
 *  - The maths is defined on premultiplied colour, so it is always done premultiplied internally.
 *    VG_FILTER_CHANNEL_MASK is honoured; VG_FILTER_FORMAT_PREMULTIPLIED only affects storage (as everywhere
 *    else in this shim, images hold straight alpha).
 *  - blur is sampled bilinearly (offsets are floats) and reads as 0 outside the image.
 *  - If highlightPaint is VG_INVALID_HANDLE, hblur is taken as 0; if shadowPaint is VG_INVALID_HANDLE,
 *    sblur is taken as 0. Taken literally, the text gives an empty result for glow (offset 0) and a "difference of
 *    two shifted blurs" instead of a drop shadow. With this rule, inverseShadow becomes shadow(1 - blur), i.e.
 *    the usual inner glow. Define PF_LITERAL_SPEC 1 to get the literal text.
 *  - "objectAlpha = (1  InnerEffect.a)" is read as 1 - innerEffect.a.
 *  - Overlap of src and dst is VG_ILLEGAL_ARGUMENT_ERROR (as the extension says). */

#ifndef PF_LITERAL_SPEC
#define PF_LITERAL_SPEC 0
#endif

#define PF_OBJECT_VISIBLE (1u << 0)     /* VG_PF_OBJECT_VISIBLE_FLAG_KHR */
#define PF_KNOCKOUT       (1u << 1)     /* VG_PF_KNOCKOUT_FLAG_KHR */
#define PF_OUTER          (1u << 2)     /* VG_PF_OUTER_FLAG_KHR */
#define PF_INNER          (1u << 3)     /* VG_PF_INNER_FLAG_KHR */

/* kind: 0 = VG_INVALID_HANDLE, 1 = colour, 2 = linear gradient (only its colour ramp is used) */
typedef struct { int kind, ns, pre; float col[4], so[MAXSTOPS], sc[MAXSTOPS][4]; } PfPaint;

static int gf_parametric(SHImage *d, SHImage *s, SHImage *b, float strength, float ox, float oy, VGbitfield flags,
                         const PfPaint *hl, const PfPaint *sd);       /* GPU path, vg_gpufilter.inc */

static int pf_load_paint(VGPaint h, PfPaint *o){
    memset(o, 0, sizeof *o);
    if(h == VG_INVALID_HANDLE) return 1;
    SHPaint *p = h_get(h, K_PAINT);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return 0; }
    if(p->type == VG_PAINT_TYPE_COLOR){
        o->kind = 1;
        for(int k = 0; k < 4; k++) o->col[k] = p->color[k];
        for(int k = 0; k < 3; k++) o->col[k] *= o->col[3];              /* Premultiplied(paint) */
        return 1;
    }
    if(p->type == VG_PAINT_TYPE_LINEAR_GRADIENT){
        if(p->ns < 1 || p->sc[0][3] != 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return 0; }   /* first stop alpha must be 0 */
        o->kind = 2; o->ns = p->ns; o->pre = p->pre;
        memcpy(o->so, p->so, sizeof o->so); memcpy(o->sc, p->sc, sizeof o->sc);
        return 1;
    }
    seterr(VG_ILLEGAL_ARGUMENT_ERROR);                                   /* radial, pattern */
    return 0;
}

/* highlight(alpha) / shadow(alpha): premultiplied RGBA. */
static void pf_eval(const PfPaint *p, float alpha, float strength, float *o){
    float r = alpha * strength;
    if(p->kind == 0){ o[0] = o[1] = o[2] = o[3] = 0; return; }
    if(p->kind == 1){ for(int k = 0; k < 4; k++) o[k] = p->col[k] * r; return; }
    r = r < 0 ? 0 : (r > 1 ? 1 : r);                                     /* spread mode is PAD */
    int i = 0;
    while(i < p->ns - 1 && r > p->so[i + 1]) i++;
    if(i >= p->ns - 1) memcpy(o, p->sc[p->ns - 1], 16);
    else {
        float d = p->so[i + 1] - p->so[i], t = d > 0 ? (r - p->so[i]) / d : 1.f;
        for(int k = 0; k < 4; k++) o[k] = p->sc[i][k] + (p->sc[i + 1][k] - p->sc[i][k]) * t;
    }
    if(!p->pre) for(int k = 0; k < 3; k++) o[k] *= o[3];
}

static float pf_at(const float *a, int w, int h, int x, int y){
    return (x < 0 || y < 0 || x >= w || y >= h) ? 0.f : a[(size_t)y * w + x];
}
static float pf_sample(const float *a, int w, int h, float x, float y){
    float fx = floorf(x), fy = floorf(y), tx = x - fx, ty = y - fy;
    int x0 = (int)fx, y0 = (int)fy;
    float v00 = pf_at(a, w, h, x0, y0),     v10 = pf_at(a, w, h, x0 + 1, y0);
    float v01 = pf_at(a, w, h, x0, y0 + 1), v11 = pf_at(a, w, h, x0 + 1, y0 + 1);
    return (v00 * (1 - tx) + v10 * tx) * (1 - ty) + (v01 * (1 - tx) + v11 * tx) * ty;
}
static float pf_c01(float v){ return v < 0 ? 0 : (v > 1 ? 1 : v); }

static void pf_run(SHImage *d, SHImage *s, SHImage *b, float strength, float ox, float oy, VGbitfield flags,
                   const PfPaint *hl, const PfPaint *sd){
    int w = s->w < d->w ? s->w : d->w, h = s->h < d->h ? s->h : d->h;
    size_t n = (size_t)w * h, nb = (size_t)b->w * b->h;
    uint8_t *sb = malloc(n * 4), *db = malloc(n * 4), *bb = malloc(nb * 4);
    float *ba = malloc(nb * sizeof(float));
    if(!sb || !db || !bb || !ba){ free(sb); free(db); free(bb); free(ba); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    tex_read(s, 0, 0, w, h, sb); tex_read(d, 0, 0, w, h, db); tex_read(b, 0, 0, b->w, b->h, bb);
    for(size_t i = 0; i < nb; i++) ba[i] = bb[i*4 + 3] / 255.f;         /* only the alpha of blur is used */
    int mask = C->gi[VG_FILTER_CHANNEL_MASK - GI_BASE];
    int fvis = (flags & PF_OBJECT_VISIBLE) != 0, fko = (flags & PF_KNOCKOUT) != 0;
    int fout = (flags & PF_OUTER) != 0,          fin = (flags & PF_INNER) != 0;

    for(int y = 0; y < h; y++) for(int x = 0; x < w; x++){
        size_t i = (size_t)y * w + x;
        float src[4], a = sb[i*4 + 3] / 255.f;
        for(int k = 0; k < 3; k++) src[k] = sb[i*4 + k] / 255.f * a;     /* premultiplied */
        src[3] = a;

#if PF_LITERAL_SPEC
        float hb = pf_sample(ba, b->w, b->h, x + ox, y + oy), sbl = pf_sample(ba, b->w, b->h, x - ox, y - oy);
#else
        float hb  = hl->kind ? pf_sample(ba, b->w, b->h, x + ox, y + oy) : 0.f;
        float sbl = sd->kind ? pf_sample(ba, b->w, b->h, x - ox, y - oy) : 0.f;
#endif
        float up = hb - sbl > 0 ? hb - sbl : 0, down = sbl - hb > 0 ? sbl - hb : 0;
        float H[4], S[4], IS[4], outer[4], inner[4];
        pf_eval(hl, up, strength, H);
        pf_eval(sd, down, strength, S);
        pf_eval(sd, 1.f - down, strength, IS);
        for(int k = 0; k < 4; k++){
            outer[k] = pf_c01(H[k] + S[k]);
            inner[k] = hl->kind ? outer[k] : pf_c01(IS[k]);
        }

        float innerA  = fin ? a : 0.f;
        float objectA = (!fko && fvis) ? (fin ? 1.f - inner[3] : 1.f) : 0.f;
        float outerA  = fout ? ((fko || fvis) ? 1.f - a : 1.f) : 0.f;

        float o[4];
        for(int k = 0; k < 4; k++) o[k] = pf_c01(innerA * inner[k] + objectA * src[k] + outerA * outer[k]);
        for(int k = 0; k < 3; k++) if(o[k] > o[3]) o[k] = o[3];
        if(o[3] > 0) for(int k = 0; k < 3; k++) o[k] /= o[3]; else o[0] = o[1] = o[2] = 0;   /* back to straight */
        for(int k = 0; k < 4; k++) if(mask & (int)flt_chan_bits[k]) db[i*4 + k] = (uint8_t)(o[k] * 255.f + 0.5f);
    }
    tex_write(d, 0, 0, w, h, db);
    free(sb); free(db); free(bb); free(ba);
}

SHAPI void vgParametricFilterKHR(VGImage dst, VGImage src, VGImage blur, VGfloat strength, VGfloat offsetX,
                                 VGfloat offsetY, VGbitfield filterFlags, VGPaint highlightPaint, VGPaint shadowPaint){
    if(!C) return;
    SHImage *d = h_get(dst, K_IMAGE), *s = h_get(src, K_IMAGE), *b = h_get(blur, K_IMAGE);
    if(!d || !s || !b){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(d->t == s->t && rects_overlap(d, s)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    PfPaint hl, sd;
    if(!pf_load_paint(highlightPaint, &hl) || !pf_load_paint(shadowPaint, &sd)) return;
    if(gf_parametric(d, s, b, strength, offsetX, offsetY, filterFlags, &hl, &sd)) return;
    pf_run(d, s, b, strength, offsetX, offsetY, filterFlags, &hl, &sd);
}
