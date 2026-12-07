/* OpenVG 1.1 (subset) over GLES 3.0.
 *
 * - Handles are 32-bit (VGuint) in openvg.h, so objects live in a handle table
 *   and never leave as raw pointers.
 * - Fills: flatten -> libtess2 -> indexed triangles.
 * - Strokes: flatten -> optional dashing -> triangles (segments, joins, caps),
 *   built in user space and transformed by the path matrix in the vertex shader.
 *   A stencil buffer (if present) prevents double blending where pieces overlap.
 * - Paint: solid, linear and radial gradients (fragment shader).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <VG/openvg.h>
#define VG_VGEXT_PROTOTYPES 1
#include <VG/vgext.h>
#include "tesselator.h"   /* libtess2 */
#include <VG/vgshim.h>

#define SHAPI __attribute__((visibility("default")))

#define PI_F       3.14159265358979f
#define NMATRICES  5          /* 0x1400..0x1404 */
#define MAXSTOPS   16
#define MAXDASH    64
#define MAXRECTS   32
#define MATRIX_BASE 0x1400
#define GI_BASE     0x1100    /* stored-only integer params live in 0x1100..0x11FF */
#define MAXKERNEL   64
#define MAXSIGMA    16.f
#define MAXAVGDIM   256.f     /* VG_KHR_iterative_average_blur limits */
#define MAXAVGITER  16
#define AVGRES      (1.f/16.f)

enum { K_PATH = 1, K_PAINT = 2, K_IMAGE = 3, K_MASK = 4, K_FONT = 5 };

/* ================= handle table ================= */
typedef struct { void *p; int kind; } HEnt;
static HEnt *htab; static VGuint hn = 1, hcap;      /* index 0 = VG_INVALID_HANDLE */

static VGHandle h_new(void *p, int kind){
    VGuint i;
    for(i = 1; i < hn; i++) if(!htab[i].p) break;
    if(i == hn){
        if(hn >= hcap){
            VGuint nc = hcap ? hcap * 2 : 64;
            HEnt *t = realloc(htab, nc * sizeof *t);
            if(!t) return VG_INVALID_HANDLE;
            htab = t; hcap = nc;
        }
        hn++;
    }
    htab[i].p = p; htab[i].kind = kind;
    return (VGHandle)i;
}
static void *h_get(VGHandle h, int kind){
    if(h == VG_INVALID_HANDLE || h >= hn || htab[h].kind != kind) return NULL;
    return htab[h].p;
}
static void h_free(VGHandle h){ htab[h].p = NULL; htab[h].kind = 0; }

/* ================= objects ================= */
typedef struct {
    VGubyte *seg; VGfloat *data;
    int nseg, ndata, sc, dc;
    VGint datatype; VGfloat scale, bias;
} SHPath;

typedef struct {
    VGHandle pattern;
    VGint type, spread, pre, tiling;
    VGfloat color[4], lin[4], rad[5];
    int ns; VGfloat so[MAXSTOPS], sc[MAXSTOPS][4];
} SHPaint;

/* images share a texture with their children (refcounted) */
typedef struct { GLuint id; int w, h, refs; } SHTex;
typedef struct { SHTex *t; int x, y, w, h; VGint fmt; VGHandle parent; int quality; } SHImage;
typedef struct { GLuint tex; int w, h; } SHMask;
typedef struct { VGuint idx; int kind; SHPath *path; SHImage *img; float origin[2], esc[2]; } SHGlyph;
typedef struct { SHGlyph *g; int n, cap; } SHFont;

typedef struct {
    GLint M, PI, vp, ptype, col, lin, rad, rr, ns, so, sc, spread, pre;
    GLint pat, poff, psz, ptex, tiling, tilefill;
    GLint imode, img, ioff, itex, masking, mask, surf;
    GLint bmode, dsttex;
} ULoc;

typedef struct {
    VGErrorCode err;
    int mode;                          /* 0..4, NOT the 0x14xx enum */
    VGfloat m[NMATRICES][9];
    VGint fill_rule;
    VGfloat stroke_w, miter;
    VGint cap, join, phase_reset;
    VGfloat dash[MAXDASH]; int ndash; VGfloat dash_phase;
    VGfloat clear[4], tile[4];
    int scissoring, nrects; VGint rects[MAXRECTS * 4];
    int gi[256];
    VGfloat gorigin[2];
    VGPaint fill_paint, stroke_paint;
    GLuint prog, vbo, ibo, vao, fbo;
    ULoc u, ul[2];                      /* u = locations of the program in use; ul[0] normal, ul[1] advanced blending */
    GLuint aprog, dst_tex;              /* advanced-blending program, destination snapshot */
    int adv_state, adv_fetch;           /* 0 unknown, 1 ready, -1 unavailable; fetch = GL_ARM_shader_framebuffer_fetch */
    GLuint mprog, mask_tex[2], mask_fbo[2];
    GLint um_vp, um_src, um_off, um_inv, um_chan;
    int max_tex, stencil_bits;
    int w, h;
} SHCtx;

static SHCtx *C;
static char sh_vendor[128] = "unknown", sh_renderer[128] = "unknown";

static void seterr(VGErrorCode e){ if(C && C->err == VG_NO_ERROR) C->err = e; }

/* ================= shaders ================= */
static const char *VS =
 "#version 300 es\n"
 "layout(location=0) in vec2 p;\n"
 "uniform mat3 M; uniform mat3 PI; uniform vec2 vp;\n"
 "out vec2 vpaint; out vec2 vuser;\n"
 "void main(){\n"
 "  vpaint=(PI*vec3(p,1.)).xy; vuser=p;\n"
 "  vec3 q=M*vec3(p,1.);\n"
 "  gl_Position=vec4((q.x/vp.x*2.-1.)*q.z, (q.y/vp.y*2.-1.)*q.z, 0., q.z);\n"
 "}\n";

/* Output is premultiplied alpha (blend funcs assume it). ptype: 0 solid, 1 linear, 2 radial, 3 pattern.
 * imode: 0 path, 1 image, 2 image * paint. */
static const char *FS_BODY =
 "precision highp float;\n"
 "uniform int ptype; uniform vec4 col; uniform vec4 lin; uniform vec4 rad; uniform float rr;\n"
 "uniform int ns; uniform float so[16]; uniform vec4 sc[16]; uniform int spread; uniform int pre;\n"
 "uniform sampler2D pat; uniform vec2 poff; uniform vec2 psz; uniform vec2 ptex; uniform int tiling; uniform vec4 tilefill;\n"
 "uniform int imode; uniform sampler2D img; uniform vec2 ioff; uniform vec2 itex;\n"
 "uniform int masking; uniform sampler2D mask; uniform vec2 surf;\n"
 "in vec2 vpaint; in vec2 vuser; out vec4 o;\n"
 "vec4 ramp(float t){\n"
 "  vec4 c=sc[ns-1];\n"
 "  for(int i=1;i<16;i++){\n"
 "    if(i>=ns) break;\n"
 "    if(t<=so[i]){ float d=so[i]-so[i-1]; float f=d>0.?(t-so[i-1])/d:1.; c=mix(sc[i-1],sc[i],f); break; }\n"
 "  }\n"
 "  return c;\n"
 "}\n"
 "vec4 paintColor(){\n"
 "  if(ptype==0) return col;\n"
 "  if(ptype==3){\n"
 "    vec2 t=vpaint/psz;\n"
 "    if(tiling==0){ if(t.x<0.||t.x>=1.||t.y<0.||t.y>=1.) return tilefill; }\n"
 "    else if(tiling==1) t=clamp(t,0.5/psz,1.-0.5/psz);\n"
 "    else if(tiling==2) t=fract(t);\n"
 "    else t=1.-abs(1.-mod(t,2.));\n"
 "    return texture(pat,(poff+t*psz)/ptex);\n"
 "  }\n"
 "  float t;\n"
 "  if(ptype==1){ vec2 g=lin.zw-lin.xy; float dd=dot(g,g); t=dd>0.?dot(vpaint-lin.xy,g)/dd:0.; }\n"
 "  else {\n"
 "    vec2 d=vpaint-rad.zw; vec2 e=rad.zw-rad.xy; float A=dot(d,d);\n"
 "    if(A<1e-12) t=0.;\n"
 "    else { float B=dot(e,d); float Cc=dot(e,e)-rr*rr; float disc=B*B-A*Cc;\n"
 "           float s=(-B+sqrt(max(disc,0.)))/A; t=s>0.?1./s:1.; }\n"
 "  }\n"
 "  if(spread==1) t=fract(t);\n"
 "  else if(spread==2) t=1.-abs(1.-mod(t,2.));\n"
 "  else t=clamp(t,0.,1.);\n"
 "  vec4 c=ramp(t);\n"
 "  if(pre==1) c.rgb/=max(c.a,1e-5);\n"
 "  return c;\n"
 "}\n"

 "#ifdef ADV\n"
 "uniform int bmode;\n"
 "#ifdef DSTTEX\n"
 "uniform sampler2D dsttex;\n"
 "#define DSTC texelFetch(dsttex, ivec2(gl_FragCoord.xy), 0)\n"
 "#else\n"
 "#define DSTC gl_LastFragColorARM\n"
 "#endif\n"
 "float dv(float a,float b){ return b>0.?a/b:0.; }\n"
 "float adv1(float cs,float cd,float sa,float da,int m){\n"
 "  float k=cs*(1.-da)+cd*(1.-sa);\n"
 "  if(m==0x2005) return cs*cd+k;\n"
 "  if(m==0x2007) return min(cs+cd*(1.-sa),cd+cs*(1.-da));\n"
 "  if(m==0x2008) return max(cs+cd*(1.-sa),cd+cs*(1.-da));\n"
 "  if(m==0x2010) return (2.*cd<da)?2.*cs*cd+k:sa*da-2.*(da-cd)*(sa-cs)+k;\n"
 "  if(m==0x2011) return (2.*cs<sa)?2.*cs*cd+k:sa*da-2.*(da-cd)*(sa-cs)+k;\n"
 "  if(m==0x2012){ float q=dv(cd,da);\n"
 "    if(2.*cs<sa) return cd*(sa-(1.-q)*(2.*cs-sa))+k;\n"
 "    if(8.*cd<=da) return cd*(sa-(1.-q)*(2.*cs-sa)*(3.-8.*q))+k;\n"
 "    return cd*sa+(sqrt(q)*da-cd)*(2.*cs-sa)+k; }\n"
 "  if(m==0x2013){ float q=dv(cd,da);\n"
 "    if(2.*cs<sa) return cd*sa+cd*(1.-q)*(2.*cs-sa)+k;\n"
 "    if(4.*cd<=da) return cd*sa+cd*((16.*q-12.)*q+3.)*(2.*cs-sa)+k;\n"
 "    return cd*sa+(sqrt(q)*da-cd)*(2.*cs-sa)+k; }\n"
 "  if(m==0x2014){ if(cs<sa) return min(sa*da,cd*sa/(1.-cs/sa))+k; return sa*da+k; }\n"
 "  if(m==0x2015){ if(cs>0.) return sa*da-min(sa*da,sa*(sa*(da-cd)/cs))+k; return k; }\n"
 "  if(m==0x2016) return cs+cd-2.*min(cs*da,cd*sa);\n"
 "  if(m==0x2017) return max(cd-cs,0.);\n"
 "  if(m==0x2018) return (1.-sa)*cd+sa*(1.-cd);\n"
 "  if(m==0x2019) return cs*da+cd*sa-2.*cs*cd+k;\n"
 "  if(m==0x201a) return (cs*da+cd*sa<=sa*da)?cs+cd:sa*da+k;\n"
 "  if(m==0x201b) return (cs*da+cd*sa>sa*da)?cs+cd-sa*da:k;\n"
 "  if(m==0x201c){\n"
 "    if(2.*cs<sa){ if(cs>0.) return sa*da-min(sa*da,sa*(sa*(da-cd)/(2.*cs)))+k; return k; }\n"
 "    if(cs<sa) return min(sa*da,cd*sa/(2.*(1.-cs/sa)))+k;\n"
 "    return sa*da+k; }\n"
 "  if(m==0x201d){ float t=2.*cs*da+cd*sa; if(t>2.*sa*da) return sa*da+k; if(t>sa*da) return t-sa*da+k; return k; }\n"
 "  if(m==0x201e){\n"
 "    if(2.*cs*da-cd*sa>sa*da){ if(2.*cs<sa) return k; return 2.*cs*da-sa*da+k; }\n"
 "    if(2.*cs*da<cd*sa) return 2.*cs*da+k;\n"
 "    return cd*sa+k; }\n"
 "  if(m==0x201f) return (cs*da+cd*sa<sa*da)?k:sa*da+k;\n"
 "  return cs+cd*(1.-sa);\n"
 "}\n"
 "vec4 advblend(vec4 s,vec4 d){\n"
 "  float sa=s.a, da=d.a; float ao=sa+da-sa*da; vec3 r;\n"
 "  for(int i=0;i<3;i++) r[i]=clamp(adv1(s[i],d[i],sa,da,bmode),0.,ao);\n"
 "  return vec4(r,ao);\n"
 "}\n"
 "#endif\n"
 "void main(){\n"
 "  vec4 c=paintColor();\n"
 "  if(imode>0){ vec4 tc=texture(img,(ioff+vuser)/itex); c=(imode==2)?tc*c:tc; }\n"
 "  vec4 r=vec4(c.rgb*c.a,c.a);\n"
 "  if(masking==1) r*=texture(mask,gl_FragCoord.xy/surf).r;\n"
 "#ifdef ADV\n"
 "  o=advblend(r,DSTC);\n"
 "#else\n"
 "  o=r;\n"
 "#endif\n"
 "}\n";

