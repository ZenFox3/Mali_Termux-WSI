/* Khronos OpenVG extensions from vgext.h. Included by libOpenVG_shim.c.
 *
 *   VG_KHR_EGL_image              vgCreateEGLImageTargetKHR
 *   VG_KHR_iterative_average_blur vgIterativeAverageBlurKHR
 *   VG_KHR_advanced_blending      VG_BLEND_*_KHR (the shader part of it lives here) */

/* ================= VG_KHR_advanced_blending: the program that reads the destination ================= */
static int has_ext(const char *ex, const char *name){
    if(!ex) return 0;
    size_t l = strlen(name);
    for(const char *p = ex; (p = strstr(p, name)); p += l)
        if((p == ex || p[-1] == ' ') && (p[l] == ' ' || p[l] == 0)) return 1;
    return 0;
}

static int adv_ready(void){
    if(C->adv_state) return C->adv_state > 0;
    static const char *extra_fetch = "#extension GL_ARM_shader_framebuffer_fetch : require\n#define ADV 1\n";
    static const char *extra_copy  = "#define ADV 1\n#define DSTTEX 1\n";
    int fetch = has_ext((const char*)glGetString(GL_EXTENSIONS), "GL_ARM_shader_framebuffer_fetch");
    int variants[2], nv = 0;
    if(fetch) variants[nv++] = 1;
    variants[nv++] = 0;
    for(int i = 0; i < nv && !C->aprog; i++){
        const char *fsp[3] = { "#version 300 es\n", variants[i] ? extra_fetch : extra_copy, FS_BODY };
        int ok = 0; GLuint p = mk_prog_n(VS, 3, fsp, &ok);
        if(ok){ C->aprog = p; C->adv_fetch = variants[i]; } else glDeleteProgram(p);
    }
    if(!C->aprog){ C->adv_state = -1; return 0; }
    load_uloc(&C->ul[1], C->aprog);
    glUseProgram(C->aprog);
    glUniform1i(C->ul[1].pat, 0); glUniform1i(C->ul[1].img, 1); glUniform1i(C->ul[1].mask, 2);
    if(C->ul[1].dsttex >= 0) glUniform1i(C->ul[1].dsttex, 3);
    C->adv_state = 1;
    return 1;
}

/* snapshot of the surface for the variant without framebuffer fetch */
static void adv_copy_dst(void){
    GLint dfb = 0, rfb = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dfb); glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb);
    glActiveTexture(GL_TEXTURE3);
    if(!C->dst_tex){
        glGenTextures(1, &C->dst_tex); glBindTexture(GL_TEXTURE_2D, C->dst_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, C->w, C->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else glBindTexture(GL_TEXTURE_2D, C->dst_tex);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)dfb);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, C->w, C->h);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)rfb);
}

static void adv_destroy(void){
    if(C->aprog){ glDeleteProgram(C->aprog); C->aprog = 0; }
    if(C->dst_tex){ glDeleteTextures(1, &C->dst_tex); C->dst_tex = 0; }
    C->adv_state = 0;
}

/* ================= VG_KHR_EGL_image ================= */
#ifndef GL_TEXTURE_WIDTH
#define GL_TEXTURE_WIDTH  0x1000
#define GL_TEXTURE_HEIGHT 0x1001
#endif

/* The VGImage shares the EGLImage's storage (through GL_OES_EGL_image). Its contents are treated as
 * straight-alpha RGBA, like every other image. The size comes from glGetTexLevelParameteriv (GLES 3.1+). */
