/* GLX on top of AHardwareBuffer (no window EGLSurface).
 * Untested skeleton, API 26+.
 * clang -shared -fPIC glx_ahb.c -o libGLX.so.0 -Wl,-soname,libGLX.so.0 \
 *     -lEGL -lGLESv3 -lX11 -lnativewindow -ldl */
#define _GNU_SOURCE
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* diagnostics: set GLX_DEBUG to anything but 0; errors are always printed */
static int debug;
__attribute__((constructor)) static void read_debug_env(void) {
    const char *v = getenv("GLX_DEBUG");
    debug = v && *v && strcmp(v, "0");
}
#define DBG(...) do { if (debug) fprintf(stderr, __VA_ARGS__); } while (0)

/* glGetError runs even without debug, so both modes behave the same */
#define CHK(step) do { GLenum e_ = glGetError(); \
    if (debug) { GLint f_ = -1; \
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &f_); \
        fprintf(stderr, "[glx] %s: err=0x%x fbo=%d\n", step, e_, f_); \
    } } while (0)

typedef XID GLXDrawable;

typedef struct glx_ctx {
    EGLContext egl;
    EGLSurface dummy;                 /* 1x1 pbuffer */
    GLXDrawable draw;
    EGLenum api;                      /* GL or GLES */
    int w, h;
    int xdepth;                       /* 16, 24 or 32 */
    int cfg_id;
    GLuint fbo, color, depth;         /* the app renders here */
    GLuint out_fbo, out_rb;           /* AHB, blit target at SwapBuffers */
    AHardwareBuffer *ahb;
    EGLImageKHR img;
    int stride_bytes;
} *GLXContext;

static EGLDisplay dpy_egl;
static EGLConfig cfg_es, cfg_gl;
static int has_gl;
static __thread GLXContext current;
static void (*real_bind)(GLenum, GLuint);

static int init_egl(void) {
    if (dpy_egl) return 1;
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(d, NULL, NULL)) return 0;
    EGLint a[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLint n = 0;
    if (!eglChooseConfig(d, a, &cfg_es, 1, &n) || n < 1) return 0;
    if (eglBindAPI(EGL_OPENGL_API)) {        /* desktop GL, optional */
        a[3] = EGL_OPENGL_BIT;               /* RENDERABLE_TYPE value */
        has_gl = eglChooseConfig(d, a, &cfg_gl, 1, &n) && n > 0;
    }
    DBG("[glx] EGL desktop GL: %s\n", has_gl ? "yes" : "no");
    /* take glBindFramebuffer from the same library as the other GL calls */
    Dl_info info;
    if (!dladdr((void *)glGenFramebuffers, &info)) return 0;
    void *gl = dlopen(info.dli_fname, RTLD_NOW | RTLD_LOCAL);
    if (!gl) return 0;
    real_bind = (void (*)(GLenum, GLuint))dlsym(gl, "glBindFramebuffer");
    Dl_info bi = {0};
    if (real_bind) dladdr((void *)real_bind, &bi);
    DBG("[glx] GL: %s, bind: %s\n", info.dli_fname,
            bi.dli_fname ? bi.dli_fname : "not found");
    dpy_egl = d;
    return real_bind != NULL;
}

