/* vginfo: print OpenVG shim info. */
#include <stdio.h>
#include <string.h>
#include <EGL/egl.h>
#include <VG/openvg.h>
#include <VG/vgshim.h>

static const char *s(const VGubyte *p){ return p ? (const char*)p : "(null)"; }

int main(int argc, char **argv){
    int quiet = argc > 1 && !strcmp(argv[1], "-q");

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if(dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)){
        fprintf(stderr, "EGL init failed\n");
        return 1;
    }

    const EGLint ca[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint n = 0;
    if(!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1){
        fprintf(stderr, "no EGL config (ES3 pbuffer)\n");
        return 1;
    }

    const EGLint pa[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    const EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pa);
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if(surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)){
        fprintf(stderr, "EGL context failed (0x%x)\n", eglGetError());
        return 1;
    }

    if(!vgCreateContextSH(16, 16)){
        fprintf(stderr, "vgCreateContextSH failed\n");
        return 1;
    }

    printf("OpenVG shim       : %s\n", vgShimVersionSH());
    printf("OpenVG vendor     : %s\n", s(vgGetString(VG_VENDOR)));
    printf("OpenVG renderer   : %s\n", s(vgGetString(VG_RENDERER)));
    printf("OpenVG version    : %s\n", s(vgGetString(VG_VERSION)));
    printf("OpenVG extensions : %s\n", s(vgGetString(VG_EXTENSIONS)));
    printf("EGL API version   : %d.%d\n", maj, min);
    printf("EGL client APIs   : %s\n", eglQueryString(dpy, EGL_CLIENT_APIS) ? eglQueryString(dpy, EGL_CLIENT_APIS) : "(null)");
    if(quiet) return 0;

    return 0;
}