SHAPI VGImage vgCreateEGLImageTargetKHR(VGeglImageKHR image){
    typedef void (*TargetFn)(GLenum, void*);
    typedef void (*LevelFn)(GLenum, GLint, GLenum, GLint*);
    if(!C) return VG_INVALID_HANDLE;
    if(!image){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    TargetFn target = (TargetFn)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    LevelFn  level  = (LevelFn)eglGetProcAddress("glGetTexLevelParameteriv");
    if(!target || !level){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }

    PixSave s; pix_begin(&s);
    GLuint tex = 0; GLint w = 0, h = 0;
    (void)glGetError();
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    target(GL_TEXTURE_2D, image);
    if(glGetError() == GL_NO_ERROR){
        level(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w); level(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    pix_end(&s);
    if(w <= 0 || h <= 0){ glDeleteTextures(1, &tex); seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }

    SHImage *im = calloc(1, sizeof *im); SHTex *t = calloc(1, sizeof *t);
    if(!im || !t){ free(im); free(t); glDeleteTextures(1, &tex); seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    t->id = tex; t->w = w; t->h = h; t->refs = 1;
    im->t = t; im->w = w; im->h = h; im->fmt = VG_sRGBA_8888;
    im->quality = VG_IMAGE_QUALITY_NONANTIALIASED | VG_IMAGE_QUALITY_FASTER | VG_IMAGE_QUALITY_BETTER;
    VGImage hd = h_new(im, K_IMAGE);
    if(hd == VG_INVALID_HANDLE){ img_release(im); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return hd;
}

/* ================= VG_KHR_iterative_average_blur ================= */
/* A box filter dimX x dimY (fractional sizes weight the two edge pixels), applied `iterative` times.
 * More iterations approach a Gaussian. Pixels outside the image come from the tiling mode. */
typedef struct { float *kx, *ky; int nx, ny, iters, tiling; float fill[4]; } AvgCtx;

static int box_kernel(float width, float **k){
    float half = width * .5f;
    int r = width <= 1.f ? 0 : (int)ceilf(half - 0.5f);
    int n = 2*r + 1;
    float *v = malloc((size_t)n * sizeof *v); if(!v) return 0;
    float sum = 0;
    for(int i = 0; i < n; i++){
        float wt = half - fabsf((float)(i - r)) + 0.5f;
        v[i] = wt < 0 ? 0 : (wt > 1 ? 1 : wt); sum += v[i];
    }
    if(width <= 1.f){ v[0] = 1; sum = 1; }                 /* a box narrower than a pixel changes nothing */
    for(int i = 0; i < n; i++) v[i] /= sum;
    *k = v; return n;
}
static void f_avgblur(const float *in, float *out, int w, int h, void *c){
    const AvgCtx *a = c;
    size_t bytes = (size_t)w * h * 16;
    float *A = malloc(bytes), *B = malloc(bytes);
    if(!A || !B){ free(A); free(B); memcpy(out, in, bytes); return; }
    memcpy(A, in, bytes);
    for(int i = 0; i < a->iters; i++){
        if(a->nx > 1){ gauss_pass(A, B, w, h, a->kx, a->nx, 1, a->tiling, a->fill); memcpy(A, B, bytes); }
        if(a->ny > 1){ gauss_pass(A, B, w, h, a->ky, a->ny, 0, a->tiling, a->fill); memcpy(A, B, bytes); }
    }
    memcpy(out, A, bytes); free(A); free(B);
}
SHAPI void vgIterativeAverageBlurKHR(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative,
                                     VGTilingMode tiling){
    if(!C) return;
    if(dimX < 0 || dimY < 0 || dimX > MAXAVGDIM || dimY > MAXAVGDIM || iterative < 1 || iterative > (VGuint)MAXAVGITER ||
       tiling < VG_TILE_FILL || tiling > VG_TILE_REFLECT){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    AvgCtx a; memset(&a, 0, sizeof a);
    a.iters = (int)iterative; a.tiling = (int)tiling; tile_fill_color(a.fill);
    a.nx = box_kernel(dimX, &a.kx); a.ny = box_kernel(dimY, &a.ky);
    if(!a.nx || !a.ny){ free(a.kx); free(a.ky); seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    if(!gf_blur(dst, src, a.nx > 1 ? a.kx : NULL, a.nx > 1 ? a.nx : 0, a.ny > 1 ? a.ky : NULL, a.ny > 1 ? a.ny : 0,
                a.iters, a.tiling))
        flt_run(dst, src, f_avgblur, &a, -1, -1);
    free(a.kx); free(a.ky);
}
