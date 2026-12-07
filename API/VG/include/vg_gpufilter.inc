/* GPU versions of some image filters (GLSL ES 3.0). Included by libOpenVG_shim.c after vg_parametric.inc.
 *
 *   vgColorMatrix, vgGaussianBlur, vgIterativeAverageBlurKHR, vgParametricFilterKHR
 *
 * Each gf_* function returns 1 when it did the work and 0 when the caller must use the CPU path. The CPU path
 * stays the reference and also reports every error, so this file never raises one. It returns 0 when
 *   - VG_FILTER_CPU=1 is set in the environment (used by vgtest to compare both paths),
 *   - a handle is invalid or dst and src (or blur) share a texture (a draw cannot read what it writes),
 *   - the destination texture cannot be rendered to (for example an EGLImage target),
 *   - a blur needs several passes and RGBA16F render targets are missing (RGBA8 would round every pass).
 * The maths follows the CPU code: premultiplied filtering when VG_FILTER_FORMAT_PREMULTIPLIED is on, the same
 * four tiling modes, VG_FILTER_CHANNEL_MASK as glColorMask. Only the destination's own texels are written. */

#define GF_SRC(...) #__VA_ARGS__

static GLuint gf_vao, gf_fbo, gf_ker[2], gf_tmp[2];
static GLuint gf_p_blur, gf_p_cm, gf_p_pf;
static int gf_tw, gf_th, gf_state, gf_float;       /* gf_state: 0 unknown, 1 ready, -1 unavailable */

static const char *GF_VS =
    "#version 300 es\n"
    GF_SRC(
    void main(){
        vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
        gl_Position = vec4(p * 2. - 1., 0., 1.);
    });

/* shared by every fragment shader: tiled fetch, premultiplication, final clamp / unpremultiply */
static const char *GF_COMMON = GF_SRC(
    precision highp float;
    precision highp int;
    precision highp sampler2D;
    out vec4 oc;
    uniform sampler2D uSrc;
    uniform ivec2 uOrg;
    uniform ivec2 uSrcOrg;
    uniform ivec2 uSize;
    uniform int uTiling;
    uniform vec4 uFill;
    uniform int uInPre;
    uniform int uOutPre;
    uniform int uFinal;
    int imod(int a, int n){ int q = a >= 0 ? a / n : -((-a + n - 1) / n); return a - q * n; }
    vec4 pxs(ivec2 q){
        if(q.x < 0 || q.y < 0 || q.x >= uSize.x || q.y >= uSize.y){
            if(uTiling == 0) return uFill;
            if(uTiling == 1) q = clamp(q, ivec2(0), uSize - ivec2(1));
            else if(uTiling == 2) q = ivec2(imod(q.x, uSize.x), imod(q.y, uSize.y));
            else {
                int mx = imod(q.x, 2 * uSize.x), my = imod(q.y, 2 * uSize.y);
                q = ivec2(mx < uSize.x ? mx : 2 * uSize.x - 1 - mx, my < uSize.y ? my : 2 * uSize.y - 1 - my);
            }
        }
        vec4 v = texelFetch(uSrc, uSrcOrg + q, 0);
        if(uInPre == 1) v.rgb *= v.a;
        return v;
    }
    vec4 fin(vec4 o){
        if(uFinal == 0) return o;
        o = clamp(o, 0., 1.);
        if(uOutPre == 1){
            o.rgb = min(o.rgb, vec3(o.a));
            o.rgb = o.a > 0. ? o.rgb / o.a : vec3(0.);
        }
        return o;
    });

static const char *GF_BLUR = GF_SRC(
    uniform sampler2D uKer;
    uniform int uN;
    uniform int uHoriz;
    void main(){
        ivec2 p = ivec2(gl_FragCoord.xy) - uOrg;
        int r = uN / 2;
        vec4 acc = vec4(0.);
        for(int i = 0; i < uN; i++){
            float k = texelFetch(uKer, ivec2(i, 0), 0).r;
            ivec2 q = uHoriz == 1 ? ivec2(p.x + i - r, p.y) : ivec2(p.x, p.y + i - r);
            acc += k * pxs(q);
        }
        oc = fin(acc);
    });

static const char *GF_CM = GF_SRC(
    uniform mat4 uM;
    uniform vec4 uB;
    void main(){
        ivec2 p = ivec2(gl_FragCoord.xy) - uOrg;
        vec4 v = texelFetch(uSrc, uSrcOrg + p, 0);
        if(uInPre == 1) v.rgb *= v.a;
        oc = fin(uM * v + uB);
    });

