/* VGImage, pixel transfer and pattern paint. Included by libOpenVG_shim.c.
 *
 * Images are RGBA8 textures holding straight (non-premultiplied) colour. Child images share the
 * parent's texture. The shim does not convert between linear and sRGB: "l" and "s" formats of the
 * same layout are stored identically. 1-bit and 4-bit formats (BW_1, A_1, A_4) are not supported. */

/* ================= format conversion (pure CPU) ================= */
typedef struct { int bpp, ncomp, wb[4], ord[4], hasA, pre, lum, aonly; } FDesc;

static int fmt_desc(int f, FDesc *d){
    static const int o_rgba[4] = {0,1,2,3}, o_argb[4] = {3,0,1,2}, o_bgra[4] = {2,1,0,3}, o_abgr[4] = {3,2,1,0};
    if(f < 0 || (f & ~0xFF)) return 0;
    int b = f & 0x3F, af = (f >> 6) & 1, bgr = (f >> 7) & 1;
    memset(d, 0, sizeof *d);
    d->hasA = 1; d->pre = (b == 2 || b == 9);
    switch(b){
    case 0: case 7: d->hasA = 0; /* fallthrough */
    case 1: case 8: case 2: case 9:
        d->bpp = 4; d->ncomp = 4; d->wb[0] = d->wb[1] = d->wb[2] = d->wb[3] = 8; break;
    case 3:
        if(af) return 0;
        d->bpp = 2; d->ncomp = 3; d->wb[0] = 5; d->wb[1] = 6; d->wb[2] = 5; d->hasA = 0;
        d->ord[0] = bgr ? 2 : 0; d->ord[1] = 1; d->ord[2] = bgr ? 0 : 2; return 1;
    case 4: d->bpp = 2; d->ncomp = 4; d->wb[0] = d->wb[1] = d->wb[2] = 5; d->wb[3] = 1; break;
    case 5: d->bpp = 2; d->ncomp = 4; d->wb[0] = d->wb[1] = d->wb[2] = d->wb[3] = 4; break;
    case 6: case 10: if(f & 0xC0) return 0; d->bpp = 1; d->lum = 1; d->hasA = 0; return 1;
    case 11:         if(f & 0xC0) return 0; d->bpp = 1; d->aonly = 1; return 1;
    default: return 0;
    }
    memcpy(d->ord, af ? (bgr ? o_abgr : o_argb) : (bgr ? o_bgra : o_rgba), sizeof d->ord);
    return 1;
}

static void px_decode(const FDesc *d, const uint8_t *p, uint8_t *out){
    uint32_t w = 0;
    if(d->bpp == 4) memcpy(&w, p, 4); else if(d->bpp == 2){ uint16_t v; memcpy(&v, p, 2); w = v; } else w = p[0];
    if(d->lum){ out[0] = out[1] = out[2] = (uint8_t)w; out[3] = 255; return; }
    if(d->aonly){ out[0] = out[1] = out[2] = 255; out[3] = (uint8_t)w; return; }
    out[0] = out[1] = out[2] = 0; out[3] = 255;
    int shift = d->bpp * 8;
    for(int i = 0; i < d->ncomp; i++){
        int ch = d->ord[i], bits = d->wb[ch];
        shift -= bits;
        uint32_t v = (w >> shift) & ((1u << bits) - 1u);
        if(ch == 3 && !d->hasA) continue;                          /* X channel */
        out[ch] = (uint8_t)((v * 255u + ((1u << bits) - 1u) / 2u) / ((1u << bits) - 1u));
    }
    if(d->pre){
        if(out[3] == 0){ out[0] = out[1] = out[2] = 0; }
        else for(int k = 0; k < 3; k++){ unsigned c = (out[k] * 255u + out[3] / 2u) / out[3]; out[k] = c > 255 ? 255 : (uint8_t)c; }
    }
}

