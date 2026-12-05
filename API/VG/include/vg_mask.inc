/* Masking: a surface-sized R8 mask (mask_tex[0]) multiplied into every draw when VG_MASKING is on,
 * mask layers, and the vgMask / vgRenderToMask operations. Included by libOpenVG_shim.c. */

typedef struct { GLint fbo, vp[4], scis, act, vao, prog; } FboSave;

static void mtex_init(GLuint tex, int w, int h, const void *data){
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void mask_target_begin(int which, FboSave *s){
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s->fbo); glGetIntegerv(GL_VIEWPORT, s->vp);
    s->scis = glIsEnabled(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, C->mask_fbo[which]);
    glViewport(0, 0, C->w, C->h); glDisable(GL_SCISSOR_TEST);
}
static void mask_target_end(const FboSave *s){
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s->fbo);
    glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
    if(s->scis) glEnable(GL_SCISSOR_TEST);
}

static void mask_create(void){
    GLint tb = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &tb);
    glGenTextures(2, C->mask_tex); glGenFramebuffers(2, C->mask_fbo);
    FboSave s; s.fbo = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s.fbo);
    for(int i = 0; i < 2; i++){
        mtex_init(C->mask_tex[i], C->w, C->h, NULL);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, C->mask_fbo[i]);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, C->mask_tex[i], 0);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, C->mask_fbo[0]);     /* mask starts as "everything passes" */
    glDisable(GL_SCISSOR_TEST); glClearColor(1, 1, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s.fbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tb);
}
static void mask_destroy(void){
    glDeleteTextures(2, C->mask_tex); glDeleteFramebuffers(2, C->mask_fbo);
    C->mask_tex[0] = C->mask_tex[1] = C->mask_fbo[0] = C->mask_fbo[1] = 0;
}

static void mask_fill_region(int x, int y, int w, int h, float v){
    FboSave s; mask_target_begin(0, &s);
    glEnable(GL_SCISSOR_TEST); glScissor(x, y, w, h);
    glClearColor(v, v, v, v); glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    mask_target_end(&s);
}

/* mask = op(mask, src) over the surface rect (x,y,w,h). src pixel = (frag - off) / (1/inv). */
static void mask_combine(GLuint src, float ox, float oy, float ix, float iy, int chan, int op,
                         int x, int y, int w, int h){
    FboSave s; mask_target_begin(0, &s);
    GLint vao = 0, act = 0, tb = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao); glGetIntegerv(GL_ACTIVE_TEXTURE, &act);
    glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D, &tb);
    glBindVertexArray(C->vao); glUseProgram(C->mprog);
    glUniform2f(C->um_vp, (float)C->w, (float)C->h);
    glUniform2f(C->um_off, ox, oy); glUniform2f(C->um_inv, ix, iy); glUniform1i(C->um_chan, chan);
    glBindTexture(GL_TEXTURE_2D, src);
    switch(op){
    case VG_UNION_MASK:     glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR); break;
    case VG_INTERSECT_MASK: glEnable(GL_BLEND); glBlendFunc(GL_ZERO, GL_SRC_COLOR); break;
    case VG_SUBTRACT_MASK:  glEnable(GL_BLEND); glBlendFunc(GL_ZERO, GL_ONE_MINUS_SRC_COLOR); break;
    default:                glDisable(GL_BLEND); break;                      /* SET */
    }
    float q[12] = { (float)x, (float)y, (float)(x+w), (float)y, (float)(x+w), (float)(y+h),
                    (float)x, (float)y, (float)(x+w), (float)(y+h), (float)x, (float)(y+h) };
    glBindBuffer(GL_ARRAY_BUFFER, C->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tb);
    glActiveTexture((GLenum)act); glBindVertexArray((GLuint)vao);
    mask_target_end(&s);
}

