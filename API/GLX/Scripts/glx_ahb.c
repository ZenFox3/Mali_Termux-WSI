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
#include <link.h>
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
    int es1;                          /* ES 1.x: OES FBOs, no blit */
    int fixed;                        /* legacy GL app: libGL over ES 1.1 */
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
static EGLConfig cfg_es, cfg_es1, cfg_gl;
static int has_gl, has_es1;
static __thread GLXContext current;
static void (*real_bind)(GLenum, GLuint);

/* FBO entry points: core for ES 3 / GL, *OES for ES 1 (same enum values) */
static struct fbo_fn {
    void (*gen_fb)(GLsizei, GLuint *);
    void (*del_fb)(GLsizei, const GLuint *);
    void (*bind_fb)(GLenum, GLuint);
    void (*fb_rb)(GLenum, GLenum, GLenum, GLuint);
    GLenum (*status)(GLenum);
    void (*gen_rb)(GLsizei, GLuint *);
    void (*del_rb)(GLsizei, const GLuint *);
    void (*bind_rb)(GLenum, GLuint);
    void (*storage)(GLenum, GLenum, GLsizei, GLsizei);
} fn3, fn1;
#define FN(c) ((c)->es1 ? &fn1 : &fn3)

static int load_es1(void) {
#define OES(field, name) \
    if (!(fn1.field = (void *)eglGetProcAddress(name))) return 0
    OES(gen_fb, "glGenFramebuffersOES");
    OES(del_fb, "glDeleteFramebuffersOES");
    OES(bind_fb, "glBindFramebufferOES");
    OES(fb_rb, "glFramebufferRenderbufferOES");
    OES(status, "glCheckFramebufferStatusOES");
    OES(gen_rb, "glGenRenderbuffersOES");
    OES(del_rb, "glDeleteRenderbuffersOES");
    OES(bind_rb, "glBindRenderbufferOES");
    OES(storage, "glRenderbufferStorageOES");
#undef OES
    return 1;
}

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
    a[3] = EGL_OPENGL_ES_BIT;                /* ES 1.x, optional */
    has_es1 = eglChooseConfig(d, a, &cfg_es1, 1, &n) && n > 0 && load_es1();
    DBG("[glx] EGL ES1: %s\n", has_es1 ? "yes" : "no");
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
    fn3 = (struct fbo_fn){ glGenFramebuffers, glDeleteFramebuffers,
        real_bind, glFramebufferRenderbuffer, glCheckFramebufferStatus,
        glGenRenderbuffers, glDeleteRenderbuffers, glBindRenderbuffer,
        glRenderbufferStorage };
    dpy_egl = d;
    return real_bind != NULL;
}

/* ---- old apps: detect glBegin/glEnd, use an external libGL on ES 1.1 ---- */
static void *libgl;
static int asked_begin, made_context;

/* does this loaded object import both glBegin and glEnd? */
static int scan_obj(struct dl_phdr_info *o, size_t size, void *arg) {
    (void)size; (void)arg;
    const ElfW(Dyn) *d = NULL;
    for (int i = 0; i < o->dlpi_phnum; i++)
        if (o->dlpi_phdr[i].p_type == PT_DYNAMIC)
            d = (const ElfW(Dyn) *)(o->dlpi_addr + o->dlpi_phdr[i].p_vaddr);
    if (!d) return 0;
    ElfW(Addr) sym = 0, str = 0, tab[3] = {0};   /* JMPREL, REL, RELA */
    size_t len[3] = {0};
    int plt_rela = 0;
    for (; d->d_tag != DT_NULL; d++) {
        ElfW(Addr) v = d->d_un.d_ptr;
        /* bionic keeps offsets here, glibc stores absolute addresses */
        ElfW(Addr) at = v < o->dlpi_addr ? v + o->dlpi_addr : v;
        switch (d->d_tag) {
        case DT_SYMTAB: sym = at; break;
        case DT_STRTAB: str = at; break;
        case DT_JMPREL: tab[0] = at; break;
        case DT_REL:    tab[1] = at; break;
        case DT_RELA:   tab[2] = at; break;
        case DT_PLTRELSZ: len[0] = v; break;
        case DT_RELSZ:    len[1] = v; break;
        case DT_RELASZ:   len[2] = v; break;
        case DT_PLTREL:   plt_rela = v == DT_RELA; break;
        }
    }
    if (!sym || !str) return 0;
    int found = 0;
    for (int t = 0; t < 3; t++) {
        size_t step = t == 2 || (t == 0 && plt_rela)
            ? sizeof(ElfW(Rela)) : sizeof(ElfW(Rel));
        for (size_t off = 0; tab[t] && off < len[t]; off += step) {
            const ElfW(Rel) *r = (const ElfW(Rel) *)(tab[t] + off);
            size_t n = sizeof(void *) == 8 ? ELF64_R_SYM(r->r_info)
                                           : ELF32_R_SYM(r->r_info);
            const ElfW(Sym) *e = (const ElfW(Sym) *)sym + n;
            if (!n || e->st_shndx != SHN_UNDEF) continue;
            const char *name = (const char *)str + e->st_name;
            if (!strcmp(name, "glBegin")) found |= 1;
            if (!strcmp(name, "glEnd")) found |= 2;
        }
    }
    return found == 3;
}