/* vgParametricFilterKHR; mirrors pf_run() in vg_parametric.inc */
static const char *GF_PF = GF_SRC(
    uniform sampler2D uBlur;
    uniform ivec2 uBOrg;
    uniform ivec2 uBSize;
    uniform float uStrength;
    uniform vec2 uOff;
    uniform int uFlags;
    uniform int uHKind; uniform vec4 uHCol; uniform int uHNs; uniform int uHPre; uniform float uHSo[16]; uniform vec4 uHSc[16];
    uniform int uSKind; uniform vec4 uSCol; uniform int uSNs; uniform int uSPre; uniform float uSSo[16]; uniform vec4 uSSc[16];
    float SO(int w, int i){ return w == 0 ? uHSo[i] : uSSo[i]; }
    vec4 SC(int w, int i){ return w == 0 ? uHSc[i] : uSSc[i]; }
    vec4 ev(int w, float alpha){
        int kind = w == 0 ? uHKind : uSKind;
        if(kind == 0) return vec4(0.);
        float r = alpha * uStrength;
        if(kind == 1) return (w == 0 ? uHCol : uSCol) * r;
        r = clamp(r, 0., 1.);
        int ns = w == 0 ? uHNs : uSNs;
        int i = 0;
        for(int k = 0; k < 15; k++){
            if(i < ns - 1 && r > SO(w, i + 1)) i++; else break;
        }
        vec4 o;
        if(i >= ns - 1) o = SC(w, ns - 1);
        else {
            float d = SO(w, i + 1) - SO(w, i);
            float t = d > 0. ? (r - SO(w, i)) / d : 1.;
            o = mix(SC(w, i), SC(w, i + 1), t);
        }
        if((w == 0 ? uHPre : uSPre) == 0) o.rgb *= o.a;
        return o;
    }
    float bal(ivec2 q){
        if(q.x < 0 || q.y < 0 || q.x >= uBSize.x || q.y >= uBSize.y) return 0.;
        return texelFetch(uBlur, uBOrg + q, 0).a;
    }
    float bs(vec2 p){
        vec2 f = floor(p);
        vec2 t = p - f;
        ivec2 q = ivec2(f);
        float v00 = bal(q), v10 = bal(q + ivec2(1, 0)), v01 = bal(q + ivec2(0, 1)), v11 = bal(q + ivec2(1, 1));
        return (v00 * (1. - t.x) + v10 * t.x) * (1. - t.y) + (v01 * (1. - t.x) + v11 * t.x) * t.y;
    }
    void main(){
        ivec2 p = ivec2(gl_FragCoord.xy) - uOrg;
        vec4 s = texelFetch(uSrc, uSrcOrg + p, 0);
        float a = s.a;
        vec4 src = vec4(s.rgb * a, a);
        float hb = uHKind != 0 ? bs(vec2(p) + uOff) : 0.;
        float sb = uSKind != 0 ? bs(vec2(p) - uOff) : 0.;
        float up = max(hb - sb, 0.), down = max(sb - hb, 0.);
        vec4 H = ev(0, up), S = ev(1, down), IS = ev(1, 1. - down);
        vec4 outer = clamp(H + S, 0., 1.);
        vec4 inner = uHKind != 0 ? outer : clamp(IS, 0., 1.);
        bool vis = (uFlags & 1) != 0, ko = (uFlags & 2) != 0, fout = (uFlags & 4) != 0, fin_ = (uFlags & 8) != 0;
        float innerA = fin_ ? a : 0.;
        float objectA = (!ko && vis) ? (fin_ ? 1. - inner.a : 1.) : 0.;
        float outerA = fout ? ((ko || vis) ? 1. - a : 1.) : 0.;
        vec4 o = clamp(innerA * inner + objectA * src + outerA * outer, 0., 1.);
        o.rgb = min(o.rgb, vec3(o.a));
        o.rgb = o.a > 0. ? o.rgb / o.a : vec3(0.);
        oc = o;
    });

/* ---- GL state ---- */
typedef struct {
    GLint fbo, vp[4], prog, vao, act, tb[3];
    GLboolean scis, blend, depth, stencil, cull, dither, cm[4];
} GfSave;