/* mask combine: writes the source value (alpha or red) to all channels */
static const char *MVS =
 "#version 300 es\n"
 "layout(location=0) in vec2 p; uniform vec2 vp; out vec2 f;\n"
 "void main(){ f=p; gl_Position=vec4(p/vp*2.-1.,0.,1.); }\n";
static const char *MFS =
 "#version 300 es\n"
 "precision highp float;\n"
 "uniform sampler2D src; uniform vec2 off; uniform vec2 inv; uniform int chan;\n"
 "in vec2 f; out vec4 o;\n"
 "void main(){ vec4 t=texture(src,(f-off)*inv); float v=(chan==1)?t.a:t.r; o=vec4(v); }\n";

static GLuint mk(GLenum t, int n, const char **src, int *ok){
    GLuint x = glCreateShader(t); glShaderSource(x, n, src, 0); glCompileShader(x);
    GLint st = 0; glGetShaderiv(x, GL_COMPILE_STATUS, &st);
    if(!st){ char log[1024]; log[0] = 0; glGetShaderInfoLog(x, sizeof log, NULL, log);
             fprintf(stderr, "libOpenVG: shader compile failed:\n%s\n", log); if(ok) *ok = 0; }
    return x;
}
static GLuint mk_prog_n(const char *vs, int nfs, const char **fs, int *ok){
    int good = 1;
    GLuint v = mk(GL_VERTEX_SHADER, 1, &vs, &good), f = mk(GL_FRAGMENT_SHADER, nfs, fs, &good), p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
    GLint st = 0; glGetProgramiv(p, GL_LINK_STATUS, &st);
    if(!st){ char log[1024]; log[0] = 0; glGetProgramInfoLog(p, sizeof log, NULL, log);
             fprintf(stderr, "libOpenVG: program link failed:\n%s\n", log); good = 0; }
    glDeleteShader(v); glDeleteShader(f);
    if(ok) *ok = good;
    return p;
}
static GLuint mk_prog(const char *vs, const char *fs){ return mk_prog_n(vs, 1, &fs, NULL); }
static void load_uloc(ULoc *u, GLuint p){
#define U(n) glGetUniformLocation(p, n)
    u->M = U("M"); u->PI = U("PI"); u->vp = U("vp"); u->ptype = U("ptype");
    u->col = U("col"); u->lin = U("lin"); u->rad = U("rad"); u->rr = U("rr");
    u->ns = U("ns"); u->so = U("so"); u->sc = U("sc"); u->spread = U("spread"); u->pre = U("pre");
    u->pat = U("pat"); u->poff = U("poff"); u->psz = U("psz"); u->ptex = U("ptex");
    u->tiling = U("tiling"); u->tilefill = U("tilefill");
    u->imode = U("imode"); u->img = U("img"); u->ioff = U("ioff"); u->itex = U("itex");
    u->masking = U("masking"); u->mask = U("mask"); u->surf = U("surf");
    u->bmode = U("bmode"); u->dsttex = U("dsttex");
#undef U
}
static void ident(VGfloat *m){ memset(m, 0, 36); m[0] = m[4] = m[8] = 1; }

/* ================= context ================= */
static void mask_create(void);
static void mask_destroy(void);
static int  adv_ready(void);
static void adv_copy_dst(void);
static void adv_destroy(void);
static void gf_destroy(void);                                        /* vg_gpufilter.inc */
static int  gf_colormatrix(VGImage dst, VGImage src, const float *m);
static int  gf_blur(VGImage dst, VGImage src, const float *kx, int nx, const float *ky, int ny, int iters, int tiling);

SHAPI VGboolean vgCreateContextSH(VGint w, VGint h){
    if(C) return VG_TRUE;
    C = calloc(1, sizeof *C); if(!C) return VG_FALSE;
    C->w = w; C->h = h;
    {   /* vendor/renderer come from the driver: GL first, EGL as fallback */
        const char *v = (const char*)glGetString(GL_VENDOR);
        const char *r = (const char*)glGetString(GL_RENDERER);
        EGLDisplay dpy = eglGetCurrentDisplay();
        if(!v && dpy != EGL_NO_DISPLAY) v = eglQueryString(dpy, EGL_VENDOR);
        if(v) snprintf(sh_vendor, sizeof sh_vendor, "%s", v);
        if(r) snprintf(sh_renderer, sizeof sh_renderer, "%s", r);
    }
    for(int i = 0; i < NMATRICES; i++) ident(C->m[i]);
    C->stroke_w = 1; C->miter = 4; C->fill_rule = VG_EVEN_ODD;
    C->cap = VG_CAP_BUTT; C->join = VG_JOIN_MITER;
    C->clear[0] = C->clear[1] = C->clear[2] = C->clear[3] = 0;
    C->tile[3] = 1;
    C->gi[VG_BLEND_MODE - GI_BASE] = VG_BLEND_SRC_OVER;
    C->gi[VG_IMAGE_MODE - GI_BASE] = VG_DRAW_IMAGE_NORMAL;
    C->gi[VG_IMAGE_QUALITY - GI_BASE] = VG_IMAGE_QUALITY_FASTER;
    C->gi[VG_RENDERING_QUALITY - GI_BASE] = VG_RENDERING_QUALITY_BETTER;
    C->gi[VG_FILTER_CHANNEL_MASK - GI_BASE] = VG_RED | VG_GREEN | VG_BLUE | VG_ALPHA;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &C->max_tex);
    if(C->max_tex < 64) C->max_tex = 2048;

    { const char *fsp[2] = { "#version 300 es\n", FS_BODY };
      C->prog = mk_prog_n(VS, 2, fsp, NULL); }
    load_uloc(&C->ul[0], C->prog); C->u = C->ul[0];
    glUseProgram(C->prog);
    glUniform1i(C->u.pat, 0); glUniform1i(C->u.img, 1); glUniform1i(C->u.mask, 2);   /* texture units */

    C->mprog = mk_prog(MVS, MFS);
    C->um_vp = glGetUniformLocation(C->mprog, "vp"); C->um_src = glGetUniformLocation(C->mprog, "src");
    C->um_off = glGetUniformLocation(C->mprog, "off"); C->um_inv = glGetUniformLocation(C->mprog, "inv");
    C->um_chan = glGetUniformLocation(C->mprog, "chan");
    glUseProgram(C->mprog); glUniform1i(C->um_src, 0);

    glGenBuffers(1, &C->vbo); glGenBuffers(1, &C->ibo); glGenVertexArrays(1, &C->vao);
    glGenFramebuffers(1, &C->fbo);
    glGetIntegerv(GL_STENCIL_BITS, &C->stencil_bits);
    mask_create();
    return VG_TRUE;
}
SHAPI void vgDestroyContextSH(void){
    if(!C) return;
    mask_destroy(); adv_destroy(); gf_destroy();
    glDeleteProgram(C->prog); glDeleteProgram(C->mprog);
    glDeleteBuffers(1, &C->vbo); glDeleteBuffers(1, &C->ibo);
    glDeleteVertexArrays(1, &C->vao); glDeleteFramebuffers(1, &C->fbo);
    free(C); C = NULL;
}
SHAPI void vgResizeSurfaceSH(VGint w, VGint h){
    if(!C) return;
    C->w = w; C->h = h; glViewport(0, 0, w, h);
    mask_destroy(); mask_create();                   /* the drawing mask is reset to "all pass" */
    if(C->dst_tex){ glDeleteTextures(1, &C->dst_tex); C->dst_tex = 0; }
}