static GLXContext new_context(EGLenum api, const EGLint *ca,
                              GLXContext share) {
    const EGLint pa[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLConfig cfg = api == EGL_OPENGL_API ? cfg_gl : cfg_es;
    if (!eglBindAPI(api)) return NULL;
    GLXContext c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->api = api;
    c->egl = eglCreateContext(dpy_egl, cfg,
                              share ? share->egl : EGL_NO_CONTEXT, ca);
    c->dummy = eglCreatePbufferSurface(dpy_egl, cfg, pa);
    if (c->egl == EGL_NO_CONTEXT || c->dummy == EGL_NO_SURFACE) {
        fprintf(stderr, "[glx] context failed: EGL 0x%x\n", eglGetError());
        if (c->egl != EGL_NO_CONTEXT) eglDestroyContext(dpy_egl, c->egl);
        if (c->dummy != EGL_NO_SURFACE) eglDestroySurface(dpy_egl, c->dummy);
        free(c);
        return NULL;
    }
    return c;
}

/* legacy call: compatibility profile if EGL has desktop GL, else ES 3 */
GLXContext glXCreateContext(Display *x, XVisualInfo *vis,
                            GLXContext share, Bool direct) {
    (void)x; (void)vis; (void)direct;
    if (!init_egl()) return NULL;
    const EGLint es[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    if (!has_gl) return new_context(EGL_OPENGL_ES_API, es, share);
    const EGLint compat[] = { 0x30FD, 2, EGL_NONE };  /* profile: compat */
    const EGLint none[] = { EGL_NONE };
    GLXContext c = new_context(EGL_OPENGL_API, compat, share);
    return c ? c : new_context(EGL_OPENGL_API, none, share);
}

GLXContext glXCreateContextAttribsARB(Display *x, void *fbconfig,
        GLXContext share, Bool direct, const int *att) {
    (void)x; (void)fbconfig; (void)direct;
    if (!init_egl()) return NULL;
    int major = 1, minor = 0, flags = 0, mask = 1;    /* GLX defaults */
    for (; att && att[0]; att += 2) {
        if (att[0] == 0x2091) major = att[1];         /* MAJOR_VERSION */
        else if (att[0] == 0x2092) minor = att[1];    /* MINOR_VERSION */
        else if (att[0] == 0x2094) flags = att[1];    /* CONTEXT_FLAGS */
        else if (att[0] == 0x9126) mask = att[1];     /* PROFILE_MASK */
    }
    int es = (mask & 4) != 0;                         /* ES profile bit */
    if (es) {
        if (major < 2) return NULL;                   /* we need ES 3 */
        if (mask != 4) return NULL;                   /* exactly one bit */
        if (major < 3) { major = 3; minor = 0; }
    } else if (!has_gl) {
        return NULL;
    }
    EGLint ca[10];
    int i = 0;
    ca[i++] = 0x3098; ca[i++] = major;                /* EGL major */
    ca[i++] = 0x30FB; ca[i++] = minor;                /* EGL minor */
    if (flags) { ca[i++] = 0x30FC; ca[i++] = flags; } /* EGL flags */
    if (!es && (major > 3 || (major == 3 && minor >= 2))) {
        if (mask != 1 && mask != 2) return NULL;      /* exactly one bit */
        ca[i++] = 0x30FD; ca[i++] = mask;             /* core / compat */
    }
    ca[i] = EGL_NONE;
    return new_context(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API, ca, share);
}

static int fail(const char *what) {
    const char *dl = dlerror();
    fprintf(stderr, "[glx] FAIL %s: EGL 0x%x, dl: %s\n",
            what, eglGetError(), dl ? dl : "-");
    return 0;
}

/* EGLImage + AHB only; safe to call twice */
static void release_image(GLXContext c) {
    if (c->img) {
        PFNEGLDESTROYIMAGEKHRPROC destroy =
            (void *)eglGetProcAddress("eglDestroyImageKHR");
        destroy(dpy_egl, c->img);
    }
    if (c->ahb) AHardwareBuffer_release(c->ahb);
    c->img = NULL; c->ahb = NULL;
}

/* c must be current in EGL */
static void free_buffers(GLXContext c) {
    glDeleteFramebuffers(1, &c->fbo);
    glDeleteFramebuffers(1, &c->out_fbo);
    glDeleteRenderbuffers(1, &c->color);
    glDeleteRenderbuffers(1, &c->depth);
    glDeleteRenderbuffers(1, &c->out_rb);
    /* forget the names: GL may reuse them for the app's objects */
    c->fbo = c->out_fbo = c->color = c->depth = c->out_rb = 0;
    release_image(c);
    c->draw = 0;
    c->w = c->h = c->xdepth = c->stride_bytes = 0;
}

/* make p's EGL context current again, or release if p is NULL */
static void rebind(GLXContext p) {
    if (!p)
        eglMakeCurrent(dpy_egl, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
    else if (eglBindAPI(p->api))
        eglMakeCurrent(dpy_egl, p->dummy, p->dummy, p->egl);
}

static int alloc_buffers(GLXContext c, int w, int h, int xdepth) {
    c->xdepth = xdepth;
    AHardwareBuffer_Desc d = {
        .width = w, .height = h, .layers = 1,
        /* RGB565 for depth 16, else HAL BGRA_8888 (X byte order) */
        .format = xdepth == 16 ? AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM : 5,
        /* CPU_READ without CPU_WRITE: hint for linear layout (no AFBC) */
        .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN };
    if (AHardwareBuffer_allocate(&d, &c->ahb)) return fail("AHB allocate");
    AHardwareBuffer_describe(c->ahb, &d);
    c->stride_bytes = d.stride * (xdepth == 16 ? 2 : 4);

    void *nw = dlopen("libnativewindow.so", RTLD_NOW);
    if (!nw) return fail("dlopen libnativewindow");
    /* android::AHardwareBuffer_to_ANativeWindowBuffer(AHardwareBuffer*) */
    void *(*to_anwb)(AHardwareBuffer *) = dlsym(nw,
        "_ZN7android38AHardwareBuffer_to_ANativeWindowBufferEP15AHardwareBuffer");
    PFNEGLCREATEIMAGEKHRPROC create =
        (void *)eglGetProcAddress("eglCreateImageKHR");
    PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC target =
        (void *)eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    if (!to_anwb || !create || !target) return fail("import symbols");
    c->img = create(dpy_egl, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                    (EGLClientBuffer)to_anwb(c->ahb), NULL);
    if (!c->img) return fail("eglCreateImageKHR");

    glGenRenderbuffers(1, &c->out_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, c->out_rb);
    CHK("before import");
    target(GL_RENDERBUFFER, c->img);
    CHK("EGLImage import");
    glGenFramebuffers(1, &c->out_fbo);
    real_bind(GL_FRAMEBUFFER, c->out_fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_RENDERBUFFER, c->out_rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return fail("AHB fbo incomplete");

    CHK("AHB fbo");
    GLint bound = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
    if ((GLuint)bound != c->out_fbo) return fail("bind had no effect");
    glGenRenderbuffers(1, &c->color);
    glBindRenderbuffer(GL_RENDERBUFFER, c->color);
    glRenderbufferStorage(GL_RENDERBUFFER,
        xdepth == 16 ? GL_RGB565 : xdepth == 24 ? GL_RGB8 : GL_RGBA8, w, h);
    glGenRenderbuffers(1, &c->depth);
    glBindRenderbuffer(GL_RENDERBUFFER, c->depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glGenFramebuffers(1, &c->fbo);
    real_bind(GL_FRAMEBUFFER, c->fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_RENDERBUFFER, c->color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                              GL_RENDERBUFFER, c->depth);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    CHK("draw fbo");
    c->w = w; c->h = h;
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static __thread Display *current_dpy;

/* pbuffers are only an ID + size; storage is allocated at MakeCurrent */
static struct pbuf { XID id; int w, h, depth, cfg_id; } pbufs[64];

static struct pbuf *find_pbuffer(XID id) {
    for (int i = 0; id && i < 64; i++)
        if (pbufs[i].id == id) return &pbufs[i];
    return NULL;
}

Bool glXMakeCurrent(Display *x, GLXDrawable draw, GLXContext c) {
    if (!c) {
        if (dpy_egl && current && eglBindAPI(current->api))
            eglMakeCurrent(dpy_egl, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           EGL_NO_CONTEXT);
        current = NULL;
        return True;
    }
    if (!draw) {                /* XGetGeometry(0) would raise BadDrawable */
        fprintf(stderr, "[glx] FAIL MakeCurrent: context without drawable\n");
        return False;
    }
    Window root; int px, py; unsigned w, h, border, depth;
    struct pbuf *pb = find_pbuffer(draw);
    if (pb) {
        w = pb->w; h = pb->h; depth = pb->depth;
    } else if (!XGetGeometry(x, draw, &root, &px, &py, &w, &h,
                             &border, &depth)) {
        return fail("XGetGeometry");
    }
    eglBindAPI(c->api);         /* the bound API is per thread */
    if (!eglMakeCurrent(dpy_egl, c->dummy, c->dummy, c->egl))
        return fail("eglMakeCurrent");
    DBG("[glx] drawable %ux%u depth %u\n", w, h, depth);

    if (c->draw != draw || c->w != (int)w || c->h != (int)h ||
        c->xdepth != (int)depth) {
        int first = c->draw == 0;
        free_buffers(c);
        if (!alloc_buffers(c, w, h, depth)) {
            free_buffers(c);
            /* keep the previous context, unless its buffers are now gone */
            if (current == c) current = NULL;
            rebind(current);
            return False;
        }
        c->draw = draw;
        real_bind(GL_FRAMEBUFFER, c->fbo);
        if (first) { glViewport(0, 0, w, h); glScissor(0, 0, w, h); }
    }
    current = c;
    current_dpy = x;
    return True;
}

/* the app's framebuffer 0 is our FBO */
void glBindFramebuffer(GLenum target, GLuint fb) {
    if (!real_bind) return;
    real_bind(target, (fb == 0 && current) ? current->fbo : fb);
}

/* GLX strings: 1 = GLX_VENDOR, 2 = GLX_VERSION, 3 = GLX_EXTENSIONS */
static const char *glx_string(int name) {
    switch (name) {
    case 1: return "AHB";
    case 2: return "1.4";
    case 3: return "GLX_ARB_get_proc_address GLX_ARB_create_context "
                   "GLX_ARB_create_context_profile "
                   "GLX_EXT_create_context_es_profile "
                   "GLX_EXT_create_context_es2_profile";
    default: return NULL;
    }
}

const char *glXGetClientString(Display *x, int name) {
    (void)x;
    return glx_string(name);
}

const char *glXQueryServerString(Display *x, int screen, int name) {
    (void)x; (void)screen;
    return glx_string(name);
}

const char *glXQueryExtensionsString(Display *x, int screen) {
    (void)x; (void)screen;
    return glx_string(3);
}

/* wait until the GPU is done: native fence + sync_wait, else glFinish */
static void wait_gpu(void) {
    static int (*p_sync_wait)(int, int);
    static int loaded;
    if (!loaded) {
        void *ls = dlopen("libsync.so", RTLD_NOW);
        if (ls) p_sync_wait = (int (*)(int, int))dlsym(ls, "sync_wait");
        loaded = 1;
    }
    PFNEGLCREATESYNCKHRPROC create =
        (void *)eglGetProcAddress("eglCreateSyncKHR");
    PFNEGLDESTROYSYNCKHRPROC destroy =
        (void *)eglGetProcAddress("eglDestroySyncKHR");
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fd =
        (void *)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    int fd = -1;
    if (p_sync_wait && create && destroy && dup_fd) {
        EGLSyncKHR s = create(dpy_egl, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
        if (s != EGL_NO_SYNC_KHR) {
            glFlush();
            fd = dup_fd(dpy_egl, s);
            destroy(dpy_egl, s);
        }
    }
    int ok = fd >= 0 && p_sync_wait(fd, 1000) == 0;
    if (fd >= 0) close(fd);
    if (!ok) glFinish();
    DBG("[glx] wait: %s\n", ok ? "fence" : "glFinish");
}

/* copies the back buffer into the AHB (Y flipped); no X present yet */
void glXSwapBuffers(Display *x, GLXDrawable draw) {
    (void)x;
    GLXContext c = current;
    if (!c || c->draw != draw) return;
    GLint rd = 0, dr = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rd);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dr);
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    real_bind(GL_READ_FRAMEBUFFER, c->fbo);
    real_bind(GL_DRAW_FRAMEBUFFER, c->out_fbo);
    glBlitFramebuffer(0, 0, c->w, c->h, 0, c->h, c->w, 0,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    real_bind(GL_READ_FRAMEBUFFER, rd);
    real_bind(GL_DRAW_FRAMEBUFFER, dr);
    if (sc) glEnable(GL_SCISSOR_TEST);
    wait_gpu();
}

/* debug only: read one pixel from the AHB with the CPU (row 0 = top) */
int glxAhbReadPixel(int px, int py, unsigned char out[4]) {
    GLXContext c = current;
    if (!c || !c->ahb || px < 0 || py < 0 || px >= c->w || py >= c->h)
        return 0;
    void *p = NULL;
    if (AHardwareBuffer_lock(c->ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                             -1, NULL, &p)) return 0;
    const unsigned char *s = (unsigned char *)p +
        (size_t)py * c->stride_bytes + px * (c->xdepth == 16 ? 2 : 4);
    if (c->xdepth == 16) {
        unsigned v = s[0] | s[1] << 8;
        out[0] = (v >> 11) * 255 / 31;
        out[1] = ((v >> 5) & 63) * 255 / 63;
        out[2] = (v & 31) * 255 / 31;
        out[3] = 255;
        AHardwareBuffer_unlock(c->ahb, NULL);
        return 1;
    }
    out[0] = s[2]; out[1] = s[1];   /* BGRA in memory -> RGBA */
    out[2] = s[0]; out[3] = s[3];
    AHardwareBuffer_unlock(c->ahb, NULL);
    return 1;
}

/* FBConfigs: no MSAA, depth 24 + stencil 8, double buffered */
typedef struct glx_cfg { int id, depth, r, g, b, a; } *GLXFBConfig;
static struct glx_cfg configs[] = {
    {1, 24, 8, 8, 8, 0}, {2, 32, 8, 8, 8, 8}, {3, 16, 5, 6, 5, 0} };
#define NCFG 3

static VisualID visual_for(Display *x, int screen, int depth) {
    XVisualInfo v;
    return XMatchVisualInfo(x, screen, depth, TrueColor, &v) ? v.visualid : 0;
}

int glXGetFBConfigAttrib(Display *x, GLXFBConfig f, int attr, int *val) {
    VisualID v = visual_for(x, DefaultScreen(x), f->depth);
    switch (attr) {
    case 2:  *val = f->r + f->g + f->b + f->a; break;  /* BUFFER_SIZE */
    case 3: case 6: case 7: *val = 0; break;  /* level, stereo, aux */
    case 5:  *val = True; break;              /* DOUBLEBUFFER */
    case 8:  *val = f->r; break;
    case 9:  *val = f->g; break;
    case 10: *val = f->b; break;
    case 11: *val = f->a; break;
    case 12: *val = 24; break;                /* DEPTH_SIZE */
    case 13: *val = 8; break;                 /* STENCIL_SIZE */
    case 100000: case 100001: *val = 0; break;    /* no MSAA */
    case 0x20:   *val = 0x8000; break;        /* caveat: none */
    case 0x22:   *val = 0x8002; break;        /* TrueColor */
    case 0x800B: *val = (int)v; break;        /* VISUAL_ID */
    case 0x8010: *val = (v ? 1 : 0) | 4; break; /* window, pbuffer */
    case 0x8011: *val = 1; break;             /* RGBA_BIT */
    case 0x8012: *val = v != 0; break;        /* X_RENDERABLE */
    case 0x8013: *val = f->id; break;
    default: return 2;                        /* GLX_BAD_ATTRIBUTE */
    }
    return 0;
}

GLXFBConfig *glXGetFBConfigs(Display *x, int screen, int *n) {
    (void)x; (void)screen;
    GLXFBConfig *list = malloc(NCFG * sizeof *list);
    *n = list ? NCFG : 0;
    for (int i = 0; i < *n; i++) list[i] = &configs[i];
    return list;
}

GLXFBConfig *glXChooseFBConfig(Display *x, int screen,
                               const int *att, int *n) {
    GLXFBConfig *list = malloc(NCFG * sizeof *list);
    *n = 0;
    if (!list) return NULL;
    for (int i = 0; i < NCFG; i++) {
        int ok = 1, type = 0, need = 1;       /* default: window */
        for (const int *a = att; a && a[0]; a += 2)
            if (a[0] == 0x8010 && a[1] != -1) need = a[1];
        (void)screen;
        glXGetFBConfigAttrib(x, &configs[i], 0x8010, &type);
        ok = (type & need) == need;
        for (const int *a = att; ok && a && a[0]; a += 2) {
            int have = 0, want = a[1];
            if (want == -1) continue;         /* GLX_DONT_CARE */
            /* minimum values: sizes and sample counts */
            if (a[0] == 2 || (a[0] >= 8 && a[0] <= 13) ||
                a[0] == 100000 || a[0] == 100001) {
                glXGetFBConfigAttrib(x, &configs[i], a[0], &have);
                ok = have >= want;
            } else if (a[0] == 0x8013) {
                ok = configs[i].id == want;
            }
        }
        if (ok) list[(*n)++] = &configs[i];
    }
    if (!*n) {
        for (const int *a = att; a && a[0]; a += 2)
            if (a[0] == 11 && a[1] > 0 && !visual_for(x, DefaultScreen(x), 32))
                fprintf(stderr, "[glx] no FBConfig: alpha requested, but the "
                                "X server has no 32-bit TrueColor visual\n");
        free(list);
        return NULL;
    }
    return list;
}

XVisualInfo *glXGetVisualFromFBConfig(Display *x, GLXFBConfig f) {
    XVisualInfo *v = malloc(sizeof *v);
    if (v && !XMatchVisualInfo(x, DefaultScreen(x), f->depth, TrueColor, v)) {
        free(v);
        v = NULL;
    }
    return v;
}

XVisualInfo *glXChooseVisual(Display *x, int screen, int *att) {
    for (int *a = att; a && *a; a++) {
        if (*a == 1 || *a == 4 || *a == 5) continue;  /* boolean attribs */
        if (*a == 6) return NULL;                     /* no stereo */
        if ((*a == 100000 || *a == 100001) && a[1] > 0) return NULL;
        a++;                                          /* skip value */
    }
    XVisualInfo *v = malloc(sizeof *v);
    if (v && !XMatchVisualInfo(x, screen, 24, TrueColor, v)) {
        free(v);
        v = NULL;
    }
    return v;
}

GLXContext glXCreateNewContext(Display *x, GLXFBConfig f, int type,
                               GLXContext share, Bool direct) {
    (void)type;
    GLXContext c = glXCreateContext(x, NULL, share, direct);
    if (c && f) c->cfg_id = f->id;
    return c;
}

/* legacy per-visual query, used by glxinfo for its table */
int glXGetConfig(Display *x, XVisualInfo *vi, int attr, int *val) {
    GLXFBConfig f = NULL;
    for (int i = 0; vi && i < NCFG; i++)
        if (configs[i].depth == vi->depth && vi->class == TrueColor)
            f = &configs[i];
    if (attr == 1) { *val = f != NULL; return 0; }   /* GLX_USE_GL */
    if (!f) return 6;                                /* GLX_BAD_VISUAL */
    if (attr == 4) { *val = True; return 0; }        /* GLX_RGBA */
    if (attr >= 14 && attr <= 17) { *val = 0; return 0; }  /* no accum */
    int err = glXGetFBConfigAttrib(x, f, attr, val);
    if (!err && attr == 0x8010) *val = 1;
    return err;
}

Bool glXQueryExtension(Display *x, int *error_base, int *event_base) {
    (void)x;
    if (error_base) *error_base = 0;
    if (event_base) *event_base = 0;
    return True;
}

Bool glXQueryVersion(Display *x, int *major, int *minor) {
    (void)x;
    if (major) *major = 1;
    if (minor) *minor = 4;
    return True;
}

Bool glXIsDirect(Display *x, GLXContext c) {
    (void)x; (void)c;
    return True;
}

GLXContext glXGetCurrentContext(void) { return current; }
GLXDrawable glXGetCurrentDrawable(void) { return current ? current->draw : 0; }

void glXDestroyContext(Display *x, GLXContext c) {
    if (!c) return;
    if (c == current) {
        free_buffers(c);
        glXMakeCurrent(x, 0, NULL);
    } else if (c->draw) {
        /* renderbuffers outlive the context in a share group: delete them */
        eglBindAPI(c->api);
        if (eglMakeCurrent(dpy_egl, c->dummy, c->dummy, c->egl)) {
            free_buffers(c);
            rebind(current);
        }
    }
    eglDestroyContext(dpy_egl, c->egl);
    release_image(c);           /* only left if MakeCurrent failed above */
    eglDestroySurface(dpy_egl, c->dummy);
    free(c);
}

/* ---- remaining GLX 1.4 entry points ---- */
Display *glXGetCurrentDisplay(void) { return current ? current_dpy : NULL; }
GLXDrawable glXGetCurrentReadDrawable(void) { return glXGetCurrentDrawable(); }

Bool glXMakeContextCurrent(Display *x, GLXDrawable draw, GLXDrawable read,
                           GLXContext c) {
    if (draw != read) {
        fprintf(stderr, "[glx] FAIL MakeContextCurrent: draw != read "
                        "is not supported\n");
        return False;
    }
    return glXMakeCurrent(x, draw, c);
}

XID glXCreateWindow(Display *x, GLXFBConfig f, Window win, const int *att) {
    (void)x; (void)f; (void)att;
    return win;
}
void glXDestroyWindow(Display *x, XID win) { (void)x; (void)win; }

XID glXCreatePbuffer(Display *x, GLXFBConfig f, const int *att) {
    struct pbuf *p = NULL;
    for (int i = 0; i < 64 && !p; i++)
        if (!pbufs[i].id) p = &pbufs[i];
    if (!p || !f) return 0;
    int w = 0, h = 0;
    for (; att && att[0]; att += 2) {
        if (att[0] == 0x8041) w = att[1];     /* GLX_PBUFFER_WIDTH */
        if (att[0] == 0x8040) h = att[1];     /* GLX_PBUFFER_HEIGHT */
    }
    if (w <= 0 || h <= 0) return 0;
    *p = (struct pbuf){ XAllocID(x), w, h, f->depth, f->id };
    return p->id;
}

void glXDestroyPbuffer(Display *x, XID id) {
    (void)x;
    struct pbuf *p = find_pbuffer(id);
    if (p) p->id = 0;
}

void glXQueryDrawable(Display *x, XID id, int attr, unsigned int *val) {
    Window root; int px, py; unsigned w = 0, h = 0, border, depth;
    struct pbuf *p = find_pbuffer(id);
    if (p) { w = p->w; h = p->h; }
    else XGetGeometry(x, id, &root, &px, &py, &w, &h, &border, &depth);
    if (attr == 0x801D) *val = w;             /* GLX_WIDTH */
    else if (attr == 0x801E) *val = h;        /* GLX_HEIGHT */
    else if (attr == 0x8013) *val = p ? p->cfg_id : 0;
    else *val = 0;
}

int glXQueryContext(Display *x, GLXContext c, int attr, int *val) {
    (void)x;
    if (attr == 0x8013) *val = c->cfg_id;     /* FBCONFIG_ID */
    else if (attr == 0x8011) *val = 0x8014;   /* RGBA_TYPE */
    else if (attr == 0x800C) *val = 0;        /* screen */
    else return 2;
    return 0;
}

void glXWaitGL(void) { if (current) glFinish(); }
void glXWaitX(void) { if (current_dpy) XSync(current_dpy, False); }

void glXSelectEvent(Display *x, XID d, unsigned long mask) {
    (void)x; (void)d; (void)mask;
}
void glXGetSelectedEvent(Display *x, XID d, unsigned long *mask) {
    (void)x; (void)d;
    *mask = 0;
}

/* not implemented: needs GLX pixmaps, context copy and X fonts */
XID glXCreateGLXPixmap(Display *x, XVisualInfo *v, Pixmap p) {
    (void)x; (void)v; (void)p;
    return 0;
}
XID glXCreatePixmap(Display *x, GLXFBConfig f, Pixmap p, const int *att) {
    (void)x; (void)f; (void)p; (void)att;
    return 0;
}
void glXDestroyGLXPixmap(Display *x, XID p) { (void)x; (void)p; }
void glXDestroyPixmap(Display *x, XID p) { (void)x; (void)p; }
void glXCopyContext(Display *x, GLXContext a, GLXContext b,
                    unsigned long mask) {
    (void)x; (void)a; (void)b; (void)mask;
}
void glXUseXFont(Font f, int first, int count, int base) {
    (void)f; (void)first; (void)count; (void)base;
}

typedef void (*glx_func)(void);
glx_func glXGetProcAddress(const unsigned char *name) {
    const char *n = (const char *)name;
    /* our own symbols first, so the app gets our glBindFramebuffer */
    Dl_info self;
    if ((!strncmp(n, "glX", 3) || !strcmp(n, "glBindFramebuffer")) &&
        dladdr((void *)glXGetProcAddress, &self)) {
        void *h = dlopen(self.dli_fname, RTLD_NOW | RTLD_LOCAL);
        return h ? (glx_func)dlsym(h, n) : NULL;
    }
    return (glx_func)eglGetProcAddress(n);
}
glx_func glXGetProcAddressARB(const unsigned char *name) {
    return glXGetProcAddress(name);
}
