/* Fonts and glyphs (path or image glyphs). Included by libOpenVG_shim.c. */

static SHPath *path_copy(const SHPath *s){
    SHPath *p = calloc(1, sizeof *p); if(!p) return NULL;
    p->datatype = s->datatype; p->scale = s->scale; p->bias = s->bias;
    if(s->nseg){
        p->seg = malloc(s->nseg); p->data = s->ndata ? malloc(s->ndata * sizeof(VGfloat)) : NULL;
        if(!p->seg || (s->ndata && !p->data)){ free(p->seg); free(p->data); free(p); return NULL; }
        memcpy(p->seg, s->seg, s->nseg); if(s->ndata) memcpy(p->data, s->data, s->ndata * sizeof(VGfloat));
        p->nseg = p->sc = s->nseg; p->ndata = p->dc = s->ndata;
    }
    return p;
}
static void path_free(SHPath *p){ if(p){ free(p->seg); free(p->data); free(p); } }

static void glyph_free(SHGlyph *g){ path_free(g->path); img_release(g->img); g->path = NULL; g->img = NULL; }
static SHGlyph *glyph_find(SHFont *f, VGuint idx){
    for(int i = 0; i < f->n; i++) if(f->g[i].idx == idx) return &f->g[i];
    return NULL;
}
static SHGlyph *glyph_slot(SHFont *f, VGuint idx){        /* existing slot (freed) or a new one */
    SHGlyph *g = glyph_find(f, idx);
    if(g){ glyph_free(g); return g; }
    if(f->n == f->cap){
        int nc = f->cap ? f->cap * 2 : 16; SHGlyph *t = realloc(f->g, nc * sizeof *t); if(!t) return NULL;
        f->g = t; f->cap = nc;
    }
    g = &f->g[f->n++]; memset(g, 0, sizeof *g); g->idx = idx; return g;
}

SHAPI VGFont vgCreateFont(VGint hint){
    (void)hint;
    if(hint < 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    SHFont *f = calloc(1, sizeof *f);
    if(!f){ seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    VGFont h = h_new(f, K_FONT);
    if(h == VG_INVALID_HANDLE){ free(f); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return h;
}
SHAPI void vgDestroyFont(VGFont h){
    SHFont *f = h_get(h, K_FONT);
    if(!f){ seterr(VG_BAD_HANDLE_ERROR); return; }
    for(int i = 0; i < f->n; i++) glyph_free(&f->g[i]);
    h_free(h); free(f->g); free(f);
}

SHAPI void vgSetGlyphToPath(VGFont fh, VGuint idx, VGPath ph, VGboolean hinted, const VGfloat origin[2], const VGfloat esc[2]){
    (void)hinted;
    SHFont *f = h_get(fh, K_FONT);
    if(!f){ seterr(VG_BAD_HANDLE_ERROR); return; }
    SHPath *src = NULL;
    if(ph != VG_INVALID_HANDLE){ src = h_get(ph, K_PATH); if(!src){ seterr(VG_BAD_HANDLE_ERROR); return; } }
    if(!origin || !esc || ((uintptr_t)origin & 3) || ((uintptr_t)esc & 3)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    SHPath *cp = src ? path_copy(src) : NULL;
    if(src && !cp){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    SHGlyph *g = glyph_slot(f, idx);
    if(!g){ path_free(cp); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    g->kind = 1; g->path = cp;
    g->origin[0] = origin[0]; g->origin[1] = origin[1]; g->esc[0] = esc[0]; g->esc[1] = esc[1];
}

SHAPI void vgSetGlyphToImage(VGFont fh, VGuint idx, VGImage ih, const VGfloat origin[2], const VGfloat esc[2]){
    SHFont *f = h_get(fh, K_FONT); SHImage *src = h_get(ih, K_IMAGE);
    if(!f || (!src && ih != VG_INVALID_HANDLE)){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!origin || !esc || ((uintptr_t)origin & 3) || ((uintptr_t)esc & 3)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    SHImage *cp = NULL;
    if(src){                                                    /* the glyph owns a private copy */
        cp = img_new(src->fmt, src->w, src->h, src->quality);
        uint8_t *buf = cp ? malloc((size_t)src->w * src->h * 4) : NULL;
        if(!cp || !buf){ img_release(cp); free(buf); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
        tex_read(src, 0, 0, src->w, src->h, buf); tex_write(cp, 0, 0, src->w, src->h, buf); free(buf);
    }
    SHGlyph *g = glyph_slot(f, idx);
    if(!g){ img_release(cp); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    g->kind = 2; g->img = cp;
    g->origin[0] = origin[0]; g->origin[1] = origin[1]; g->esc[0] = esc[0]; g->esc[1] = esc[1];
}

SHAPI void vgClearGlyph(VGFont fh, VGuint idx){
    SHFont *f = h_get(fh, K_FONT);
    if(!f){ seterr(VG_BAD_HANDLE_ERROR); return; }
    SHGlyph *g = glyph_find(f, idx);
    if(!g){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    glyph_free(g); *g = f->g[--f->n];
}

/* draws one glyph at VG_GLYPH_ORIGIN and advances the origin by its escapement */
static void glyph_draw(const SHGlyph *g, VGbitfield modes){
    float tx = C->gorigin[0] - g->origin[0], ty = C->gorigin[1] - g->origin[1];
    VGfloat T[9] = { 1,0,0, 0,1,0, tx,ty,1 }, M[9];
    mat_mul(C->m[4], T, M);                                      /* GLYPH_USER_TO_SURFACE * T */
    if(g->kind == 1 && g->path){ draw_begin(1, 1); path_draw_core(g->path, modes, M); draw_end(); }
    else if(g->kind == 2 && g->img) draw_img(g->img, M, 0, 0, (float)g->img->w, (float)g->img->h, 1, 1, C->gi[VG_IMAGE_MODE - GI_BASE]);
    C->gorigin[0] += g->esc[0]; C->gorigin[1] += g->esc[1];
}

static int modes_ok(VGbitfield m){ return (m & (VG_FILL_PATH | VG_STROKE_PATH)) && !(m & ~(VGbitfield)(VG_FILL_PATH | VG_STROKE_PATH)); }

SHAPI void vgDrawGlyph(VGFont fh, VGuint idx, VGbitfield modes, VGboolean autohint){
    (void)autohint;
    SHFont *f = h_get(fh, K_FONT);
    if(!f){ seterr(VG_BAD_HANDLE_ERROR); return; }
    SHGlyph *g = glyph_find(f, idx);
    if(!g || (g->kind == 1 && !modes_ok(modes) && g->path)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(C) glyph_draw(g, modes);
}
SHAPI void vgDrawGlyphs(VGFont fh, VGint n, const VGuint *idx, const VGfloat *adjx, const VGfloat *adjy,
                        VGbitfield modes, VGboolean autohint){
    (void)autohint;
    SHFont *f = h_get(fh, K_FONT);
    if(!f){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(n <= 0 || !idx || ((uintptr_t)idx & 3) || !modes_ok(modes) ||
       (adjx && ((uintptr_t)adjx & 3)) || (adjy && ((uintptr_t)adjy & 3))){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    for(int i = 0; i < n; i++) if(!glyph_find(f, idx[i])){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    for(int i = 0; i < n; i++){
        glyph_draw(glyph_find(f, idx[i]), modes);
        if(adjx) C->gorigin[0] += adjx[i];
        if(adjy) C->gorigin[1] += adjy[i];
    }
}