static void px_encode(const FDesc *d, const uint8_t *in, uint8_t *p){
    uint8_t c[4] = { in[0], in[1], in[2], in[3] };
    if(d->lum){ p[0] = (uint8_t)(0.2126f*c[0] + 0.7152f*c[1] + 0.0722f*c[2] + 0.5f); return; }
    if(d->aonly){ p[0] = c[3]; return; }
    if(d->pre) for(int k = 0; k < 3; k++) c[k] = (uint8_t)((c[k] * c[3] + 127u) / 255u);
    uint32_t w = 0; int shift = d->bpp * 8;
    for(int i = 0; i < d->ncomp; i++){
        int ch = d->ord[i], bits = d->wb[ch];
        shift -= bits;
        uint32_t v = (ch == 3 && !d->hasA) ? ((1u << bits) - 1u)
                   : ((uint32_t)c[ch] * ((1u << bits) - 1u) + 127u) / 255u;
        w |= v << shift;
    }
    if(d->bpp == 4) memcpy(p, &w, 4); else if(d->bpp == 2){ uint16_t v = (uint16_t)w; memcpy(p, &v, 2); } else p[0] = (uint8_t)w;
}

static void rows_to_rgba(const void *src, int stride, const FDesc *d, int w, int h, uint8_t *out){
    for(int y = 0; y < h; y++){
        const uint8_t *row = (const uint8_t*)src + (ptrdiff_t)y * stride;
        for(int x = 0; x < w; x++) px_decode(d, row + x * d->bpp, out + ((size_t)y * w + x) * 4);
    }
}
static void rgba_to_rows(const uint8_t *in, const FDesc *d, int w, int h, void *dst, int stride){
    for(int y = 0; y < h; y++){
        uint8_t *row = (uint8_t*)dst + (ptrdiff_t)y * stride;
        for(int x = 0; x < w; x++) px_encode(d, in + ((size_t)y * w + x) * 4, row + x * d->bpp);
    }
}
static void rgba_unpremul(uint8_t *p, size_t n){
    for(size_t i = 0; i < n; i++, p += 4){
        if(!p[3]){ p[0] = p[1] = p[2] = 0; continue; }
        for(int k = 0; k < 3; k++){ unsigned c = (p[k] * 255u + p[3] / 2u) / p[3]; p[k] = c > 255 ? 255 : (uint8_t)c; }
    }
}

/* ================= GL helpers ================= */
typedef struct { GLint pa, pr, ua, ur, rfb, tb; } PixSave;
static void pix_begin(PixSave *s){
    glGetIntegerv(GL_PACK_ALIGNMENT, &s->pa);   glGetIntegerv(GL_PACK_ROW_LENGTH, &s->pr);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &s->ua); glGetIntegerv(GL_UNPACK_ROW_LENGTH, &s->ur);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s->rfb); glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->tb);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);   glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1); glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}
static void pix_end(const PixSave *s){
    glPixelStorei(GL_PACK_ALIGNMENT, s->pa);   glPixelStorei(GL_PACK_ROW_LENGTH, s->pr);
    glPixelStorei(GL_UNPACK_ALIGNMENT, s->ua); glPixelStorei(GL_UNPACK_ROW_LENGTH, s->ur);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)s->rfb); glBindTexture(GL_TEXTURE_2D, (GLuint)s->tb);
}

