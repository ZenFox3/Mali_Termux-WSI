/*
 * egl_gl_colorspace_formats.h
 * EGL_EXT_gl_colorspace_bt2020_{linear,pq,hlg} on top of ANativeWindow dataspace.
 *
 * In exactly ONE .c file:  #define EGLCS_IMPLEMENTATION
 *                          #include "egl_gl_colorspace_formats.h"
 * Link: -lEGL -ldl         (libnativewindow.so is loaded with dlopen)
 * PQ/HLG: your shader must do the encoding, as the specification requires.
 * Optional: EGLCS_ALLOW_8BIT, EGLCS_NO_REDIRECT
 */
#ifndef EGL_GL_COLORSPACE_FORMATS_H
#define EGL_GL_COLORSPACE_FORMATS_H

#include <stdint.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

#ifndef EGL_GL_COLORSPACE_KHR
#define EGL_GL_COLORSPACE_KHR 0x309D
#endif
#ifndef EGL_GL_COLORSPACE_BT2020_LINEAR_EXT
#define EGL_GL_COLORSPACE_BT2020_LINEAR_EXT 0x333F
#endif
#ifndef EGL_GL_COLORSPACE_BT2020_PQ_EXT
#define EGL_GL_COLORSPACE_BT2020_PQ_EXT 0x3340
#endif
#ifndef EGL_GL_COLORSPACE_BT2020_HLG_EXT
#define EGL_GL_COLORSPACE_BT2020_HLG_EXT 0x3540
#endif

/* AHardwareBuffer / WINDOW_FORMAT */
#define EGLCS_AHB_RGBA8    0x01
#define EGLCS_AHB_RGBA16F  0x16
#define EGLCS_AHB_RGB10A2  0x2B

/* ADataSpace = standard | transfer | range */
#define EGLCS_DS_BT2020_LINEAR     0x08460000 /* full range */
#define EGLCS_DS_BT2020_LINEAR_EXT 0x18460000 /* extended, for FP16 */
#define EGLCS_DS_BT2020_PQ         0x09C60000
#define EGLCS_DS_BT2020_HLG        0x0A060000

int32_t    eglcsDataSpace(EGLint colorspace, int32_t ahbFormat); /* -1 = not BT.2020 */
int        eglcsAhbSupported(uint32_t ahbFormat);
EGLSurface eglcsCreateWindowSurface(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
EGLSurface eglcsCreatePlatformWindowSurface(EGLDisplay, EGLConfig, void *, const EGLAttrib *);
EGLSurface eglcsCreatePbufferSurface(EGLDisplay, EGLConfig, const EGLint *);
EGLBoolean eglcsDestroySurface(EGLDisplay, EGLSurface);
EGLBoolean eglcsQuerySurface(EGLDisplay, EGLSurface, EGLint, EGLint *);
const char *eglcsQueryString(EGLDisplay, EGLint);
EGLint     eglcsGetError(void);

#endif /* EGL_GL_COLORSPACE_FORMATS_H */

#if defined(EGLCS_IMPLEMENTATION) && !defined(EGLCS_IMPLEMENTED)
#define EGLCS_IMPLEMENTED
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define EGLCS_MAX 64

typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
} eglcsAhbDesc;

static struct { EGLDisplay d; EGLSurface s; EGLint cs; } eglcs_tab[EGLCS_MAX];
static pthread_mutex_t eglcs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t eglcs_once = PTHREAD_ONCE_INIT;
static __thread EGLint eglcs_err = EGL_SUCCESS;

static int32_t (*eglcs_setDS)(void *, int32_t);
static int32_t (*eglcs_setGeom)(void *, int32_t, int32_t, int32_t);
static int     (*eglcs_isSupp)(const eglcsAhbDesc *);

static void eglcs_load(void)
{
    void *h = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) return;
    *(void **)&eglcs_setDS = dlsym(h, "ANativeWindow_setBuffersDataSpace");
    *(void **)&eglcs_setGeom = dlsym(h, "ANativeWindow_setBuffersGeometry");
    *(void **)&eglcs_isSupp = dlsym(h, "AHardwareBuffer_isSupported");
}

/* the X11 shim passes XIDs as native windows, not ANativeWindow* */
static int eglcs_x11_shim(void)
{
    return dlsym(RTLD_DEFAULT, "shim_egl_internal") != NULL;
}

int32_t eglcsDataSpace(EGLint cs, int32_t fmt)
{
    switch (cs) {
    case EGL_GL_COLORSPACE_BT2020_LINEAR_EXT:
        return fmt == EGLCS_AHB_RGBA16F ? EGLCS_DS_BT2020_LINEAR_EXT
                                        : EGLCS_DS_BT2020_LINEAR;
    case EGL_GL_COLORSPACE_BT2020_PQ_EXT:  return EGLCS_DS_BT2020_PQ;
    case EGL_GL_COLORSPACE_BT2020_HLG_EXT: return EGLCS_DS_BT2020_HLG;
    default: return -1;
    }
}