static void gf_save(GfSave *s){
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s->fbo); glGetIntegerv(GL_VIEWPORT, s->vp);
    glGetIntegerv(GL_CURRENT_PROGRAM, &s->prog); glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s->vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &s->act);
    for(int i = 0; i < 3; i++){ glActiveTexture(GL_TEXTURE0 + i); glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->tb[i]); }
    s->scis = glIsEnabled(GL_SCISSOR_TEST); s->blend = glIsEnabled(GL_BLEND); s->depth = glIsEnabled(GL_DEPTH_TEST);
    s->stencil = glIsEnabled(GL_STENCIL_TEST); s->cull = glIsEnabled(GL_CULL_FACE); s->dither = glIsEnabled(GL_DITHER);
    glGetBooleanv(GL_COLOR_WRITEMASK, s->cm);
}
static void gf_restore(const GfSave *s){
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gf_fbo);                      /* do not keep image textures attached */
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s->fbo);
    glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
    glColorMask(s->cm[0], s->cm[1], s->cm[2], s->cm[3]);
#define GF_EN(cap, v) do { if(v) glEnable(cap); else glDisable(cap); } while(0)
    GF_EN(GL_SCISSOR_TEST, s->scis); GF_EN(GL_BLEND, s->blend); GF_EN(GL_DEPTH_TEST, s->depth);
    GF_EN(GL_STENCIL_TEST, s->stencil); GF_EN(GL_CULL_FACE, s->cull); GF_EN(GL_DITHER, s->dither);
#undef GF_EN
    for(int i = 0; i < 3; i++){ glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_2D, (GLuint)s->tb[i]); }
    glActiveTexture((GLenum)s->act);
    glBindVertexArray((GLuint)s->vao); glUseProgram((GLuint)s->prog);
}

static int gf_off(void){
    const char *e = getenv("VG_FILTER_CPU");
    return e && e[0] == '1';
}

static GLuint gf_make(const char *body, int with_common){
    const char *fs[3] = { "#version 300 es\n", GF_COMMON, body };
    int ok = 0;
    GLuint p = with_common ? mk_prog_n(GF_VS, 3, fs, &ok) : 0;
    if(!with_common){ const char *f2[2] = { "#version 300 es\n", body }; p = mk_prog_n(GF_VS, 2, f2, &ok); }
    if(!ok){ glDeleteProgram(p); return 0; }
    return p;
}