static int load_libgl(void) {
    if (libgl) return 1;
    const char *path = getenv("GLX_LIBGL");
    void *h = dlopen(path ? path : "libGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!h && !path) h = dlopen("libGL.so", RTLD_NOW | RTLD_LOCAL);
    if (h && dlsym(h, "glBegin") && dlsym(h, "glEnd")) {
        libgl = h;
        return 1;
    }
    fprintf(stderr, "[glx] fixed function: no libGL with glBegin/glEnd\n");
    if (h) dlclose(h);
    return 0;
}

/* GLX_FIXED=1 forces, GLX_FIXED=0 disables, otherwise detect */
static int want_fixed(void) {
    const char *f = getenv("GLX_FIXED");
    if (!has_es1 || (f && !strcmp(f, "0"))) return 0;
    /* real desktop GL from EGL wins, unless forced */
    if (has_gl && !(f && !strcmp(f, "1"))) return 0;
    if (!(f && !strcmp(f, "1")) && !asked_begin &&
        !dl_iterate_phdr(scan_obj, NULL)) return 0;
    return load_libgl();
}

static GLXContext new_context(EGLenum api, const EGLint *ca,
                              GLXContext share, int es1) {
    const EGLint pa[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLConfig cfg = api == EGL_OPENGL_API ? cfg_gl : es1 ? cfg_es1 : cfg_es;
    if (!eglBindAPI(api)) return NULL;
    GLXContext c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->api = api;
    c->es1 = es1;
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
    made_context = 1;
    return c;
}

static GLXContext new_fixed(GLXContext share) {
    const EGLint ca[] = { EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE };
    GLXContext c = new_context(EGL_OPENGL_ES_API, ca, share, 1);
    if (c) c->fixed = 1;
    DBG("[glx] fixed function context (ES 1.1 + libGL)\n");
    const char *const names[] = { "glBegin", "glGetString" };
    for (int i = 0; debug && i < 2; i++) {    /* who gets the app's calls? */
        Dl_info in = {0};
        void *sym = dlsym(RTLD_DEFAULT, names[i]);
        DBG("[glx] %s -> %s\n", names[i],
            sym && dladdr(sym, &in) ? in.dli_fname : "not global");
    }
    return c;
}

/* legacy call: compatibility profile if EGL has desktop GL, else ES 3 */
GLXContext glXCreateContext(Display *x, XVisualInfo *vis,
                            GLXContext share, Bool direct) {
    (void)x; (void)vis; (void)direct;
    if (!init_egl()) return NULL;
    if (want_fixed()) return new_fixed(share);
    const EGLint es[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    if (!has_gl) return new_context(EGL_OPENGL_ES_API, es, share, 0);
    const EGLint compat[] = { 0x30FD, 2, EGL_NONE };  /* profile: compat */
    const EGLint none[] = { EGL_NONE };
    GLXContext c = new_context(EGL_OPENGL_API, compat, share, 0);
    return c ? c : new_context(EGL_OPENGL_API, none, share, 0);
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
    if (!es && major == 1 && minor <= 5 && want_fixed())
        return new_fixed(share);
    if (es) {
        if (mask != 4) return NULL;                   /* exactly one bit */
        if (major == 1 && (!has_es1 || minor > 1)) return NULL;
        if (major < 1) return NULL;
        if (major == 2) { major = 3; minor = 0; }     /* ES 2 runs on 3 */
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
    return new_context(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API, ca, share,
                       es && major == 1);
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
    const struct fbo_fn *f = FN(c);
    f->del_fb(1, &c->fbo);
    f->del_fb(1, &c->out_fbo);
    f->del_rb(1, &c->color);
    f->del_rb(1, &c->depth);
    f->del_rb(1, &c->out_rb);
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

    const struct fbo_fn *f = FN(c);
    f->gen_rb(1, &c->out_rb);
    f->bind_rb(GL_RENDERBUFFER, c->out_rb);
    CHK("before import");
    target(GL_RENDERBUFFER, c->img);
    CHK("EGLImage import");

    /* ES 1 has no blit: the app renders straight into the AHB, bottom-up */
    GLuint color_rb = c->out_rb;
    if (!c->es1) {
        f->gen_fb(1, &c->out_fbo);
        f->bind_fb(GL_FRAMEBUFFER, c->out_fbo);
        f->fb_rb(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                 GL_RENDERBUFFER, c->out_rb);
        if (f->status(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return fail("AHB fbo incomplete");
        CHK("AHB fbo");
        GLint bound = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
        if ((GLuint)bound != c->out_fbo) return fail("bind had no effect");
        f->gen_rb(1, &c->color);
        f->bind_rb(GL_RENDERBUFFER, c->color);
        f->storage(GL_RENDERBUFFER, xdepth == 16 ? GL_RGB565 :
                   xdepth == 24 ? GL_RGB8 : GL_RGBA8, w, h);
        color_rb = c->color;
    }
    f->gen_rb(1, &c->depth);
    f->bind_rb(GL_RENDERBUFFER, c->depth);
    f->storage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    f->gen_fb(1, &c->fbo);
    f->bind_fb(GL_FRAMEBUFFER, c->fbo);
    f->fb_rb(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color_rb);
    f->fb_rb(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, c->depth);
    f->fb_rb(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, c->depth);
    f->bind_rb(GL_RENDERBUFFER, 0);
    CHK("draw fbo");
    c->w = w; c->h = h;
    if (f->status(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return fail("draw fbo incomplete");
    return 1;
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
        current_dpy = NULL;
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
            if (current == c) { current = NULL; current_dpy = NULL; }
            rebind(current);
            return False;
        }
        c->draw = draw;
        FN(c)->bind_fb(GL_FRAMEBUFFER, c->fbo);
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

void glBindFramebufferOES(GLenum target, GLuint fb) {
    if (!fn1.bind_fb) return;
    fn1.bind_fb(target, (fb == 0 && current) ? current->fbo : fb);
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
    if (!c || c->draw != draw) {
        static int told;                      /* once, not every frame */
        if (!told++)
            DBG("[glx] SwapBuffers ignored: drawable 0x%lx, current 0x%lx\n",
                (unsigned long)draw, (unsigned long)(c ? c->draw : 0));
        return;
    }
    if (c->es1) { wait_gpu(); return; }   /* already rendered into the AHB */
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

/* debug only: read one pixel from the AHB with the CPU (py 0 = top) */
int glxAhbReadPixel(int px, int py, unsigned char out[4]) {
    GLXContext c = current;
    if (!c || !c->ahb || px < 0 || py < 0 || px >= c->w || py >= c->h)
        return 0;
    void *p = NULL;
    if (AHardwareBuffer_lock(c->ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                             -1, NULL, &p)) return 0;
    int row = c->es1 ? c->h - 1 - py : py;    /* ES 1 AHB is bottom-up */
    const unsigned char *s = (unsigned char *)p +
        (size_t)row * c->stride_bytes + px * (c->xdepth == 16 ? 2 : 4);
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
    /* legacy query: report only WINDOW_BIT, hiding pbuffer support */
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
        } else {
            /* never delete here: the names would hit the current context */
            fprintf(stderr, "[glx] DestroyContext: MakeCurrent failed "
                    "(EGL 0x%x), GL objects may leak\n", eglGetError());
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
    if (!strncmp(n, "glX", 3) || !strcmp(n, "glBindFramebuffer") ||
        !strcmp(n, "glBindFramebufferOES")) {
        static void *self_lib;                /* opened once */
        Dl_info self;
        if (!self_lib && dladdr((void *)glXGetProcAddress, &self))
            self_lib = dlopen(self.dli_fname, RTLD_NOW | RTLD_LOCAL);
        return self_lib ? (glx_func)dlsym(self_lib, n) : NULL;
    }
    /* a lookup before any context also marks an old app */
    if (!made_context && !strcmp(n, "glBegin")) asked_begin = 1;
    if (libgl && ((current && current->fixed) || asked_begin)) {
        void *f = dlsym(libgl, n);
        if (f) return (glx_func)f;
    }
    if (asked_begin && !made_context && init_egl() && want_fixed()) {
        void *f = dlsym(libgl, n);
        if (f) return (glx_func)f;
    }
    return (glx_func)eglGetProcAddress(n);
}
glx_func glXGetProcAddressARB(const unsigned char *name) {
    return glXGetProcAddress(name);
}