static int has_ext(const char *ex, const char *name);   /* vg_ext.inc */

SHAPI const VGubyte *vgGetString(VGStringID name){
    switch(name){
    case VG_VENDOR:     return (const VGubyte*)sh_vendor;
    case VG_RENDERER:   return (const VGubyte*)sh_renderer;
    case VG_VERSION:    return (const VGubyte*)"1.1";
    case VG_EXTENSIONS: {
        /* VG_KHR_EGL_sync only says that eglCreateSyncKHR may be used with this context; the fence itself is
         * placed by the driver in the GLES stream the shim draws into. Advertise it only if the driver can. */
        static char ext[256];
        EGLDisplay dpy = eglGetCurrentDisplay();
        int sync = dpy != EGL_NO_DISPLAY && has_ext(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_KHR_fence_sync") &&
                   has_ext((const char*)glGetString(GL_EXTENSIONS), "GL_OES_EGL_sync");
        snprintf(ext, sizeof ext, "VG_KHR_EGL_image VG_KHR_iterative_average_blur VG_KHR_advanced_blending "
                 "VG_KHR_parametric_filter%s", sync ? " VG_KHR_EGL_sync" : "");
        return (const VGubyte*)ext; }
    default: seterr(VG_ILLEGAL_ARGUMENT_ERROR); return NULL;
    }
}
SHAPI const char *vgShimVersionSH(void){ return SHVG_VERSION; }

SHAPI VGErrorCode vgGetError(void){
    if(!C) return VG_NO_CONTEXT_ERROR;
    VGErrorCode e = C->err; C->err = VG_NO_ERROR; return e;
}

SHAPI void vgFlush(void){ glFlush(); }
SHAPI void vgFinish(void){ glFinish(); }

/* ================= matrices ================= */
SHAPI void vgLoadIdentity(void){ if(C) ident(C->m[C->mode]); }
SHAPI void vgLoadMatrix(const VGfloat *m){
    if(!C || !m){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    memcpy(C->m[C->mode], m, 36);
    if(C->mode != 1){ C->m[C->mode][2] = 0; C->m[C->mode][5] = 0; C->m[C->mode][8] = 1; }  /* affine */
}
SHAPI void vgGetMatrix(VGfloat *m){
    if(!C || !m){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    memcpy(m, C->m[C->mode], 36);
}
SHAPI void vgMultMatrix(const VGfloat *b){
    if(!C || !b){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    VGfloat r[9], *a = C->m[C->mode];
    for(int i = 0; i < 3; i++) for(int j = 0; j < 3; j++){
        r[j*3+i] = 0;
        for(int k = 0; k < 3; k++) r[j*3+i] += a[k*3+i] * b[j*3+k];
    }
    memcpy(a, r, 36);
    if(C->mode != 1){ a[2] = 0; a[5] = 0; a[8] = 1; }
}
SHAPI void vgTranslate(VGfloat x, VGfloat y){ VGfloat m[9] = {1,0,0, 0,1,0, x,y,1}; vgMultMatrix(m); }
SHAPI void vgScale(VGfloat x, VGfloat y){ VGfloat m[9] = {x,0,0, 0,y,0, 0,0,1}; vgMultMatrix(m); }
SHAPI void vgShear(VGfloat x, VGfloat y){ VGfloat m[9] = {1,y,0, x,1,0, 0,0,1}; vgMultMatrix(m); }
SHAPI void vgRotate(VGfloat deg){
    float a = deg * PI_F / 180.f, c = cosf(a), s = sinf(a);
    VGfloat m[9] = {c,s,0, -s,c,0, 0,0,1}; vgMultMatrix(m);
}

/* inverse of a 3x3; the same formula works for column-major storage (see notes) */
static void inv3(const VGfloat *m, VGfloat *o){
    float a=m[0],b=m[1],c=m[2],d=m[3],e=m[4],f=m[5],g=m[6],h=m[7],i=m[8];
    float det = a*(e*i-f*h) - b*(d*i-f*g) + c*(d*h-e*g);
    if(fabsf(det) < 1e-20f){ ident(o); return; }
    float id = 1.f / det;
    o[0]=(e*i-f*h)*id; o[1]=(c*h-b*i)*id; o[2]=(b*f-c*e)*id;
    o[3]=(f*g-d*i)*id; o[4]=(a*i-c*g)*id; o[5]=(c*d-a*f)*id;
    o[6]=(d*h-e*g)*id; o[7]=(b*g-a*h)*id; o[8]=(a*e-b*d)*id;
}
static float mat_scale(const VGfloat *m){ float d = fabsf(m[0]*m[4] - m[3]*m[1]); return d > 1e-12f ? sqrtf(d) : 1.f; }

/* ================= global state ================= */
static int st_get(VGParamType t, VGfloat *o){
    switch((int)t){
    case VG_MATRIX_MODE:         o[0] = (float)(C->mode + MATRIX_BASE); return 1;
    case VG_FILL_RULE:           o[0] = (float)C->fill_rule; return 1;
    case VG_STROKE_LINE_WIDTH:   o[0] = C->stroke_w; return 1;
    case VG_STROKE_CAP_STYLE:    o[0] = (float)C->cap; return 1;
    case VG_STROKE_JOIN_STYLE:   o[0] = (float)C->join; return 1;
    case VG_STROKE_MITER_LIMIT:  o[0] = C->miter; return 1;
    case VG_STROKE_DASH_PATTERN: memcpy(o, C->dash, C->ndash * sizeof(float)); return C->ndash;
    case VG_STROKE_DASH_PHASE:   o[0] = C->dash_phase; return 1;
    case VG_STROKE_DASH_PHASE_RESET: o[0] = (float)C->phase_reset; return 1;
    case VG_CLEAR_COLOR:         memcpy(o, C->clear, 16); return 4;
    case VG_TILE_FILL_COLOR:     memcpy(o, C->tile, 16); return 4;
    case VG_SCISSORING:          o[0] = (float)C->scissoring; return 1;
    case VG_SCISSOR_RECTS:       for(int i = 0; i < C->nrects * 4; i++) o[i] = (float)C->rects[i]; return C->nrects * 4;
    case VG_MAX_SCISSOR_RECTS:   o[0] = MAXRECTS; return 1;
    case VG_MAX_DASH_COUNT:      o[0] = MAXDASH; return 1;
    case VG_MAX_COLOR_RAMP_STOPS:o[0] = MAXSTOPS; return 1;
    case VG_MAX_FLOAT:           o[0] = FLT_MAX; return 1;
    case VG_GLYPH_ORIGIN:        o[0] = C->gorigin[0]; o[1] = C->gorigin[1]; return 2;
    case VG_MAX_IMAGE_WIDTH: case VG_MAX_IMAGE_HEIGHT: o[0] = (float)C->max_tex; return 1;
    case VG_MAX_IMAGE_PIXELS:    o[0] = (float)C->max_tex * (float)C->max_tex; return 1;
    case VG_MAX_IMAGE_BYTES:     o[0] = (float)C->max_tex * (float)C->max_tex * 4.f; return 1;
    case VG_MAX_KERNEL_SIZE: case VG_MAX_SEPARABLE_KERNEL_SIZE: o[0] = (float)MAXKERNEL; return 1;
    case VG_MAX_GAUSSIAN_STD_DEVIATION: o[0] = MAXSIGMA; return 1;
    case VG_MAX_AVERAGE_BLUR_DIMENSION_KHR: o[0] = MAXAVGDIM; return 1;
    case VG_AVERAGE_BLUR_DIMENSION_RESOLUTION_KHR: o[0] = AVGRES; return 1;
    case VG_MAX_AVERAGE_BLUR_ITERATIONS_KHR: o[0] = (float)MAXAVGITER; return 1;
    default:
        if((int)t >= GI_BASE && (int)t < GI_BASE + 256){ o[0] = (float)C->gi[(int)t - GI_BASE]; return 1; }
        return -1;
    }
}

static void st_set(VGParamType t, VGint n, const VGfloat *v){
    switch((int)t){
    case VG_MATRIX_MODE:
        if(n != 1 || v[0] < MATRIX_BASE || v[0] >= MATRIX_BASE + NMATRICES){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->mode = (int)v[0] - MATRIX_BASE; return;
    case VG_FILL_RULE:
        if(n != 1 || ((int)v[0] != VG_EVEN_ODD && (int)v[0] != VG_NON_ZERO)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->fill_rule = (int)v[0]; return;
    case VG_STROKE_LINE_WIDTH:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->stroke_w = v[0]; return;
    case VG_STROKE_CAP_STYLE:
        if(n != 1 || ((int)v[0] != VG_CAP_BUTT && (int)v[0] != VG_CAP_ROUND && (int)v[0] != VG_CAP_SQUARE)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->cap = (int)v[0]; return;
    case VG_STROKE_JOIN_STYLE:
        if(n != 1 || ((int)v[0] != VG_JOIN_MITER && (int)v[0] != VG_JOIN_ROUND && (int)v[0] != VG_JOIN_BEVEL)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->join = (int)v[0]; return;
    case VG_STROKE_MITER_LIMIT:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->miter = v[0] < 1.f ? 1.f : v[0]; return;
    case VG_STROKE_DASH_PATTERN: {
        for(int i = 0; i < n; i++) if(v[i] < 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->ndash = n > MAXDASH ? MAXDASH : n;
        if(C->ndash) memcpy(C->dash, v, C->ndash * sizeof(float));
        return; }
    case VG_STROKE_DASH_PHASE:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->dash_phase = v[0]; return;
    case VG_STROKE_DASH_PHASE_RESET:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->phase_reset = v[0] != 0; return;
    case VG_CLEAR_COLOR: case VG_TILE_FILL_COLOR: {
        if(n != 4){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        float *dst = (t == VG_CLEAR_COLOR) ? C->clear : C->tile;
        for(int i = 0; i < 4; i++) dst[i] = v[i] < 0 ? 0 : (v[i] > 1 ? 1 : v[i]);
        return; }
    case VG_SCISSORING:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->scissoring = v[0] != 0; return;
    case VG_SCISSOR_RECTS: {
        if(n % 4){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        int nr = n / 4; if(nr > MAXRECTS) nr = MAXRECTS;
        for(int i = 0; i < nr * 4; i++) C->rects[i] = (VGint)v[i];
        C->nrects = nr; return; }
    case VG_GLYPH_ORIGIN:
        if(n != 2){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->gorigin[0] = v[0]; C->gorigin[1] = v[1]; return;
    case VG_BLEND_MODE:
        if(n != 1 || v[0] < VG_BLEND_SRC || (v[0] > VG_BLEND_ADDITIVE && (v[0] < VG_BLEND_OVERLAY_KHR || v[0] > VG_BLEND_XOR_KHR))){
            seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->gi[VG_BLEND_MODE - GI_BASE] = (int)v[0]; return;
    case VG_IMAGE_MODE:
        if(n != 1 || v[0] < VG_DRAW_IMAGE_NORMAL || v[0] > VG_DRAW_IMAGE_STENCIL){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->gi[VG_IMAGE_MODE - GI_BASE] = (int)v[0]; return;
    case VG_MASKING:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        C->gi[VG_MASKING - GI_BASE] = v[0] != 0; return;
    case VG_MAX_SCISSOR_RECTS: case VG_MAX_DASH_COUNT: case VG_MAX_COLOR_RAMP_STOPS: case VG_MAX_FLOAT:
    case VG_MAX_IMAGE_WIDTH: case VG_MAX_IMAGE_HEIGHT: case VG_MAX_IMAGE_PIXELS: case VG_MAX_IMAGE_BYTES:
    case VG_MAX_KERNEL_SIZE: case VG_MAX_SEPARABLE_KERNEL_SIZE: case VG_MAX_GAUSSIAN_STD_DEVIATION:
    case VG_MAX_AVERAGE_BLUR_DIMENSION_KHR: case VG_AVERAGE_BLUR_DIMENSION_RESOLUTION_KHR: case VG_MAX_AVERAGE_BLUR_ITERATIONS_KHR:
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return;
    default:
        if((int)t >= GI_BASE && (int)t < GI_BASE + 256 && n == 1){ C->gi[(int)t - GI_BASE] = (int)v[0]; return; }
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return;
    }
}

SHAPI void vgSetf(VGParamType t, VGfloat v){ if(C) st_set(t, 1, &v); }
SHAPI void vgSeti(VGParamType t, VGint v){ VGfloat f = (VGfloat)v; if(C) st_set(t, 1, &f); }
SHAPI void vgSetfv(VGParamType t, VGint n, const VGfloat *v){
    if(!C) return;
    if(n < 0 || (n && !v)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    st_set(t, n, v);
}
SHAPI void vgSetiv(VGParamType t, VGint n, const VGint *v){
    if(!C) return;
    if(n < 0 || (n && !v)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    VGfloat tmp[MAXRECTS * 4 + 4];
    int m = n > (int)(sizeof tmp / sizeof *tmp) ? (int)(sizeof tmp / sizeof *tmp) : n;
    if(t == VG_SCISSOR_RECTS) m &= ~3;
    for(int i = 0; i < m; i++) tmp[i] = (VGfloat)v[i];
    st_set(t, m, tmp);
}

SHAPI VGfloat vgGetf(VGParamType t){
    VGfloat tmp[MAXRECTS * 4 + 4];
    if(!C) return 0;
    int n = st_get(t, tmp);
    if(n < 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return 0; }
    return n ? tmp[0] : 0;
}
SHAPI VGint vgGeti(VGParamType t){ return (VGint)vgGetf(t); }
SHAPI VGint vgGetVectorSize(VGParamType t){
    VGfloat tmp[MAXRECTS * 4 + 4];
    if(!C) return 0;
    int n = st_get(t, tmp);
    if(n < 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return 0; }
    return n;
}
SHAPI void vgGetfv(VGParamType t, VGint count, VGfloat *out){
    VGfloat tmp[MAXRECTS * 4 + 4];
    if(!C) return;
    int n = st_get(t, tmp);
    if(n < 0 || count != n || (n && !out)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(n) memcpy(out, tmp, n * sizeof(float));
}
SHAPI void vgGetiv(VGParamType t, VGint count, VGint *out){
    VGfloat tmp[MAXRECTS * 4 + 4];
    if(!C) return;
    int n = st_get(t, tmp);
    if(n < 0 || count != n || (n && !out)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    for(int i = 0; i < n; i++) out[i] = (VGint)tmp[i];
}

/* ================= paint ================= */
static void paint_default_ramp(SHPaint *p){
    p->ns = 2;
    p->so[0] = 0; p->sc[0][0] = 0; p->sc[0][1] = 0; p->sc[0][2] = 0; p->sc[0][3] = 1;
    p->so[1] = 1; p->sc[1][0] = 1; p->sc[1][1] = 1; p->sc[1][2] = 1; p->sc[1][3] = 1;
}
static float clamp01(float x){ return x < 0 ? 0 : (x > 1 ? 1 : x); }

/* stops: n floats = (offset,r,g,b,a)*k. Invalid offsets are dropped; implicit end stops are added. */
static void paint_set_stops(SHPaint *p, int n, const VGfloat *v){
    int cnt = n / 5, kept = 0; float last = 0;
    VGfloat so[MAXSTOPS]; VGfloat sc[MAXSTOPS][4];
    for(int i = 0; i < cnt && kept < MAXSTOPS - 2; i++){
        const VGfloat *s = v + i * 5;
        if(s[0] < 0 || s[0] > 1 || s[0] < last) continue;
        so[kept] = s[0]; last = s[0];
        for(int k = 0; k < 4; k++) sc[kept][k] = clamp01(s[1 + k]);
        kept++;
    }
    if(!kept){ paint_default_ramp(p); return; }
    p->ns = 0;
    if(so[0] > 0){ p->so[0] = 0; memcpy(p->sc[0], sc[0], 16); p->ns = 1; }
    for(int i = 0; i < kept; i++){ p->so[p->ns] = so[i]; memcpy(p->sc[p->ns], sc[i], 16); p->ns++; }
    if(so[kept-1] < 1){ p->so[p->ns] = 1; memcpy(p->sc[p->ns], sc[kept-1], 16); p->ns++; }
}

SHAPI VGPaint vgCreatePaint(void){
    SHPaint *p = calloc(1, sizeof *p);
    if(!p){ seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    p->type = VG_PAINT_TYPE_COLOR; p->color[3] = 1;
    p->lin[2] = 1; p->rad[4] = 1; p->spread = 0; p->tiling = VG_TILE_FILL;
    paint_default_ramp(p);
    VGPaint h = h_new(p, K_PAINT);
    if(h == VG_INVALID_HANDLE){ free(p); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return h;
}
SHAPI void vgDestroyPaint(VGPaint h){
    SHPaint *p = h_get(h, K_PAINT);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(C){ if(C->fill_paint == h) C->fill_paint = VG_INVALID_HANDLE;
           if(C->stroke_paint == h) C->stroke_paint = VG_INVALID_HANDLE; }
    h_free(h); free(p);
}
SHAPI void vgSetPaint(VGPaint p, VGbitfield m){
    if(!C) return;
    if(p != VG_INVALID_HANDLE && !h_get(p, K_PAINT)){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(m & VG_FILL_PATH)   C->fill_paint = p;
    if(m & VG_STROKE_PATH) C->stroke_paint = p;
}
SHAPI VGPaint vgGetPaint(VGbitfield m){
    if(!C) return VG_INVALID_HANDLE;
    return (m & VG_FILL_PATH) ? C->fill_paint : C->stroke_paint;
}
SHAPI void vgSetColor(VGPaint h, VGuint rgba){
    SHPaint *p = h_get(h, K_PAINT);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    p->color[0] = ((rgba >> 24) & 255) / 255.f; p->color[1] = ((rgba >> 16) & 255) / 255.f;
    p->color[2] = ((rgba >>  8) & 255) / 255.f; p->color[3] = (rgba & 255) / 255.f;
}
SHAPI VGuint vgGetColor(VGPaint h){
    SHPaint *p = h_get(h, K_PAINT);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return 0; }
    VGuint r = 0;
    for(int i = 0; i < 4; i++) r = (r << 8) | (VGuint)(clamp01(p->color[i]) * 255.f + 0.5f);
    return r;
}

/* ================= object parameters (paint / path) ================= */
static int path_num_coords(const SHPath *p){ return p->ndata; }

static int obj_get(VGHandle h, VGint t, VGfloat *o){
    SHPaint *pt = h_get(h, K_PAINT);
    if(pt){
        switch(t){
        case VG_PAINT_TYPE: o[0] = (float)pt->type; return 1;
        case VG_PAINT_COLOR: memcpy(o, pt->color, 16); return 4;
        case VG_PAINT_COLOR_RAMP_SPREAD_MODE: o[0] = (float)(VG_COLOR_RAMP_SPREAD_PAD + pt->spread); return 1;
        case VG_PAINT_COLOR_RAMP_PREMULTIPLIED: o[0] = (float)pt->pre; return 1;
        case VG_PAINT_COLOR_RAMP_STOPS:
            for(int i = 0; i < pt->ns; i++){ o[i*5] = pt->so[i]; memcpy(o + i*5 + 1, pt->sc[i], 16); }
            return pt->ns * 5;
        case VG_PAINT_LINEAR_GRADIENT: memcpy(o, pt->lin, 16); return 4;
        case VG_PAINT_RADIAL_GRADIENT: memcpy(o, pt->rad, 20); return 5;
        case VG_PAINT_PATTERN_TILING_MODE: o[0] = (float)pt->tiling; return 1;
        default: seterr(VG_ILLEGAL_ARGUMENT_ERROR); return -1;
        }
    }
    SHPath *pa = h_get(h, K_PATH);
    if(pa){
        switch(t){
        case VG_PATH_FORMAT:       o[0] = (float)VG_PATH_FORMAT_STANDARD; return 1;
        case VG_PATH_DATATYPE:     o[0] = (float)pa->datatype; return 1;
        case VG_PATH_SCALE:        o[0] = pa->scale; return 1;
        case VG_PATH_BIAS:         o[0] = pa->bias; return 1;
        case VG_PATH_NUM_SEGMENTS: o[0] = (float)pa->nseg; return 1;
        case VG_PATH_NUM_COORDS:   o[0] = (float)path_num_coords(pa); return 1;
        default: seterr(VG_ILLEGAL_ARGUMENT_ERROR); return -1;
        }
    }
    SHImage *im = h_get(h, K_IMAGE);
    if(im){
        switch(t){
        case VG_IMAGE_FORMAT: o[0] = (float)im->fmt; return 1;
        case VG_IMAGE_WIDTH:  o[0] = (float)im->w; return 1;
        case VG_IMAGE_HEIGHT: o[0] = (float)im->h; return 1;
        default: seterr(VG_ILLEGAL_ARGUMENT_ERROR); return -1;
        }
    }
    SHFont *fo = h_get(h, K_FONT);
    if(fo){
        if(t == VG_FONT_NUM_GLYPHS){ o[0] = (float)fo->n; return 1; }
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return -1;
    }
    if(h_get(h, K_MASK)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return -1; }
    seterr(VG_BAD_HANDLE_ERROR); return -1;
}

static void obj_set(VGHandle h, VGint t, VGint n, const VGfloat *v){
    SHPaint *p = h_get(h, K_PAINT);
    if(!p){
        int other = h_get(h, K_PATH) || h_get(h, K_IMAGE) || h_get(h, K_MASK) || h_get(h, K_FONT);
        seterr(other ? VG_ILLEGAL_ARGUMENT_ERROR : VG_BAD_HANDLE_ERROR); return;
    }
    if(n < 0 || (n && !v)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    switch(t){
    case VG_PAINT_TYPE:
        if(n != 1 || ((int)v[0] != VG_PAINT_TYPE_COLOR && (int)v[0] != VG_PAINT_TYPE_LINEAR_GRADIENT &&
                      (int)v[0] != VG_PAINT_TYPE_RADIAL_GRADIENT && (int)v[0] != VG_PAINT_TYPE_PATTERN)){
            seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        p->type = (int)v[0]; return;
    case VG_PAINT_COLOR:
        if(n != 4){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        for(int i = 0; i < 4; i++) p->color[i] = clamp01(v[i]);
        return;
    case VG_PAINT_COLOR_RAMP_SPREAD_MODE: {
        int s = n == 1 ? (int)v[0] - VG_COLOR_RAMP_SPREAD_PAD : -1;
        if(s < 0 || s > 2){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        p->spread = s; return; }
    case VG_PAINT_COLOR_RAMP_PREMULTIPLIED:
        if(n != 1){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        p->pre = v[0] != 0; return;
    case VG_PAINT_COLOR_RAMP_STOPS:
        if(n % 5){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        paint_set_stops(p, n, v); return;
    case VG_PAINT_LINEAR_GRADIENT:
        if(n != 4){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        memcpy(p->lin, v, 16); return;
    case VG_PAINT_RADIAL_GRADIENT:
        if(n != 5 || v[4] <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        memcpy(p->rad, v, 20); return;
    case VG_PAINT_PATTERN_TILING_MODE:
        if(n != 1 || v[0] < VG_TILE_FILL || v[0] > VG_TILE_REFLECT){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        p->tiling = (int)v[0]; return;
    default: seterr(VG_ILLEGAL_ARGUMENT_ERROR); return;
    }
}

SHAPI void vgSetParameterf(VGHandle h, VGint t, VGfloat v){ obj_set(h, t, 1, &v); }
SHAPI void vgSetParameteri(VGHandle h, VGint t, VGint v){ VGfloat f = (VGfloat)v; obj_set(h, t, 1, &f); }
SHAPI void vgSetParameterfv(VGHandle h, VGint t, VGint n, const VGfloat *v){ obj_set(h, t, n, v); }
SHAPI void vgSetParameteriv(VGHandle h, VGint t, VGint n, const VGint *v){
    VGfloat tmp[16];
    if(n < 0 || n > 16 || (n && !v)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    for(int i = 0; i < n; i++) tmp[i] = (VGfloat)v[i];
    obj_set(h, t, n, tmp);
}
SHAPI VGfloat vgGetParameterf(VGHandle h, VGint t){
    VGfloat tmp[MAXSTOPS * 5 + 4]; int n = obj_get(h, t, tmp); return n > 0 ? tmp[0] : 0;
}
SHAPI VGint vgGetParameteri(VGHandle h, VGint t){ return (VGint)vgGetParameterf(h, t); }
SHAPI VGint vgGetParameterVectorSize(VGHandle h, VGint t){
    VGfloat tmp[MAXSTOPS * 5 + 4]; int n = obj_get(h, t, tmp); return n < 0 ? 0 : n;
}
SHAPI void vgGetParameterfv(VGHandle h, VGint t, VGint count, VGfloat *out){
    VGfloat tmp[MAXSTOPS * 5 + 4]; int n = obj_get(h, t, tmp);
    if(n < 0) return;
    if(count != n || (n && !out)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(n) memcpy(out, tmp, n * sizeof(float));
}
SHAPI void vgGetParameteriv(VGHandle h, VGint t, VGint count, VGint *out){
    VGfloat tmp[MAXSTOPS * 5 + 4]; int n = obj_get(h, t, tmp);
    if(n < 0) return;
    if(count != n || (n && !out)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    for(int i = 0; i < n; i++) out[i] = (VGint)tmp[i];
}

/* ================= path storage ================= */
static int seg_np(int cmd){
    switch(cmd){
    case VG_CLOSE_PATH: return 0;
    case VG_MOVE_TO: case VG_LINE_TO: case VG_SQUAD_TO: return 2;
    case VG_HLINE_TO: case VG_VLINE_TO: return 1;
    case VG_QUAD_TO: case VG_SCUBIC_TO: return 4;
    case VG_CUBIC_TO: return 6;
    case VG_SCCWARC_TO: case VG_SCWARC_TO: case VG_LCCWARC_TO: case VG_LCWARC_TO: return 5;
    default: return -1;
    }
}

static int push(SHPath *p, VGubyte s, int n, const VGfloat *d){
    if(p->nseg >= p->sc){
        int nc = p->sc ? p->sc * 2 : 64;
        VGubyte *t = realloc(p->seg, nc); if(!t) return 0;
        p->seg = t; p->sc = nc;
    }
    if(p->ndata + n > p->dc){
        int nc = p->dc ? p->dc * 2 : 256; while(nc < p->ndata + n) nc *= 2;
        VGfloat *t = realloc(p->data, nc * sizeof(VGfloat)); if(!t) return 0;
        p->data = t; p->dc = nc;
    }
    p->seg[p->nseg++] = s;
    if(n) memcpy(p->data + p->ndata, d, n * sizeof(VGfloat));
    p->ndata += n;
    return 1;
}

SHAPI VGPath vgCreatePath(VGint f, VGPathDatatype t, VGfloat s, VGfloat b, VGint sc, VGint dc, VGbitfield c){
    (void)sc; (void)dc; (void)c;
    if(f != VG_PATH_FORMAT_STANDARD){ seterr(VG_UNSUPPORTED_PATH_FORMAT_ERROR); return VG_INVALID_HANDLE; }
    if(t != VG_PATH_DATATYPE_S_8 && t != VG_PATH_DATATYPE_S_16 && t != VG_PATH_DATATYPE_S_32 && t != VG_PATH_DATATYPE_F){
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    if(s == 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return VG_INVALID_HANDLE; }
    SHPath *p = calloc(1, sizeof *p);
    if(!p){ seterr(VG_OUT_OF_MEMORY_ERROR); return VG_INVALID_HANDLE; }
    p->datatype = t; p->scale = s; p->bias = b;
    VGPath h = h_new(p, K_PATH);
    if(h == VG_INVALID_HANDLE){ free(p); seterr(VG_OUT_OF_MEMORY_ERROR); }
    return h;
}
SHAPI void vgDestroyPath(VGPath h){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    h_free(h); free(p->seg); free(p->data); free(p);
}
SHAPI void vgClearPath(VGPath h, VGbitfield c){
    (void)c; SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    p->nseg = p->ndata = 0;
}
SHAPI VGbitfield vgGetPathCapabilities(VGPath h){
    if(!h_get(h, K_PATH)){ seterr(VG_BAD_HANDLE_ERROR); return 0; }
    return VG_PATH_CAPABILITY_ALL;
}
SHAPI void vgRemovePathCapabilities(VGPath h, VGbitfield c){
    (void)c; if(!h_get(h, K_PATH)) seterr(VG_BAD_HANDLE_ERROR);   /* capabilities are not enforced */
}

static float rdc(const void *d, int dt, int k){
    switch(dt){
    case VG_PATH_DATATYPE_S_8:  return (float)((const VGbyte*)d)[k];
    case VG_PATH_DATATYPE_S_16: return (float)((const VGshort*)d)[k];
    case VG_PATH_DATATYPE_S_32: return (float)((const VGint*)d)[k];
    default:                    return ((const VGfloat*)d)[k];
    }
}

SHAPI void vgAppendPathData(VGPath h, VGint n, const VGubyte *segs, const void *data){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(n <= 0 || !segs){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    int total = 0;
    for(int i = 0; i < n; i++){
        int np = seg_np(segs[i] & 0x1E);
        if(np < 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
        total += np;
    }
    if(total && !data){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    int k = 0;
    for(int i = 0; i < n; i++){
        int np = seg_np(segs[i] & 0x1E);
        VGfloat v[6];
        for(int j = 0; j < np; j++) v[j] = p->scale * rdc(data, p->datatype, k++) + p->bias;
        if(!push(p, segs[i], np, v)){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    }
}
SHAPI void vgAppendPath(VGPath dst, VGPath src){
    SHPath *d = h_get(dst, K_PATH), *s = h_get(src, K_PATH);
    if(!d || !s){ seterr(VG_BAD_HANDLE_ERROR); return; }
    const VGfloat *v = s->data;
    int ns = s->nseg;
    for(int i = 0; i < ns; i++){
        int np = seg_np(s->seg[i] & 0x1E);
        if(!push(d, s->seg[i], np, v)){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
        v += np;
    }
}
SHAPI VGboolean vgGetPathInfoSH(VGPath h, VGint *datatype, VGfloat *scale, VGfloat *bias){
    SHPath *p = h_get(h, K_PATH);
    if(!p) return VG_FALSE;
    if(datatype) *datatype = p->datatype;
    if(scale) *scale = p->scale;
    if(bias) *bias = p->bias;
    return VG_TRUE;
}

/* ================= flattening ================= */
typedef struct { float *p; int n, cap; } FBuf;
static int fb_grow(FBuf *b, int add){
    if(b->n + add <= b->cap) return 1;
    int nc = b->cap ? b->cap : 1024; while(nc < b->n + add) nc *= 2;
    float *t = realloc(b->p, nc * sizeof(float)); if(!t) return 0;
    b->p = t; b->cap = nc; return 1;
}
static void fb_xy(FBuf *b, float x, float y){ if(fb_grow(b, 2)){ b->p[b->n++] = x; b->p[b->n++] = y; } }
static void fb_tri(FBuf *b, float ax, float ay, float bx, float by, float cx, float cy){
    if(!fb_grow(b, 6)) return;
    float *q = b->p + b->n;
    q[0]=ax; q[1]=ay; q[2]=bx; q[3]=by; q[4]=cx; q[5]=cy; b->n += 6;
}

typedef struct { FBuf pts; int *st, *cnt; unsigned char *cl; int nc, cap, oom; int track, curseg, *sg, sgcap; } Flat;
static void fl_free(Flat *f){ free(f->pts.p); free(f->st); free(f->cnt); free(f->cl); free(f->sg); memset(f, 0, sizeof *f); }
static void fl_drop_single(Flat *f){
    if(f->nc && f->cnt[f->nc-1] == 1 && !f->cl[f->nc-1]){ f->pts.n -= 2; f->nc--; }
}
static void fl_begin(Flat *f){
    if(f->oom) return;
    fl_drop_single(f);
    if(f->nc >= f->cap){
        int nc = f->cap ? f->cap * 2 : 16;
        int *a = realloc(f->st, nc * sizeof(int)); if(a) f->st = a;
        int *b = realloc(f->cnt, nc * sizeof(int)); if(b) f->cnt = b;
        unsigned char *c = realloc(f->cl, nc); if(c) f->cl = c;
        if(!a || !b || !c){ f->oom = 1; return; }
        f->cap = nc;
    }
    f->st[f->nc] = f->pts.n / 2; f->cnt[f->nc] = 0; f->cl[f->nc] = 0; f->nc++;
}
static void fl_add(Flat *f, float x, float y){
    if(f->oom || !f->nc) return;
    int before = f->pts.n; fb_xy(&f->pts, x, y);
    if(f->pts.n == before){ f->oom = 1; return; }
    f->cnt[f->nc-1]++;
    if(f->track){                         /* remember which path segment produced each point */
        int idx = f->pts.n / 2 - 1;
        if(idx >= f->sgcap){
            int nc = f->sgcap ? f->sgcap * 2 : 256; while(nc <= idx) nc *= 2;
            int *t = realloc(f->sg, nc * sizeof(int)); if(!t){ f->oom = 1; return; }
            f->sg = t; f->sgcap = nc;
        }
        f->sg[idx] = f->curseg;
    }
}

static int nsteps(float len_px){
    int n = (int)ceilf(sqrtf(7.5f * len_px));      /* ~0.1 px flatness */
    return n < 4 ? 4 : (n > 200 ? 200 : n);
}
static void quad_flat(Flat *f, float x0, float y0, float x1, float y1, float x2, float y2, float sc){
    int n = nsteps((hypotf(x1-x0, y1-y0) + hypotf(x2-x1, y2-y1)) * sc);
    for(int s = 1; s <= n; s++){
        float t = (float)s / n, u = 1 - t;
        fl_add(f, u*u*x0 + 2*u*t*x1 + t*t*x2, u*u*y0 + 2*u*t*y1 + t*t*y2);
    }
}
static void cubic_flat(Flat *f, float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, float sc){
    int n = nsteps((hypotf(x1-x0, y1-y0) + hypotf(x2-x1, y2-y1) + hypotf(x3-x2, y3-y2)) * sc);
    for(int s = 1; s <= n; s++){
        float t = (float)s / n, u = 1 - t;
        fl_add(f, u*u*u*x0 + 3*u*u*t*x1 + 3*u*t*t*x2 + t*t*t*x3,
                  u*u*u*y0 + 3*u*u*t*y1 + 3*u*t*t*y2 + t*t*t*y3);
    }
}
static float arc_step(float r_px){ return r_px > 0.15f ? 2.f * acosf(1.f - 0.1f / r_px) : PI_F / 2;   /* 0.1 px tolerance */ }

/* SVG-style endpoint arc -> centre parameterisation (SVG 1.1 F.6.5) */
typedef struct { float cx, cy, rx, ry, c, s, t1, dt; } ArcP;
static int arc_center(float x0, float y0, float rx, float ry, float rot_deg,
                      float x, float y, int large, int sweep, ArcP *o){
    rx = fabsf(rx); ry = fabsf(ry);
    if(rx < 1e-9f || ry < 1e-9f || (x0 == x && y0 == y)) return 0;
    float phi = rot_deg * PI_F / 180.f, c = cosf(phi), s = sinf(phi);
    float dx2 = (x0 - x) * .5f, dy2 = (y0 - y) * .5f;
    float x1p = c*dx2 + s*dy2, y1p = -s*dx2 + c*dy2;
    float lam = (x1p*x1p)/(rx*rx) + (y1p*y1p)/(ry*ry);
    if(lam > 1.f){ float sl = sqrtf(lam); rx *= sl; ry *= sl; }
    float rx2 = rx*rx, ry2 = ry*ry;
    float num = rx2*ry2 - rx2*y1p*y1p - ry2*x1p*x1p, den = rx2*y1p*y1p + ry2*x1p*x1p;
    float co = den > 0 ? sqrtf(fmaxf(0.f, num / den)) : 0.f;
    if(large == sweep) co = -co;
    float cxp = co * rx * y1p / ry, cyp = -co * ry * x1p / rx;
    o->cx = c*cxp - s*cyp + (x0 + x) * .5f; o->cy = s*cxp + c*cyp + (y0 + y) * .5f;
    o->rx = rx; o->ry = ry; o->c = c; o->s = s;
    o->t1 = atan2f((y1p - cyp)/ry, (x1p - cxp)/rx);
    float t2 = atan2f((-y1p - cyp)/ry, (-x1p - cxp)/rx);
    float dt = t2 - o->t1;
    if(!sweep && dt > 0) dt -= 2*PI_F; else if(sweep && dt < 0) dt += 2*PI_F;
    o->dt = dt;
    return 1;
}
static void arc_flat(Flat *f, float x0, float y0, float rx, float ry, float rot_deg,
                     float x, float y, int large, int sweep, float sc){
    ArcP a;
    if(!arc_center(x0, y0, rx, ry, rot_deg, x, y, large, sweep, &a)){ fl_add(f, x, y); return; }
    float step = arc_step(fmaxf(a.rx, a.ry) * sc);
    int n = (int)ceilf(fabsf(a.dt) / step); if(n < 4) n = 4; if(n > 256) n = 256;
    for(int i = 1; i < n; i++){
        float th = a.t1 + a.dt * i / n, ex = a.rx * cosf(th), ey = a.ry * sinf(th);
        fl_add(f, a.c*ex - a.s*ey + a.cx, a.s*ex + a.c*ey + a.cy);
    }
    fl_add(f, x, y);
}

static void flatten(const SHPath *p, float sc, Flat *f){
    const float *d = p->data;
    float cx = 0, cy = 0, sx = 0, sy = 0, lx = 0, ly = 0;
    int prev = 0, need = 1;                       /* prev: 1 quad, 2 cubic; need: start a subpath */
    for(int i = 0; i < p->nseg; i++){
        int cmd = p->seg[i] & 0x1E, rel = p->seg[i] & 1;
        float ox = rel ? cx : 0, oy = rel ? cy : 0;
        f->curseg = i;
        if(cmd == VG_CLOSE_PATH){
            if(!need && f->nc){ f->cl[f->nc-1] = 1; if(f->track) fl_add(f, sx, sy); }
            cx = sx; cy = sy; need = 1; prev = 0; continue;
        }
        if(cmd == VG_MOVE_TO){
            cx = sx = ox + d[0]; cy = sy = oy + d[1]; d += 2;
            fl_begin(f); fl_add(f, cx, cy); need = 0; prev = 0; continue;
        }
        if(need){ fl_begin(f); fl_add(f, cx, cy); need = 0; }
        switch(cmd){
        case VG_LINE_TO:  cx = ox + d[0]; cy = oy + d[1]; d += 2; fl_add(f, cx, cy); prev = 0; break;
        case VG_HLINE_TO: cx = ox + d[0]; d += 1; fl_add(f, cx, cy); prev = 0; break;
        case VG_VLINE_TO: cy = oy + d[0]; d += 1; fl_add(f, cx, cy); prev = 0; break;
        case VG_QUAD_TO: {
            float x1 = ox + d[0], y1 = oy + d[1], x2 = ox + d[2], y2 = oy + d[3]; d += 4;
            quad_flat(f, cx, cy, x1, y1, x2, y2, sc);
            lx = x1; ly = y1; cx = x2; cy = y2; prev = 1; break; }
        case VG_SQUAD_TO: {
            float x1 = prev == 1 ? 2*cx - lx : cx, y1 = prev == 1 ? 2*cy - ly : cy;
            float x2 = ox + d[0], y2 = oy + d[1]; d += 2;
            quad_flat(f, cx, cy, x1, y1, x2, y2, sc);
            lx = x1; ly = y1; cx = x2; cy = y2; prev = 1; break; }
        case VG_CUBIC_TO: {
            float x1 = ox + d[0], y1 = oy + d[1], x2 = ox + d[2], y2 = oy + d[3], x3 = ox + d[4], y3 = oy + d[5]; d += 6;
            cubic_flat(f, cx, cy, x1, y1, x2, y2, x3, y3, sc);
            lx = x2; ly = y2; cx = x3; cy = y3; prev = 2; break; }
        case VG_SCUBIC_TO: {
            float x1 = prev == 2 ? 2*cx - lx : cx, y1 = prev == 2 ? 2*cy - ly : cy;
            float x2 = ox + d[0], y2 = oy + d[1], x3 = ox + d[2], y3 = oy + d[3]; d += 4;
            cubic_flat(f, cx, cy, x1, y1, x2, y2, x3, y3, sc);
            lx = x2; ly = y2; cx = x3; cy = y3; prev = 2; break; }
        case VG_SCCWARC_TO: case VG_SCWARC_TO: case VG_LCCWARC_TO: case VG_LCWARC_TO: {
            float x = ox + d[3], y = oy + d[4];
            int large = (cmd == VG_LCCWARC_TO || cmd == VG_LCWARC_TO);
            int ccw   = (cmd == VG_SCCWARC_TO || cmd == VG_LCCWARC_TO);   /* y-up: CCW = increasing angle */
            arc_flat(f, cx, cy, d[0], d[1], d[2], x, y, large, ccw, sc);
            d += 5; cx = x; cy = y; prev = 0; break; }
        }
    }
    fl_drop_single(f);
}

SHAPI void vgPathBounds(VGPath h, VGfloat *minx, VGfloat *miny, VGfloat *w, VGfloat *hh){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!minx || !miny || !w || !hh){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    Flat f; memset(&f, 0, sizeof f);
    flatten(p, 8.f, &f);                               /* finer sampling for tighter bounds */
    if(!f.pts.n){ *minx = *miny = 0; *w = *hh = -1; fl_free(&f); return; }
    float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
    for(int i = 0; i < f.pts.n; i += 2){
        float x = f.pts.p[i], y = f.pts.p[i+1];
        if(x < x0) x0 = x;
        if(x > x1) x1 = x;
        if(y < y0) y0 = y;
        if(y > y1) y1 = y;
    }
    *minx = x0; *miny = y0; *w = x1 - x0; *hh = y1 - y0;
    fl_free(&f);
}

/* ================= stroking ================= */
typedef struct { float hw, scale, miter; int cap, join; } SP;

static void fan(FBuf *o, float px, float py, float vx, float vy, float ang, float step){
    if(step < 1e-3f) step = 1e-3f;
    int k = (int)ceilf(fabsf(ang) / step); if(k < 1) k = 1; if(k > 128) k = 128;
    float ax = vx, ay = vy;
    for(int j = 1; j <= k; j++){
        float a = ang * j / k, c = cosf(a), s = sinf(a);
        float nx = vx*c - vy*s, ny = vx*s + vy*c;
        fb_tri(o, px, py, px + ax, py + ay, px + nx, py + ny);
        ax = nx; ay = ny;
    }
}

static void join_geom(FBuf *o, float px, float py, float d0x, float d0y, float d1x, float d1y, const SP *sp){
    float cross = d0x*d1y - d0y*d1x, dot = d0x*d1x + d0y*d1y, hw = sp->hw;
    if(fabsf(cross) < 1e-6f && dot > 0) return;                    /* collinear */
    float s = cross > 0 ? -1.f : 1.f;                              /* outer side */
    float n0x = -d0y, n0y = d0x, n1x = -d1y, n1y = d1x;
    float ax = px + s*hw*n0x, ay = py + s*hw*n0y, bx = px + s*hw*n1x, by = py + s*hw*n1y;
    if(sp->join == VG_JOIN_ROUND){
        float ang = atan2f(cross, dot);
        if(fabsf(cross) < 1e-6f && dot < 0) ang = -PI_F;           /* reversal: half circle round the tip */
        fan(o, px, py, s*hw*n0x, s*hw*n0y, ang, arc_step(hw * sp->scale));
        return;
    }
    if(sp->join == VG_JOIN_MITER && dot > -0.9999f && 2.f/(1.f + dot) <= sp->miter * sp->miter){
        float k = s*hw/(1.f + dot);
        float tx = px + (n0x + n1x)*k, ty = py + (n0y + n1y)*k;
        fb_tri(o, px, py, ax, ay, tx, ty);
        fb_tri(o, px, py, tx, ty, bx, by);
        return;
    }
    fb_tri(o, px, py, ax, ay, bx, by);                             /* bevel */
}

static void cap_geom(FBuf *o, float px, float py, float dx, float dy, const SP *sp){
    float hw = sp->hw, nx = -dy*hw, ny = dx*hw;
    if(sp->cap == VG_CAP_SQUARE){
        float ax = px + nx, ay = py + ny, bx = px - nx, by = py - ny;
        float cx = bx + dx*hw, cy = by + dy*hw, ex = ax + dx*hw, ey = ay + dy*hw;
        fb_tri(o, ax, ay, bx, by, cx, cy);
        fb_tri(o, ax, ay, cx, cy, ex, ey);
    } else if(sp->cap == VG_CAP_ROUND){
        fan(o, px, py, nx, ny, -PI_F, arc_step(hw * sp->scale));
    }
}

static void stroke_poly(FBuf *o, const float *pts, int n, int closed, const SP *sp){
    if(n < 1) return;
    float *q = malloc((size_t)n * 2 * sizeof(float)); if(!q) return;
    int m = 0;
    for(int i = 0; i < n; i++){
        if(m == 0 || hypotf(pts[i*2] - q[(m-1)*2], pts[i*2+1] - q[(m-1)*2+1]) > 1e-6f){
            q[m*2] = pts[i*2]; q[m*2+1] = pts[i*2+1]; m++;
        }
    }
    if(closed && m > 1 && hypotf(q[(m-1)*2] - q[0], q[(m-1)*2+1] - q[1]) <= 1e-6f) m--;
    float hw = sp->hw;
    if(m == 1){                                                    /* zero-length subpath */
        float x = q[0], y = q[1];
        if(sp->cap == VG_CAP_ROUND) fan(o, x, y, hw, 0, 2*PI_F, arc_step(hw * sp->scale));
        else if(sp->cap == VG_CAP_SQUARE){
            fb_tri(o, x-hw, y-hw, x+hw, y-hw, x+hw, y+hw);
            fb_tri(o, x-hw, y-hw, x+hw, y+hw, x-hw, y+hw);
        }
        free(q); return;
    }
    if(m < 2){ free(q); return; }
    int ns = closed ? m : m - 1;
    float *dir = malloc((size_t)ns * 2 * sizeof(float)); if(!dir){ free(q); return; }
    for(int i = 0; i < ns; i++){
        int j = (i + 1) % m;
        float dx = q[j*2] - q[i*2], dy = q[j*2+1] - q[i*2+1], l = hypotf(dx, dy);
        dir[i*2] = dx / l; dir[i*2+1] = dy / l;
        float nx = -dir[i*2+1]*hw, ny = dir[i*2]*hw;
        float ax = q[i*2], ay = q[i*2+1], bx = q[j*2], by = q[j*2+1];
        fb_tri(o, ax+nx, ay+ny, ax-nx, ay-ny, bx+nx, by+ny);
        fb_tri(o, bx+nx, by+ny, ax-nx, ay-ny, bx-nx, by-ny);
    }
    if(closed){
        for(int i = 0; i < m; i++){
            int pj = (i + ns - 1) % ns;
            join_geom(o, q[i*2], q[i*2+1], dir[pj*2], dir[pj*2+1], dir[i*2], dir[i*2+1], sp);
        }
    } else {
        for(int i = 1; i < ns; i++)
            join_geom(o, q[i*2], q[i*2+1], dir[(i-1)*2], dir[(i-1)*2+1], dir[i*2], dir[i*2+1], sp);
        cap_geom(o, q[(m-1)*2], q[(m-1)*2+1], dir[(ns-1)*2], dir[(ns-1)*2+1], sp);
        cap_geom(o, q[0], q[1], -dir[0], -dir[1], sp);
    }
    free(dir); free(q);
}

/* ---- dashing ---- */
typedef struct { int idx, on; float rem; } DS;
static void ds_init(DS *s, const float *pat, int np, float phase){
    float tot = 0; for(int i = 0; i < np; i++) tot += pat[i];
    float ph = fmodf(phase, tot); if(ph < 0) ph += tot;
    int idx = 0, guard = 0;
    while(ph >= pat[idx] && guard++ < 2*np + 2){ ph -= pat[idx]; idx = (idx + 1) % np; }
    s->idx = idx; s->rem = pat[idx] - ph; if(s->rem < 0) s->rem = 0; s->on = (idx % 2) == 0;
}
static void dash_contour(Flat *out, const float *pts, int n, int closed, const float *pat, int np, DS *s, int *budget){
    int tot = closed ? n + 1 : n;
    if(s->on){ fl_begin(out); fl_add(out, pts[0], pts[1]); }
    for(int i = 0; i + 1 < tot; i++){
        int a = i % n, b = (i + 1) % n;
        float ax = pts[a*2], ay = pts[a*2+1], bx = pts[b*2], by = pts[b*2+1];
        float L = hypotf(bx - ax, by - ay); if(L < 1e-9f) continue;
        float pos = 0;
        while(L - pos > s->rem && *budget > 0){
            pos += s->rem;
            float t = pos / L, px = ax + (bx - ax)*t, py = ay + (by - ay)*t;
            if(s->on) fl_add(out, px, py); else { fl_begin(out); fl_add(out, px, py); }
            s->on = !s->on; s->idx = (s->idx + 1) % np; s->rem = pat[s->idx]; (*budget)--;
        }
        s->rem -= (L - pos);
        if(s->on) fl_add(out, bx, by);
    }
}

/* ================= drawing ================= */
static int npass(void){ return C->scissoring ? C->nrects : 1; }
static int set_pass(int i){
    if(!C->scissoring){ glDisable(GL_SCISSOR_TEST); return 1; }
    if(i >= C->nrects) return 0;
    glEnable(GL_SCISSOR_TEST);
    glScissor(C->rects[i*4], C->rects[i*4+1], C->rects[i*4+2], C->rects[i*4+3]);
    return 1;
}

static int g_to_mask;          /* rendering path coverage into a mask: always solid white */

static void tex_filter(void){        /* filtering for the texture bound on the active unit */
    GLint f = (C->gi[VG_IMAGE_QUALITY - GI_BASE] == VG_IMAGE_QUALITY_NONANTIALIASED) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
}

static void bind_solid(const float *c){ glUniform1i(C->u.ptype, 0); glUniform4fv(C->u.col, 1, c); }

static void bind_paint(VGPaint h, int mi){
    SHPaint *p = h_get(h, K_PAINT);
    static const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
    VGfloat inv[9]; inv3(C->m[mi], inv);
    glUniformMatrix3fv(C->u.PI, 1, GL_FALSE, inv);
    if(g_to_mask){ bind_solid(white); return; }
    if(p && p->type == VG_PAINT_TYPE_PATTERN){
        SHImage *im = h_get(p->pattern, K_IMAGE);
        if(im){
            glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, im->t->id); tex_filter();
            glUniform1i(C->u.ptype, 3);
            glUniform2f(C->u.poff, (float)im->x, (float)im->y);
            glUniform2f(C->u.psz, (float)im->w, (float)im->h);
            glUniform2f(C->u.ptex, (float)im->t->w, (float)im->t->h);
            glUniform1i(C->u.tiling, p->tiling - VG_TILE_FILL);
            glUniform4fv(C->u.tilefill, 1, C->tile);
            return;
        }
    }
    if(!p || p->type == VG_PAINT_TYPE_COLOR || p->type == VG_PAINT_TYPE_PATTERN){   /* pattern without image: solid */
        bind_solid(p ? p->color : black);
        return;
    }
    glUniform1i(C->u.ptype, p->type == VG_PAINT_TYPE_LINEAR_GRADIENT ? 1 : 2);
    glUniform4fv(C->u.lin, 1, p->lin);
    float cx = p->rad[0], cy = p->rad[1], fx = p->rad[2], fy = p->rad[3], r = p->rad[4];
    float dx = fx - cx, dy = fy - cy, dist = hypotf(dx, dy);
    if(dist > 0.999f * r && dist > 0){ float k = 0.999f * r / dist; fx = cx + dx*k; fy = cy + dy*k; }
    glUniform4f(C->u.rad, cx, cy, fx, fy);
    glUniform1f(C->u.rr, r);
    glUniform1i(C->u.ns, p->ns);
    glUniform1fv(C->u.so, p->ns, p->so);
    glUniform4fv(C->u.sc, p->ns, &p->sc[0][0]);
    glUniform1i(C->u.spread, p->spread);
    glUniform1i(C->u.pre, p->pre);
}

static void do_fill(Flat *f){
    if(!f->nc) return;
    TESStesselator *t = tessNewTess(NULL); if(!t) return;
    int any = 0;
    for(int i = 0; i < f->nc; i++)
        if(f->cnt[i] >= 3){ tessAddContour(t, 2, f->pts.p + f->st[i]*2, 8, f->cnt[i]); any = 1; }
    if(any && tessTesselate(t, C->fill_rule == VG_EVEN_ODD ? TESS_WINDING_ODD : TESS_WINDING_NONZERO,
                            TESS_POLYGONS, 3, 2, NULL)){
        const float *v = tessGetVertices(t); const int *e = tessGetElements(t);
        int ne = tessGetElementCount(t), nv = tessGetVertexCount(t);
        GLuint *idx = ne > 0 ? malloc((size_t)ne * 3 * sizeof(GLuint)) : NULL;
        if(idx){
            int ni = 0;
            for(int i = 0; i < ne; i++){
                const int *tr = e + i*3;
                if(tr[0] < 0 || tr[1] < 0 || tr[2] < 0 || tr[0] >= nv || tr[1] >= nv || tr[2] >= nv) continue;
                idx[ni++] = tr[0]; idx[ni++] = tr[1]; idx[ni++] = tr[2];
            }
            if(ni){
                bind_paint(C->fill_paint, 2);
                glBindBuffer(GL_ARRAY_BUFFER, C->vbo);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)nv * 8, v, GL_STREAM_DRAW);
                glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, C->ibo);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)ni * sizeof(GLuint), idx, GL_STREAM_DRAW);
                for(int pi = 0; pi < npass(); pi++)
                    if(set_pass(pi)) glDrawElements(GL_TRIANGLES, ni, GL_UNSIGNED_INT, 0);
            }
            free(idx);
        }
    }
    tessDeleteTess(t);
}

static void do_stroke(Flat *f, float scale){
    if(C->stroke_w <= 0 || !f->nc) return;
    SP sp = { C->stroke_w * .5f, scale, C->miter, C->cap, C->join };
    FBuf o; memset(&o, 0, sizeof o);
    int np = C->ndash & ~1; float tot = 0;
    for(int i = 0; i < np; i++) tot += C->dash[i];
    if(np >= 2 && tot > 0){
        Flat d; memset(&d, 0, sizeof d);
        DS s; ds_init(&s, C->dash, np, C->dash_phase);
        int budget = 200000;
        for(int c = 0; c < f->nc; c++){
            if(f->cnt[c] < 1) continue;
            if(C->phase_reset) ds_init(&s, C->dash, np, C->dash_phase);
            dash_contour(&d, f->pts.p + f->st[c]*2, f->cnt[c], f->cl[c], C->dash, np, &s, &budget);
        }
        for(int c = 0; c < d.nc; c++) stroke_poly(&o, d.pts.p + d.st[c]*2, d.cnt[c], 0, &sp);
        fl_free(&d);
    } else {
        for(int c = 0; c < f->nc; c++) stroke_poly(&o, f->pts.p + f->st[c]*2, f->cnt[c], f->cl[c], &sp);
    }
    if(o.n >= 6){
        bind_paint(C->stroke_paint, 3);
        glBindBuffer(GL_ARRAY_BUFFER, C->vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)o.n * sizeof(float), o.p, GL_STREAM_DRAW);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
        for(int pi = 0; pi < npass(); pi++){
            if(!set_pass(pi)) continue;
            if(C->stencil_bits){            /* one hit per pixel: overlapping pieces are not blended twice */
                glEnable(GL_STENCIL_TEST); glStencilMask(0xFF);
                glClearStencil(0); glClear(GL_STENCIL_BUFFER_BIT);
                glStencilFunc(GL_EQUAL, 0, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
            }
            glDrawArrays(GL_TRIANGLES, 0, o.n / 2);
            if(C->stencil_bits) glDisable(GL_STENCIL_TEST);
        }
    }
    free(o.p);
}

/* Blend modes assume premultiplied output. Modes that GL can express are fixed-function; the others
 * (MULTIPLY, DARKEN, LIGHTEN and the KHR_advanced_blending separable modes) use the advanced program,
 * which reads the destination (framebuffer fetch on Mali, a snapshot texture elsewhere). */
static int blend_needs_shader(int m){
    return m == VG_BLEND_MULTIPLY || m == VG_BLEND_DARKEN || m == VG_BLEND_LIGHTEN ||
           (m >= VG_BLEND_OVERLAY_KHR && m <= VG_BLEND_HARDMIX_KHR);
}
static void apply_blend(void){
    glEnable(GL_BLEND);
    switch(C->gi[VG_BLEND_MODE - GI_BASE]){
    case VG_BLEND_SRC:      glBlendFunc(GL_ONE, GL_ZERO); break;
    case VG_BLEND_DST_OVER: glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE); break;
    case VG_BLEND_SRC_IN:   glBlendFunc(GL_DST_ALPHA, GL_ZERO); break;
    case VG_BLEND_DST_IN:   glBlendFunc(GL_ZERO, GL_SRC_ALPHA); break;
    case VG_BLEND_SCREEN:   glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;
    case VG_BLEND_ADDITIVE: glBlendFunc(GL_ONE, GL_ONE); break;
    case VG_BLEND_CLEAR_KHR:    glBlendFunc(GL_ZERO, GL_ZERO); break;
    case VG_BLEND_DST_KHR:      glBlendFunc(GL_ZERO, GL_ONE); break;
    case VG_BLEND_SRC_OUT_KHR:  glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ZERO); break;
    case VG_BLEND_DST_OUT_KHR:  glBlendFunc(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA); break;
    case VG_BLEND_SRC_ATOP_KHR: glBlendFunc(GL_DST_ALPHA, GL_ONE_MINUS_SRC_ALPHA); break;
    case VG_BLEND_DST_ATOP_KHR: glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_SRC_ALPHA); break;
    case VG_BLEND_XOR_KHR:      glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE_MINUS_SRC_ALPHA); break;
    default:                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;   /* SRC_OVER (and shader modes without a program) */
    }
}

static GLint g_vao, g_act;
static void draw_begin(int blend, int masked){
    int mode = C->gi[VG_BLEND_MODE - GI_BASE];
    int adv = blend && !g_to_mask && blend_needs_shader(mode) && adv_ready();
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &g_vao); glGetIntegerv(GL_ACTIVE_TEXTURE, &g_act);
    C->u = C->ul[adv ? 1 : 0];
    glBindVertexArray(C->vao); glUseProgram(adv ? C->aprog : C->prog);
    glUniform2f(C->u.vp, (float)C->w, (float)C->h); glUniform2f(C->u.surf, (float)C->w, (float)C->h);
    if(adv){
        glDisable(GL_BLEND);
        glUniform1i(C->u.bmode, mode);
        if(!C->adv_fetch) adv_copy_dst();
    } else if(blend) apply_blend(); else glDisable(GL_BLEND);
    if(masked && !g_to_mask && C->gi[VG_MASKING - GI_BASE]){
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, C->mask_tex[0]);
        glUniform1i(C->u.masking, 1);
    } else glUniform1i(C->u.masking, 0);
    glUniform1i(C->u.imode, 0);
}
static void draw_end(void){ glActiveTexture((GLenum)g_act); glBindVertexArray((GLuint)g_vao); }

static void mat_mul(const VGfloat *a, const VGfloat *b, VGfloat *r){
    for(int i = 0; i < 3; i++) for(int j = 0; j < 3; j++){
        r[j*3+i] = 0;
        for(int k = 0; k < 3; k++) r[j*3+i] += a[k*3+i] * b[j*3+k];
    }
}

/* draw_begin() must have been called */
static void path_draw_core(SHPath *p, VGbitfield mode, const VGfloat *M){
    glUniformMatrix3fv(C->u.M, 1, GL_FALSE, M);
    float sc = mat_scale(M);
    Flat f; memset(&f, 0, sizeof f);
    flatten(p, sc, &f);
    if(mode & VG_FILL_PATH)   do_fill(&f);
    if(mode & VG_STROKE_PATH) do_stroke(&f, sc);
    fl_free(&f);
}

SHAPI void vgDrawPath(VGPath h, VGbitfield mode){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!C) return;
    if(!(mode & (VG_FILL_PATH | VG_STROKE_PATH)) || (mode & ~(VGbitfield)(VG_FILL_PATH | VG_STROKE_PATH))){
        seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    draw_begin(1, 1);
    path_draw_core(p, mode, C->m[0]);                        /* PATH_USER_TO_SURFACE */
    draw_end();
}

SHAPI void vgClear(VGint x, VGint y, VGint w, VGint h){
    if(!C) return;
    if(w <= 0 || h <= 0){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    glClearColor(C->clear[0], C->clear[1], C->clear[2], C->clear[3]);
    glEnable(GL_SCISSOR_TEST);
    if(!C->scissoring){ glScissor(x, y, w, h); glClear(GL_COLOR_BUFFER_BIT); }
    else for(int i = 0; i < C->nrects; i++){
        int rx = C->rects[i*4], ry = C->rects[i*4+1], rw = C->rects[i*4+2], rh = C->rects[i*4+3];
        int x0 = rx > x ? rx : x, y0 = ry > y ? ry : y;
        int x1 = (rx + rw < x + w) ? rx + rw : x + w, y1 = (ry + rh < y + h) ? ry + rh : y + h;
        if(x1 > x0 && y1 > y0){ glScissor(x0, y0, x1 - x0, y1 - y0); glClear(GL_COLOR_BUFFER_BIT); }
    }
    glDisable(GL_SCISSOR_TEST);
}

/* ---- the rest of the API, split by area (same translation unit, they share the internals above) ---- */
#include "vg_images.inc"
#include "vg_mask.inc"
#include "vg_filters.inc"
#include "vg_pathops.inc"
#include "vg_glyphs.inc"
#include "vg_ext.inc"
#include "vg_parametric.inc"
#include "vg_gpufilter.inc"