/* one-time setup; called with the caller's GL state already saved */
static void gf_init(void){
    glGenVertexArrays(1, &gf_vao); glGenFramebuffers(1, &gf_fbo); glGenTextures(2, gf_ker);
    glActiveTexture(GL_TEXTURE0);
    for(int i = 0; i < 2; i++){
        glBindTexture(GL_TEXTURE_2D, gf_ker[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    {   /* can RGBA16F be rendered to? */
        GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 4, 4, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gf_fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
        gf_float = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glDeleteTextures(1, &t);
    }
    gf_p_blur = gf_make(GF_BLUR, 1); gf_p_cm = gf_make(GF_CM, 1);
    gf_p_pf = gf_make(GF_PF, 1);
    gf_state = (gf_p_blur || gf_p_cm || gf_p_pf) ? 1 : -1;
}

static void gf_destroy(void){
    if(gf_state == 0) return;
    if(gf_p_blur) glDeleteProgram(gf_p_blur);
    if(gf_p_cm) glDeleteProgram(gf_p_cm);
    if(gf_p_pf) glDeleteProgram(gf_p_pf);
    if(gf_vao) glDeleteVertexArrays(1, &gf_vao);
    if(gf_fbo) glDeleteFramebuffers(1, &gf_fbo);
    glDeleteTextures(2, gf_ker);
    if(gf_tmp[0]) glDeleteTextures(2, gf_tmp);
    gf_p_blur = gf_p_cm = gf_p_pf = 0; gf_vao = gf_fbo = 0; gf_tmp[0] = gf_tmp[1] = 0;
    gf_ker[0] = gf_ker[1] = 0; gf_tw = gf_th = 0; gf_state = 0; gf_float = 0;
}

/* start of every GPU filter: save state, set up, disable everything that could touch the result */
static int gf_begin(GfSave *sv){
    if(!C || gf_off()) return 0;
    gf_save(sv);
    if(gf_state == 0) gf_init();
    if(gf_state < 0){ gf_restore(sv); return 0; }
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE); glDisable(GL_DITHER);
    glBindVertexArray(gf_vao);
    return 1;
}

static int gf_target_ok(GLuint tex){
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gf_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    return glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static void gf_pass(GLuint target, int ox, int oy, int w, int h, const GLboolean *cm){
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gf_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glViewport(ox, oy, w, h);
    glEnable(GL_SCISSOR_TEST); glScissor(ox, oy, w, h);
    glColorMask(cm[0], cm[1], cm[2], cm[3]);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void gf_bind(int unit, GLuint tex){ glActiveTexture(GL_TEXTURE0 + unit); glBindTexture(GL_TEXTURE_2D, tex); }

static void gf_mask(GLboolean *cm){
    int mask = C->gi[VG_FILTER_CHANNEL_MASK - GI_BASE];
    for(int k = 0; k < 4; k++) cm[k] = (mask & (int)flt_chan_bits[k]) ? GL_TRUE : GL_FALSE;
}

static int gf_pair(VGImage dh, VGImage sh, SHImage **d, SHImage **s, int *w, int *h){
    *d = h_get(dh, K_IMAGE); *s = h_get(sh, K_IMAGE);
    if(!*d || !*s || (*d)->t == (*s)->t) return 0;
    *w = (*s)->w < (*d)->w ? (*s)->w : (*d)->w; *h = (*s)->h < (*d)->h ? (*s)->h : (*d)->h;
    return *w > 0 && *h > 0;
}

/* uniforms every filter shares */
static void gf_set_common(GLuint p, int orgx, int orgy, int sox, int soy, int w, int h, int tiling, const float *fill,
                          int inpre, int outpre, int final){
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "uSrc"), 0);
    glUniform2i(glGetUniformLocation(p, "uOrg"), orgx, orgy);
    glUniform2i(glGetUniformLocation(p, "uSrcOrg"), sox, soy);
    glUniform2i(glGetUniformLocation(p, "uSize"), w, h);
    glUniform1i(glGetUniformLocation(p, "uTiling"), tiling - VG_TILE_FILL);
    glUniform4fv(glGetUniformLocation(p, "uFill"), 1, fill);
    glUniform1i(glGetUniformLocation(p, "uInPre"), inpre);
    glUniform1i(glGetUniformLocation(p, "uOutPre"), outpre);
    glUniform1i(glGetUniformLocation(p, "uFinal"), final);
}

/* ---- vgColorMatrix ---- */
static int gf_colormatrix(VGImage dh, VGImage sh, const float *m){
    SHImage *d, *s; int w, h;
    if(!C || gf_off() || !gf_pair(dh, sh, &d, &s, &w, &h)) return 0;
    GfSave sv; if(!gf_begin(&sv)) return 0;
    if(!gf_p_cm || !gf_target_ok(d->t->id)){ gf_restore(&sv); return 0; }
    int gpre = C->gi[VG_FILTER_FORMAT_PREMULTIPLIED - GI_BASE] != 0;
    float fill[4] = { 0, 0, 0, 0 };
    gf_set_common(gf_p_cm, d->x, d->y, s->x, s->y, w, h, VG_TILE_PAD, fill, gpre, gpre, 1);
    glUniformMatrix4fv(glGetUniformLocation(gf_p_cm, "uM"), 1, GL_FALSE, m);    /* column j = m[4j..4j+3] */
    glUniform4fv(glGetUniformLocation(gf_p_cm, "uB"), 1, m + 16);
    gf_bind(0, s->t->id);
    GLboolean cm[4]; gf_mask(cm);
    gf_pass(d->t->id, d->x, d->y, w, h, cm);
    gf_restore(&sv);
    return 1;
}

/* ---- blurs: separable passes, kernels as R32F textures. kx / ky may be NULL (axis skipped). ---- */
static void gf_upload_kernel(int i, const float *k, int n){
    PixSave ps; pix_begin(&ps);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, gf_ker[i]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, n, 1, 0, GL_RED, GL_FLOAT, k);
    pix_end(&ps);
}
static void gf_tmp_ensure(int w, int h){
    if(gf_tmp[0] && gf_tw == w && gf_th == h) return;
    if(!gf_tmp[0]) glGenTextures(2, gf_tmp);
    PixSave ps; pix_begin(&ps);
    for(int i = 0; i < 2; i++){
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, gf_tmp[i]);
        if(gf_float) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
        else         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    pix_end(&ps);
    gf_tw = w; gf_th = h;
}

static int gf_blur(VGImage dh, VGImage sh, const float *kx, int nx, const float *ky, int ny, int iters, int tiling){
    SHImage *d, *s; int w, h;
    if(!C || gf_off() || !gf_pair(dh, sh, &d, &s, &w, &h)) return 0;
    static const float ident = 1.f;
    if(nx <= 0) kx = NULL;
    if(ny <= 0) ky = NULL;
    if(!kx && !ky){ kx = &ident; nx = 1; iters = 1; }                    /* no blur: a pass that only converts */
    int per = (kx ? 1 : 0) + (ky ? 1 : 0), total = per * iters;
    if(total < 1) return 0;
    GfSave sv; if(!gf_begin(&sv)) return 0;
    if(!gf_p_blur || (total > 1 && !gf_float) || !gf_target_ok(d->t->id)){ gf_restore(&sv); return 0; }
    gf_tmp_ensure(w, h);
    if(kx) gf_upload_kernel(0, kx, nx);
    if(ky) gf_upload_kernel(1, ky, ny);
    int gpre = C->gi[VG_FILTER_FORMAT_PREMULTIPLIED - GI_BASE] != 0;
    float fill[4]; tile_fill_color(fill);
    GLboolean all[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE }, cm[4]; gf_mask(cm);

    GLuint cur = s->t->id; int cx = s->x, cy = s->y, cpre = gpre, idx = 0, n = 0;
    for(int it = 0; it < iters; it++) for(int axis = 0; axis < 2; axis++){
        const float *k = axis == 0 ? kx : ky; int kn = axis == 0 ? nx : ny;
        if(!k) continue;
        n++;
        int last = (n == total);
        gf_set_common(gf_p_blur, last ? d->x : 0, last ? d->y : 0, cx, cy, w, h, tiling, fill, cpre, gpre, last);
        glUniform1i(glGetUniformLocation(gf_p_blur, "uKer"), 2);
        glUniform1i(glGetUniformLocation(gf_p_blur, "uN"), kn);
        glUniform1i(glGetUniformLocation(gf_p_blur, "uHoriz"), axis == 0);
        gf_bind(2, gf_ker[axis]); gf_bind(0, cur);
        if(last) gf_pass(d->t->id, d->x, d->y, w, h, cm);
        else { gf_pass(gf_tmp[idx], 0, 0, w, h, all); cur = gf_tmp[idx]; cx = cy = 0; cpre = 0; idx ^= 1; }
    }
    gf_restore(&sv);
    return 1;
}

/* ---- vgParametricFilterKHR ---- */
static void gf_set_paint(GLuint p, const char *pre, const PfPaint *pp){
    char nm[32];
#define GFU(sfx) (snprintf(nm, sizeof nm, "u%s%s", pre, sfx), glGetUniformLocation(p, nm))
    glUniform1i(GFU("Kind"), pp->kind);
    glUniform4fv(GFU("Col"), 1, pp->col);
    glUniform1i(GFU("Ns"), pp->ns);
    glUniform1i(GFU("Pre"), pp->pre);
    glUniform1fv(GFU("So"), MAXSTOPS, pp->so);
    glUniform4fv(GFU("Sc"), MAXSTOPS, &pp->sc[0][0]);
#undef GFU
}

static int gf_parametric(SHImage *d, SHImage *s, SHImage *b, float strength, float ox, float oy, VGbitfield flags,
                         const PfPaint *hl, const PfPaint *sd){
#if PF_LITERAL_SPEC
    (void)d; (void)s; (void)b; (void)strength; (void)ox; (void)oy; (void)flags; (void)hl; (void)sd;
    return 0;                                                            /* the shader implements the default reading only */
#else
    if(!C || gf_off() || d->t == s->t || d->t == b->t) return 0;
    int w = s->w < d->w ? s->w : d->w, h = s->h < d->h ? s->h : d->h;
    if(w <= 0 || h <= 0 || MAXSTOPS != 16) return 0;
    GfSave sv; if(!gf_begin(&sv)) return 0;
    if(!gf_p_pf || !gf_target_ok(d->t->id)){ gf_restore(&sv); return 0; }
    float fill[4] = { 0, 0, 0, 0 };
    gf_set_common(gf_p_pf, d->x, d->y, s->x, s->y, w, h, VG_TILE_PAD, fill, 0, 1, 1);
    glUniform1i(glGetUniformLocation(gf_p_pf, "uBlur"), 1);
    glUniform2i(glGetUniformLocation(gf_p_pf, "uBOrg"), b->x, b->y);
    glUniform2i(glGetUniformLocation(gf_p_pf, "uBSize"), b->w, b->h);
    glUniform1f(glGetUniformLocation(gf_p_pf, "uStrength"), strength);
    glUniform2f(glGetUniformLocation(gf_p_pf, "uOff"), ox, oy);
    glUniform1i(glGetUniformLocation(gf_p_pf, "uFlags"), (int)flags);
    gf_set_paint(gf_p_pf, "H", hl); gf_set_paint(gf_p_pf, "S", sd);
    gf_bind(1, b->t->id); gf_bind(0, s->t->id);
    GLboolean cm[4]; gf_mask(cm);
    gf_pass(d->t->id, d->x, d->y, w, h, cm);
    gf_restore(&sv);
    return 1;
#endif
}