int eglcsAhbSupported(uint32_t fmt)
{
    eglcsAhbDesc d;
    pthread_once(&eglcs_once, eglcs_load);
    if (!eglcs_isSupp) return 0;
    memset(&d, 0, sizeof d);
    d.width = d.height = 64;
    d.layers = 1;
    d.format = fmt;
    d.usage = 0x300; /* GPU_SAMPLED | GPU_COLOR_OUTPUT */
    return eglcs_isSupp(&d);
}

/* returns 1 if a slot was stored */
static int eglcs_put(EGLDisplay d, EGLSurface s, EGLint cs)
{
    int i, ok = 0;
    pthread_mutex_lock(&eglcs_lock);
    for (i = 0; i < EGLCS_MAX; i++)
        if (!eglcs_tab[i].s) {
            eglcs_tab[i].d = d; eglcs_tab[i].s = s; eglcs_tab[i].cs = cs;
            ok = 1;
            break;
        }
    pthread_mutex_unlock(&eglcs_lock);
    return ok;
}

/* returns the emulated colorspace or 0; drop != 0 frees the slot */
static EGLint eglcs_find(EGLDisplay d, EGLSurface s, int drop)
{
    int i;
    EGLint cs = 0;
    pthread_mutex_lock(&eglcs_lock);
    for (i = 0; i < EGLCS_MAX; i++)
        if (eglcs_tab[i].s == s && eglcs_tab[i].d == d) {
            cs = eglcs_tab[i].cs;
            if (drop) eglcs_tab[i].s = EGL_NO_SURFACE;
            break;
        }
    pthread_mutex_unlock(&eglcs_lock);
    return cs;
}

static int eglcs_native(EGLDisplay d, EGLint cs)
{
    const char *name =
        cs == EGL_GL_COLORSPACE_BT2020_LINEAR_EXT ? "EGL_EXT_gl_colorspace_bt2020_linear" :
        cs == EGL_GL_COLORSPACE_BT2020_PQ_EXT     ? "EGL_EXT_gl_colorspace_bt2020_pq" :
                                                    "EGL_EXT_gl_colorspace_bt2020_hlg";
    const char *e = eglQueryString(d, EGL_EXTENSIONS);
    size_t n = strlen(name);
    while (e && (e = strstr(e, name))) {
        if (e[n] == ' ' || e[n] == '\0') return 1;
        e += n;
    }
    return 0;
}

/* copies the list without EGL_GL_COLORSPACE; returns its value */
static EGLint eglcs_filter(const EGLint *in, EGLint *out, int cap)
{
    EGLint cs = 0;
    int n = 0;
    for (; in && in[0] != EGL_NONE; in += 2) {
        if (in[0] == EGL_GL_COLORSPACE_KHR) cs = in[1];
        else if (n + 3 <= cap) { out[n++] = in[0]; out[n++] = in[1]; }
    }
    out[n] = EGL_NONE;
    return cs;
}

/* AHB format for the config, or 0 if unsuitable */
static int32_t eglcs_format(EGLDisplay d, EGLConfig c)
{
    EGLint r = 0, a = 0;
    if (!eglGetConfigAttrib(d, c, EGL_RED_SIZE, &r) ||
        !eglGetConfigAttrib(d, c, EGL_ALPHA_SIZE, &a))
        return 0;
    if (r == 16) return EGLCS_AHB_RGBA16F;
    if (r == 10) return EGLCS_AHB_RGB10A2;
#ifdef EGLCS_ALLOW_8BIT
    if (r == 8) return a ? EGLCS_AHB_RGBA8 : 0x02; /* 0x02 = RGBX8 */
#endif
    return 0;
}

EGLSurface eglcsCreateWindowSurface(EGLDisplay d, EGLConfig c,
                                    EGLNativeWindowType win, const EGLint *attr)
{
    EGLint clean[64], cs = eglcs_filter(attr, clean, 64);
    void *w = (void *)(uintptr_t)win;
    EGLSurface s;
    int32_t fmt;

    eglcs_err = EGL_SUCCESS;
    if (eglcsDataSpace(cs, 0) < 0 || eglcs_native(d, cs))
        return eglCreateWindowSurface(d, c, win, attr);

    if (eglcs_x11_shim()) goto bad; /* never dereference an XID */

    pthread_once(&eglcs_once, eglcs_load);
    fmt = eglcs_format(d, c);
    if (!fmt || !w || !eglcs_setDS || !eglcs_setGeom ||
        eglcs_setGeom(w, 0, 0, fmt) != 0)
        goto bad;

    s = eglCreateWindowSurface(d, c, win, clean);
    if (s == EGL_NO_SURFACE) return s;

    /* set after creation: libEGL also sets a dataspace */
    if (eglcs_setDS(w, eglcsDataSpace(cs, fmt)) != 0 || !eglcs_put(d, s, cs)) {
        eglDestroySurface(d, s);
        goto bad;
    }
    return s;
bad:
    eglcs_err = EGL_BAD_MATCH;
    return EGL_NO_SURFACE;
}