SHAPI void vgMask(VGHandle mask, VGMaskOperation op, VGint x, VGint y, VGint w, VGint h){
    if(!C) return;
    if(op < VG_CLEAR_MASK || op > VG_SUBTRACT_MASK || w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(op == VG_CLEAR_MASK || op == VG_FILL_MASK){ mask_fill_region(x, y, w, h, op == VG_FILL_MASK ? 1.f : 0.f); return; }
    SHMask *ml = h_get(mask, K_MASK); SHImage *im = h_get(mask, K_IMAGE);
    if(!ml && !im){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(ml){
        if(w > ml->w || h > ml->h){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        mask_combine(ml->tex, (float)x, (float)y, 1.f / ml->w, 1.f / ml->h, 0, op, x, y, w, h);
    } else {
        if(w > im->w || h > im->h){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        mask_combine(im->t->id, (float)(x - im->x), (float)(y - im->y), 1.f / im->t->w, 1.f / im->t->h, 1, op, x, y, w, h);
    }
}

SHAPI void vgRenderToMask(VGPath ph, VGbitfield modes, VGMaskOperation op){
    SHPath *p = h_get(ph, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!C) return;
    if(!(modes & (VG_FILL_PATH | VG_STROKE_PATH)) || (modes & ~(VGbitfield)(VG_FILL_PATH | VG_STROKE_PATH)) ||
       op < VG_CLEAR_MASK || op > VG_SUBTRACT_MASK){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(op == VG_CLEAR_MASK || op == VG_FILL_MASK){ mask_fill_region(0, 0, C->w, C->h, op == VG_FILL_MASK ? 1.f : 0.f); return; }
    /* 1. coverage of the path into the temporary mask (white where covered) */
    FboSave s; mask_target_begin(1, &s);
    glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
    int sc = C->scissoring; C->scissoring = 0; g_to_mask = 1;
    draw_begin(0, 0); path_draw_core(p, modes, C->m[0]); draw_end();
    g_to_mask = 0; C->scissoring = sc;
    mask_target_end(&s);
    /* 2. combine with the real mask */
    mask_combine(C->mask_tex[1], 0, 0, 1.f / C->w, 1.f / C->h, 0, op, 0, 0, C->w, C->h);
}

SHAPI VGMaskLayer vgCreateMaskLayer(VGint w, VGint h){
    if(!C) return VG_INVALID_HANDLE;
    if(w <= 0 || h <= 0 || w > C->max_tex || h > C->max_tex){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    SHMask *m = calloc(1, sizeof *m); uint8_t *ones = malloc((size_t)w * h);
    if(!m || !ones){ free(m); free(ones); seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    memset(ones, 255, (size_t)w * h);
    PixSave s; pix_begin(&s);
    glGenTextures(1, &m->tex); mtex_init(m->tex, w, h, ones);
    pix_end(&s); free(ones);
    m->w = w; m->h = h;
    VGMaskLayer hd = h_new(m, K_MASK);
    if(hd == VG_INVALID_HANDLE){ glDeleteTextures(1, &m->tex); free(m); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return hd;
}
SHAPI void vgDestroyMaskLayer(VGMaskLayer h){
    SHMask *m = h_get(h, K_MASK);
    if(!m){ seterr(VG_BAD_HANDLE_ERROR); return; }
    h_free(h); glDeleteTextures(1, &m->tex); free(m);
}
SHAPI void vgFillMaskLayer(VGMaskLayer h, VGint x, VGint y, VGint w, VGint hh, VGfloat value){
    SHMask *m = h_get(h, K_MASK);
    if(!m){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(value < 0 || value > 1 || x < 0 || y < 0 || w <= 0 || hh <= 0 || x + w > m->w || y + hh > m->h){
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    uint8_t *buf = malloc((size_t)w * hh);
    if(!buf){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    memset(buf, (int)(value * 255.f + 0.5f), (size_t)w * hh);
    PixSave s; pix_begin(&s);
    glBindTexture(GL_TEXTURE_2D, m->tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, hh, GL_RED, GL_UNSIGNED_BYTE, buf);
    pix_end(&s); free(buf);
}
SHAPI void vgCopyMask(VGMaskLayer h, VGint sx, VGint sy, VGint dx, VGint dy, VGint w, VGint hh){
    SHMask *m = h_get(h, K_MASK);
    if(!m){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!C) return;
    if(w <= 0 || hh <= 0 || sx < 0 || sy < 0 || sx + w > C->w || sy + hh > C->h ||
       dx < 0 || dy < 0 || dx + w > m->w || dy + hh > m->h){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    PixSave s; pix_begin(&s);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, C->mask_fbo[0]);
    glBindTexture(GL_TEXTURE_2D, m->tex);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, dx, dy, sx, sy, w, hh);
    pix_end(&s);
}