static void tex_read(const SHImage *im, int x, int y, int w, int h, uint8_t *rgba){
    PixSave s; pix_begin(&s);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, C->fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im->t->id, 0);
    glReadPixels(im->x + x, im->y + y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    pix_end(&s);
}
static void tex_write(const SHImage *im, int x, int y, int w, int h, const uint8_t *rgba){
    PixSave s; pix_begin(&s);
    glBindTexture(GL_TEXTURE_2D, im->t->id);
    glTexSubImage2D(GL_TEXTURE_2D, 0, im->x + x, im->y + y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    pix_end(&s);
}

/* ================= image objects ================= */
static SHImage *img_new(int fmt, int w, int h, int quality){
    SHImage *im = calloc(1, sizeof *im); SHTex *t = calloc(1, sizeof *t);
    uint8_t *zero = calloc((size_t)w * h, 4);
    if(!im || !t || !zero){ free(im); free(t); free(zero); return NULL; }
    PixSave s; pix_begin(&s);
    glGenTextures(1, &t->id); glBindTexture(GL_TEXTURE_2D, t->id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, zero);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    pix_end(&s);
    free(zero);
    t->w = w; t->h = h; t->refs = 1;
    im->t = t; im->w = w; im->h = h; im->fmt = fmt; im->quality = quality;
    return im;
}
static void img_release(SHImage *im){
    if(!im) return;
    if(--im->t->refs == 0){ glDeleteTextures(1, &im->t->id); free(im->t); }
    free(im);
}

SHAPI VGImage vgCreateImage(VGImageFormat f, VGint w, VGint h, VGbitfield q){
    if(!C) return VG_INVALID_HANDLE;
    FDesc d;
    if(!fmt_desc(f, &d)){ seterr(VG_UNSUPPORTED_IMAGE_FORMAT_ERROR); return VG_INVALID_HANDLE; }
    VGbitfield all = VG_IMAGE_QUALITY_NONANTIALIASED | VG_IMAGE_QUALITY_FASTER | VG_IMAGE_QUALITY_BETTER;
    if(w <= 0 || h <= 0 || !q || (q & ~all) || w > C->max_tex || h > C->max_tex){
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    SHImage *im = img_new(f, w, h, (int)q);
    if(!im){ seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    VGImage hd = h_new(im, K_IMAGE);
    if(hd == VG_INVALID_HANDLE){ img_release(im); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return hd;
}
SHAPI void vgDestroyImage(VGImage h){
    SHImage *im = h_get(h, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(C) for(VGuint i = 1; i < hn; i++)                 /* paints that use it as a pattern */
        if(htab[i].kind == K_PAINT && ((SHPaint*)htab[i].p)->pattern == h) ((SHPaint*)htab[i].p)->pattern = VG_INVALID_HANDLE;
    h_free(h); img_release(im);
}
SHAPI VGImage vgChildImage(VGImage parent, VGint x, VGint y, VGint w, VGint h){
    SHImage *p = h_get(parent, K_IMAGE);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return VG_INVALID_HANDLE; }
    if(x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > p->w || y + h > p->h){
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    SHImage *c = calloc(1, sizeof *c);
    if(!c){ seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    *c = *p; c->x = p->x + x; c->y = p->y + y; c->w = w; c->h = h; c->parent = parent;
    c->t->refs++;
    VGImage hd = h_new(c, K_IMAGE);
    if(hd == VG_INVALID_HANDLE){ img_release(c); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return hd;
}

SHAPI int vg_shim_image_export(VGImage h, unsigned *tex){
    SHImage *im = h_get(h, K_IMAGE);
    if(!im) return -1;
    if(im->parent != VG_INVALID_HANDLE) return -2;
    *tex = im->t->id;
    return 0;
}

SHAPI VGImage vgGetParent(VGImage h){
    SHImage *im = h_get(h, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return VG_INVALID_HANDLE; }
    return (im->parent && h_get(im->parent, K_IMAGE)) ? im->parent : h;
}

/* intersect [x,x+w) x [y,y+h) with the image; returns 0 if empty */
static int img_clip(const SHImage *im, int *x, int *y, int *w, int *h){
    int x0 = *x < 0 ? 0 : *x, y0 = *y < 0 ? 0 : *y;
    int x1 = (*x + *w > im->w) ? im->w : *x + *w, y1 = (*y + *h > im->h) ? im->h : *y + *h;
    if(x1 <= x0 || y1 <= y0) return 0;
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0; return 1;
}

SHAPI void vgClearImage(VGImage hd, VGint x, VGint y, VGint w, VGint h){
    SHImage *im = h_get(hd, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!img_clip(im, &x, &y, &w, &h)) return;
    uint8_t c[4]; for(int k = 0; k < 4; k++) c[k] = (uint8_t)(C->clear[k] * 255.f + 0.5f);
    uint8_t *buf = malloc((size_t)w * h * 4);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    for(size_t i = 0; i < (size_t)w * h; i++) memcpy(buf + i*4, c, 4);
    tex_write(im, x, y, w, h, buf); free(buf);
}

static int data_ok(const void *data, const FDesc *d){ return data && ((uintptr_t)data % (uintptr_t)d->bpp) == 0; }

SHAPI void vgImageSubData(VGImage hd, const void *data, VGint stride, VGImageFormat f, VGint x, VGint y, VGint w, VGint h){
    SHImage *im = h_get(hd, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    FDesc d; if(!fmt_desc(f, &d)){ seterr(VG_UNSUPPORTED_IMAGE_FORMAT_ERROR); return; }
    if(w <= 0 || h <= 0 || !data_ok(data, &d) || (stride % d.bpp)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    int ox = x, oy = y;
    if(!img_clip(im, &x, &y, &w, &h)) return;
    const uint8_t *src = (const uint8_t*)data + (ptrdiff_t)(y - oy) * stride + (ptrdiff_t)(x - ox) * d.bpp;
    uint8_t *buf = malloc((size_t)w * h * 4);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    rows_to_rgba(src, stride, &d, w, h, buf);
    tex_write(im, x, y, w, h, buf); free(buf);
}
SHAPI void vgGetImageSubData(VGImage hd, void *data, VGint stride, VGImageFormat f, VGint x, VGint y, VGint w, VGint h){
    SHImage *im = h_get(hd, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    FDesc d; if(!fmt_desc(f, &d)){ seterr(VG_UNSUPPORTED_IMAGE_FORMAT_ERROR); return; }
    if(w <= 0 || h <= 0 || !data_ok(data, &d) || (stride % d.bpp)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    int ox = x, oy = y;
    if(!img_clip(im, &x, &y, &w, &h)) return;
    uint8_t *dst = (uint8_t*)data + (ptrdiff_t)(y - oy) * stride + (ptrdiff_t)(x - ox) * d.bpp;
    uint8_t *buf = malloc((size_t)w * h * 4);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    tex_read(im, x, y, w, h, buf);
    rgba_to_rows(buf, &d, w, h, dst, stride); free(buf);
}

SHAPI void vgCopyImage(VGImage dh, VGint dx, VGint dy, VGImage sh, VGint sx, VGint sy, VGint w, VGint h, VGboolean dither){
    (void)dither;
    SHImage *dst = h_get(dh, K_IMAGE), *src = h_get(sh, K_IMAGE);
    if(!dst || !src){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    /* clip the source rect, then the destination rect, keeping both aligned */
    int x0 = sx, y0 = sy, cw = w, ch = h;
    if(!img_clip(src, &x0, &y0, &cw, &ch)) return;
    dx += x0 - sx; dy += y0 - sy; sx = x0; sy = y0;
    int ddx = dx, ddy = dy; int ow = cw, oh = ch;
    if(!img_clip(dst, &ddx, &ddy, &cw, &ch)) return;
    sx += ddx - dx; sy += ddy - dy; (void)ow; (void)oh;
    uint8_t *buf = malloc((size_t)cw * ch * 4);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    tex_read(src, sx, sy, cw, ch, buf);
    tex_write(dst, ddx, ddy, cw, ch, buf); free(buf);
}

/* ================= drawing images ================= */
/* Draws the rectangle (rx,ry,rw,rh) of image `im` (image-local pixels) through matrix M. */
static void draw_img(const SHImage *im, const VGfloat *M, float rx, float ry, float rw, float rh,
                     int blend, int masked, int mode){
    float q[12] = { rx, ry,  rx+rw, ry,  rx+rw, ry+rh,   rx, ry,  rx+rw, ry+rh,  rx, ry+rh };
    draw_begin(blend, masked);
    glUniformMatrix3fv(C->u.M, 1, GL_FALSE, M);
    if(mode == VG_DRAW_IMAGE_MULTIPLY){ bind_paint(C->fill_paint, 2); glUniform1i(C->u.imode, 2); }
    else { VGfloat id[9]; ident(id); glUniformMatrix3fv(C->u.PI, 1, GL_FALSE, id);
           static const float white[4] = {1, 1, 1, 1}; bind_solid(white); glUniform1i(C->u.imode, 1); }
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, im->t->id); tex_filter();
    glUniform2f(C->u.ioff, (float)im->x, (float)im->y);
    glUniform2f(C->u.itex, (float)im->t->w, (float)im->t->h);
    glBindBuffer(GL_ARRAY_BUFFER, C->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    for(int pi = 0; pi < npass(); pi++) if(set_pass(pi)) glDrawArrays(GL_TRIANGLES, 0, 6);
    draw_end();
}

SHAPI void vgDrawImage(VGImage hd){
    SHImage *im = h_get(hd, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!C) return;
    draw_img(im, C->m[1], 0, 0, (float)im->w, (float)im->h, 1, 1, C->gi[VG_IMAGE_MODE - GI_BASE]);
}

SHAPI void vgPaintPattern(VGPaint ph, VGImage img){
    SHPaint *p = h_get(ph, K_PAINT);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(img != VG_INVALID_HANDLE && !h_get(img, K_IMAGE)){ seterr(VG_BAD_HANDLE_ERROR); return; }
    p->pattern = img;
}

/* ================= pixels of the drawing surface ================= */
static int surf_clip(int *dx, int *dy, int *sx, int *sy, int *w, int *h, int sw, int sh){
    /* clip against the surface rect [0,sw)x[0,sh) on the "d" side, keeping the "s" side aligned */
    if(*dx < 0){ *sx -= *dx; *w += *dx; *dx = 0; }
    if(*dy < 0){ *sy -= *dy; *h += *dy; *dy = 0; }
    if(*dx + *w > sw) *w = sw - *dx;
    if(*dy + *h > sh) *h = sh - *dy;
    return *w > 0 && *h > 0;
}

SHAPI void vgSetPixels(VGint dx, VGint dy, VGImage sh, VGint sx, VGint sy, VGint w, VGint h){
    SHImage *im = h_get(sh, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    int cx = sx, cy = sy, cw = w, ch = h;
    if(!img_clip(im, &cx, &cy, &cw, &ch)) return;
    dx += cx - sx; dy += cy - sy; sx = cx; sy = cy; w = cw; h = ch;
    VGfloat M[9] = {1,0,0, 0,1,0, (float)(dx - sx), (float)(dy - sy), 1};
    draw_img(im, M, (float)sx, (float)sy, (float)w, (float)h, 0, 0, VG_DRAW_IMAGE_NORMAL);
}

SHAPI void vgWritePixels(const void *data, VGint stride, VGImageFormat f, VGint dx, VGint dy, VGint w, VGint h){
    FDesc d; if(!fmt_desc(f, &d)){ seterr(VG_UNSUPPORTED_IMAGE_FORMAT_ERROR); return; }
    if(w <= 0 || h <= 0 || !data_ok(data, &d) || (stride % d.bpp)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    SHImage *tmp = img_new(f, w, h, VG_IMAGE_QUALITY_NONANTIALIASED);
    uint8_t *buf = malloc((size_t)w * h * 4);
    if(!tmp || !buf){ img_release(tmp); free(buf); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    rows_to_rgba(data, stride, &d, w, h, buf);
    tex_write(tmp, 0, 0, w, h, buf); free(buf);
    VGfloat M[9] = {1,0,0, 0,1,0, (float)dx, (float)dy, 1};
    draw_img(tmp, M, 0, 0, (float)w, (float)h, 0, 0, VG_DRAW_IMAGE_NORMAL);
    img_release(tmp);
}

/* reads surface pixels (premultiplied) and converts them to straight RGBA */
static int surf_read(int sx, int sy, int w, int h, uint8_t *rgba){
    PixSave s; pix_begin(&s);
    glReadPixels(sx, sy, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    pix_end(&s);
    rgba_unpremul(rgba, (size_t)w * h);
    return 1;
}

SHAPI void vgGetPixels(VGImage dh, VGint dx, VGint dy, VGint sx, VGint sy, VGint w, VGint h){
    SHImage *im = h_get(dh, K_IMAGE);
    if(!im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    /* clip to the surface (source side) and to the image (destination side) */
    if(!surf_clip(&sx, &sy, &dx, &dy, &w, &h, C->w, C->h)) return;
    int cx = dx, cy = dy;
    if(!img_clip(im, &cx, &cy, &w, &h)) return;
    sx += cx - dx; sy += cy - dy; dx = cx; dy = cy;
    uint8_t *buf = malloc((size_t)w * h * 4);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    surf_read(sx, sy, w, h, buf);
    tex_write(im, dx, dy, w, h, buf); free(buf);
}

SHAPI void vgReadPixels(void *data, VGint stride, VGImageFormat f, VGint sx, VGint sy, VGint w, VGint h){
    FDesc d; if(!fmt_desc(f, &d)){ seterr(VG_UNSUPPORTED_IMAGE_FORMAT_ERROR); return; }
    if(w <= 0 || h <= 0 || !data_ok(data, &d) || (stride % d.bpp)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    int ox = sx, oy = sy, dx = 0, dy = 0;
    if(!surf_clip(&sx, &sy, &dx, &dy, &w, &h, C->w, C->h)) return;
    (void)ox; (void)oy;
    uint8_t *dst = (uint8_t*)data + (ptrdiff_t)(sy - oy) * stride + (ptrdiff_t)(sx - ox) * d.bpp;
    uint8_t *buf = malloc((size_t)w * h * 4);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    surf_read(sx, sy, w, h, buf);
    rgba_to_rows(buf, &d, w, h, dst, stride); free(buf);
}

SHAPI void vgCopyPixels(VGint dx, VGint dy, VGint sx, VGint sy, VGint w, VGint h){
    if(w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    if(!surf_clip(&sx, &sy, &dx, &dy, &w, &h, C->w, C->h)) return;
    uint8_t *buf = malloc((size_t)w * h * 4);
    SHImage *tmp = buf ? img_new(VG_sRGBA_8888, w, h, VG_IMAGE_QUALITY_NONANTIALIASED) : NULL;
    if(!buf || !tmp){ free(buf); img_release(tmp); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    surf_read(sx, sy, w, h, buf);
    tex_write(tmp, 0, 0, w, h, buf); free(buf);
    VGfloat M[9] = {1,0,0, 0,1,0, (float)dx, (float)dy, 1};
    draw_img(tmp, M, 0, 0, (float)w, (float)h, 0, 0, VG_DRAW_IMAGE_NORMAL);
    img_release(tmp);
}

SHAPI VGHardwareQueryResult vgHardwareQuery(VGHardwareQueryType key, VGint setting){
    if(key == VG_IMAGE_FORMAT_QUERY){ FDesc d; if(!fmt_desc(setting, &d)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_HARDWARE_UNACCELERATED; } }
    else if(key == VG_PATH_DATATYPE_QUERY){
        if(setting < VG_PATH_DATATYPE_S_8 || setting > VG_PATH_DATATYPE_F){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_HARDWARE_UNACCELERATED; } }
    else { seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_HARDWARE_UNACCELERATED; }
    return VG_HARDWARE_ACCELERATED;
}