EGLSurface eglcsCreatePlatformWindowSurface(EGLDisplay d, EGLConfig c,
                                            void *win, const EGLAttrib *attr)
{
    EGLint a[64];
    int n = 0;
    for (; attr && attr[0] != EGL_NONE && n + 3 <= 64; attr += 2) {
        a[n++] = (EGLint)attr[0];
        a[n++] = (EGLint)attr[1];
    }
    a[n] = EGL_NONE;
    /* on Android, win is the ANativeWindow* itself */
    return eglcsCreateWindowSurface(d, c, (EGLNativeWindowType)(uintptr_t)win, a);
}

EGLSurface eglcsCreatePbufferSurface(EGLDisplay d, EGLConfig c, const EGLint *attr)
{
    EGLint clean[64], cs = eglcs_filter(attr, clean, 64);
    EGLSurface s;

    eglcs_err = EGL_SUCCESS;
    if (eglcsDataSpace(cs, 0) < 0 || eglcs_native(d, cs))
        return eglCreatePbufferSurface(d, c, attr);
    if (!eglcs_format(d, c)) goto bad;
    s = eglCreatePbufferSurface(d, c, clean);
    if (s != EGL_NO_SURFACE && !eglcs_put(d, s, cs)) {
        eglDestroySurface(d, s);
        goto bad;
    }
    return s;
bad:
    eglcs_err = EGL_BAD_MATCH;
    return EGL_NO_SURFACE;
}

EGLBoolean eglcsDestroySurface(EGLDisplay d, EGLSurface s)
{
    EGLBoolean ok;
    eglcs_err = EGL_SUCCESS;
    ok = eglDestroySurface(d, s);
    if (ok) eglcs_find(d, s, 1);
    return ok;
}

EGLBoolean eglcsQuerySurface(EGLDisplay d, EGLSurface s, EGLint a, EGLint *v)
{
    EGLBoolean ok;
    EGLint cs;
    eglcs_err = EGL_SUCCESS;
    ok = eglQuerySurface(d, s, a, v);
    if (ok && a == EGL_GL_COLORSPACE_KHR && (cs = eglcs_find(d, s, 0)))
        *v = cs;
    return ok;
}

const char *eglcsQueryString(EGLDisplay d, EGLint name)
{
    static __thread char buf[16384];
    const char *e = eglQueryString(d, name);
    static const EGLint cs[3] = { EGL_GL_COLORSPACE_BT2020_LINEAR_EXT,
        EGL_GL_COLORSPACE_BT2020_PQ_EXT, EGL_GL_COLORSPACE_BT2020_HLG_EXT };
    static const char *const sfx[3] = { "linear", "pq", "hlg" };
    size_t n;
    int i;

    if (!e || name != EGL_EXTENSIONS || d == EGL_NO_DISPLAY ||
        eglcs_x11_shim()) return e;
    pthread_once(&eglcs_once, eglcs_load);
    if (!eglcs_setDS || !strstr(e, "EGL_KHR_gl_colorspace")) return e;
    n = (size_t)snprintf(buf, sizeof buf, "%s", e);
    for (i = 0; i < 3 && n < sizeof buf; i++)
        if (!eglcs_native(d, cs[i]))
            n += (size_t)snprintf(buf + n, sizeof buf - n,
                                  " EGL_EXT_gl_colorspace_bt2020_%s", sfx[i]);
    return buf;
}

EGLint eglcsGetError(void)
{
    EGLint e = eglcs_err;
    if (e == EGL_SUCCESS) return eglGetError();
    eglcs_err = EGL_SUCCESS;
    eglGetError();
    return e;
}
#endif /* EGLCS_IMPLEMENTATION */

#if !defined(EGLCS_NO_REDIRECT) && !defined(EGLCS_REDIRECTED)
#define EGLCS_REDIRECTED
#define eglCreateWindowSurface         eglcsCreateWindowSurface
#define eglCreatePlatformWindowSurface eglcsCreatePlatformWindowSurface
#define eglCreatePbufferSurface        eglcsCreatePbufferSurface
#define eglDestroySurface              eglcsDestroySurface
#define eglQuerySurface                eglcsQuerySurface
#define eglQueryString                 eglcsQueryString
#define eglGetError                    eglcsGetError
#endif
