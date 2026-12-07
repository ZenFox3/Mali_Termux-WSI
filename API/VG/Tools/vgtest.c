/* vgtest: headless OpenVG shim self-test (EGL pbuffer). */
#include <stdio.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <VG/openvg.h>
#include <VG/vgu.h>
#include <VG/vgshim.h>
#define VG_VGEXT_PROTOTYPES 1
#include <VG/vgext.h>

#define W 64
#define H 64

static const char *vgerr(VGErrorCode e){
    switch(e){
    case VG_NO_ERROR: return "none";
    case VG_BAD_HANDLE_ERROR: return "BAD_HANDLE";
    case VG_ILLEGAL_ARGUMENT_ERROR: return "ILLEGAL_ARGUMENT";
    case VG_OUT_OF_MEMORY_ERROR: return "OUT_OF_MEMORY";
    case VG_PATH_CAPABILITY_ERROR: return "PATH_CAPABILITY";
    case VG_UNSUPPORTED_IMAGE_FORMAT_ERROR: return "UNSUPPORTED_IMAGE_FORMAT";
    case VG_UNSUPPORTED_PATH_FORMAT_ERROR: return "UNSUPPORTED_PATH_FORMAT";
    case VG_IMAGE_IN_USE_ERROR: return "IMAGE_IN_USE";
    case VG_NO_CONTEXT_ERROR: return "NO_CONTEXT";
    default: return "unknown";
    }
}

int main(void){
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if(dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)){ fprintf(stderr, "EGL init failed\n"); return 1; }

    const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    if(!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1){ fprintf(stderr, "no EGL config (ES3 pbuffer)\n"); return 1; }
    const EGLint pa[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
    const EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pa);
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if(surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)){
        fprintf(stderr, "EGL context failed (0x%x)\n", eglGetError()); return 1; }

    if(!vgCreateContextSH(W, H)){ fprintf(stderr, "vgCreateContextSH failed\n"); return 1; }

    int fails = 0;
    VGfloat clear[4] = {0, 0, 0, 0}, red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    vgSetfv(VG_CLEAR_COLOR, 4, clear);
    vgSeti(VG_MATRIX_MODE, VG_MATRIX_PATH_USER_TO_SURFACE);
    vgLoadIdentity();
    VGPaint paint = vgCreatePaint();
    VGPath path = vgCreatePath(VG_PATH_FORMAT_STANDARD, VG_PATH_DATATYPE_F, 1.f, 0.f, 0, 0, VG_PATH_CAPABILITY_ALL);

#define PX(x, y, v) glReadPixels((x), (y), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (v))
#define ISC(v, r, g, b, a, t) (abs((v)[0]-(r)) <= (t) && abs((v)[1]-(g)) <= (t) && abs((v)[2]-(b)) <= (t) && abs((v)[3]-(a)) <= (t))
#define REPORT(name, ok) do { printf("test %-14s: %s\n", (name), (ok) ? "PASS" : "FAIL"); if(!(ok)) fails++; } while(0)
    unsigned char a[4], b[4], c[4];

    /* 1. fill: red triangle */
    {
        VGubyte segs[] = { VG_MOVE_TO_ABS, VG_LINE_TO_ABS, VG_LINE_TO_ABS, VG_CLOSE_PATH };
        VGfloat d[] = { 8, 8,  56, 8,  32, 56 };
        vgClear(0, 0, W, H);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vgAppendPathData(path, 4, segs, d);
        vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_COLOR);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);
        vgSetPaint(paint, VG_FILL_PATH);
        vgDrawPath(path, VG_FILL_PATH);
        vgFinish();
        PX(32, 24, a); PX(2, 60, b);
        REPORT("fill", ISC(a, 255, 0, 0, 255, 5) && b[3] == 0);
    }

    /* 2. stroke: width 10, round caps */
    {
        vgClear(0, 0, W, H);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguLine(path, 20, 32, 44, 32);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, green);
        vgSetPaint(paint, VG_STROKE_PATH);
        vgSetf(VG_STROKE_LINE_WIDTH, 10);
        vgSeti(VG_STROKE_CAP_STYLE, VG_CAP_ROUND);
        vgDrawPath(path, VG_STROKE_PATH);
        vgFinish();
        PX(32, 32, a); PX(17, 32, b); PX(32, 42, c);
        REPORT("stroke+cap", ISC(a, 0, 255, 0, 255, 5) && ISC(b, 0, 255, 0, 255, 5) && c[3] == 0);
    }

    /* 3. dash: 8 on / 8 off, butt caps */
    {
        VGfloat pat[2] = { 8, 8 };
        vgClear(0, 0, W, H);
        vgSeti(VG_STROKE_CAP_STYLE, VG_CAP_BUTT);
        vgSetf(VG_STROKE_LINE_WIDTH, 8);
        vgSetfv(VG_STROKE_DASH_PATTERN, 2, pat);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguLine(path, 0, 32, 64, 32);
        vgDrawPath(path, VG_STROKE_PATH);
        vgFinish();
        PX(4, 32, a); PX(12, 32, b); PX(20, 32, c);
        vgSetfv(VG_STROKE_DASH_PATTERN, 0, NULL);
        REPORT("dash", ISC(a, 0, 255, 0, 255, 5) && b[3] == 0 && ISC(c, 0, 255, 0, 255, 5));
    }

    /* 4. linear gradient: red -> blue across the surface */
    {
        VGfloat lin[4] = { 0, 0, W, 0 };
        VGfloat stops[10] = { 0, 1, 0, 0, 1,   1, 0, 0, 1, 1 };
        vgClear(0, 0, W, H);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguRect(path, 0, 0, W, H);
        vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_LINEAR_GRADIENT);
        vgSetParameterfv(paint, VG_PAINT_LINEAR_GRADIENT, 4, lin);
        vgSetParameterfv(paint, VG_PAINT_COLOR_RAMP_STOPS, 10, stops);
        vgSetPaint(paint, VG_FILL_PATH);
        vgDrawPath(path, VG_FILL_PATH);
        vgFinish();
        PX(4, 32, a); PX(59, 32, b);
        REPORT("gradient", a[0] > 200 && a[2] < 50 && b[2] > 200 && b[0] < 50);
    }

    /* 5. radial gradient: white centre fading to black at the edge (pad) */
    {
        VGfloat rad[5] = { 32, 32, 32, 32, 30 };
        VGfloat stops[10] = { 0, 1, 1, 1, 1,   1, 0, 0, 0, 1 };
        vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_RADIAL_GRADIENT);
        vgSetParameterfv(paint, VG_PAINT_RADIAL_GRADIENT, 5, rad);
        vgSetParameterfv(paint, VG_PAINT_COLOR_RAMP_STOPS, 10, stops);
        vgClear(0, 0, W, H);
        vgDrawPath(path, VG_FILL_PATH);
        vgFinish();
        PX(32, 32, a); PX(2, 2, b);
        REPORT("radial", a[0] > 220 && b[0] < 20);
    }

    vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_COLOR);
    vgSetPaint(paint, VG_FILL_PATH);
    vgSeti(VG_IMAGE_QUALITY, VG_IMAGE_QUALITY_NONANTIALIASED);

    /* 6. images: upload, draw scaled through the image matrix, read back */
    {
        uint32_t red32[64], back32[1];
        for(int i = 0; i < 64; i++) red32[i] = 0xFF0000FFu;
        VGImage im = vgCreateImage(VG_sRGBA_8888, 8, 8, VG_IMAGE_QUALITY_NONANTIALIASED);
        vgImageSubData(im, red32, 32, VG_sRGBA_8888, 0, 0, 8, 8);
        vgClear(0, 0, W, H);
        vgSeti(VG_MATRIX_MODE, VG_MATRIX_IMAGE_USER_TO_SURFACE);
        vgLoadIdentity(); vgScale(8, 8);
        vgDrawImage(im);
        vgSeti(VG_MATRIX_MODE, VG_MATRIX_PATH_USER_TO_SURFACE);
        vgFinish();
        PX(32, 32, a); PX(2, 2, b);
        vgReadPixels(back32, 4, VG_sRGBA_8888, 32, 32, 1, 1);
        REPORT("image", ISC(a, 255, 0, 0, 255, 5) && ISC(b, 255, 0, 0, 255, 5) && back32[0] == 0xFF0000FFu);
        vgDestroyImage(im);
    }

    /* 7. pattern paint: 2x2 checker, repeat */
    {
        uint32_t chk[4] = { 0xFF0000FFu, 0x00FF00FFu,  0x00FF00FFu, 0xFF0000FFu };
        VGImage im = vgCreateImage(VG_sRGBA_8888, 2, 2, VG_IMAGE_QUALITY_NONANTIALIASED);
        vgImageSubData(im, chk, 8, VG_sRGBA_8888, 0, 0, 2, 2);
        vgPaintPattern(paint, im);
        vgSetParameteri(paint, VG_PAINT_PATTERN_TILING_MODE, VG_TILE_REPEAT);
        vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_PATTERN);
        vgClear(0, 0, W, H);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguRect(path, 0, 0, W, H);
        vgDrawPath(path, VG_FILL_PATH);
        vgFinish();
        PX(0, 0, a); PX(1, 0, b); PX(3, 0, c);
        REPORT("pattern", ISC(a, 255, 0, 0, 255, 5) && ISC(b, 0, 255, 0, 255, 5) && ISC(c, 0, 255, 0, 255, 5));
        vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_COLOR);
        vgDestroyImage(im);
    }

    /* 8. mask: left half only */
    {
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguRect(path, 0, 0, 32, H);
        vgRenderToMask(path, VG_FILL_PATH, VG_SET_MASK);
        vgSeti(VG_MASKING, VG_TRUE);
        vgClear(0, 0, W, H);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguRect(path, 0, 0, W, H);
        vgDrawPath(path, VG_FILL_PATH);
        vgFinish();
        PX(16, 32, a); PX(48, 32, b);
        vgSeti(VG_MASKING, VG_FALSE);
        vgMask(VG_INVALID_HANDLE, VG_FILL_MASK, 0, 0, W, H);
        REPORT("mask", ISC(a, 255, 0, 0, 255, 5) && b[3] == 0);
    }

    /* 9. alpha: two 50% red fills compose to 75% (premultiplied surface) */
    {
        VGfloat half[4] = { 1, 0, 0, 0.5f };
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, half);
        vgClear(0, 0, W, H);
        vgDrawPath(path, VG_FILL_PATH);
        vgDrawPath(path, VG_FILL_PATH);
        vgFinish();
        PX(32, 32, a);
        REPORT("alpha blend", abs(a[3] - 191) <= 3 && abs(a[0] - 191) <= 3 && a[1] == 0 && a[2] == 0);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);
    }

    /* 10. path queries */
    {
        VGPath q = vgCreatePath(VG_PATH_FORMAT_STANDARD, VG_PATH_DATATYPE_F, 1.f, 0.f, 0, 0, VG_PATH_CAPABILITY_ALL);
        VGfloat x, y, tx, ty;
        vguLine(q, 0, 0, 30, 40);
        vgPointAlongPath(q, 0, 2, 25, &x, &y, &tx, &ty);
        REPORT("path length", fabsf(vgPathLength(q, 0, 2) - 50.f) < 0.01f &&
               fabsf(x - 15.f) < 0.01f && fabsf(y - 20.f) < 0.01f && fabsf(tx - 0.6f) < 0.001f);
        vgDestroyPath(q);
    }

    /* 11. filter: swap red and blue with a colour matrix */
    {
        VGfloat swap[20] = { 0,0,1,0,  0,1,0,0,  1,0,0,0,  0,0,0,1,  0,0,0,0 };
        uint32_t src32[1] = { 0xFF0000FFu }, dst32[1];
        VGImage s = vgCreateImage(VG_sRGBA_8888, 1, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        VGImage d = vgCreateImage(VG_sRGBA_8888, 1, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        vgImageSubData(s, src32, 4, VG_sRGBA_8888, 0, 0, 1, 1);
        vgColorMatrix(d, s, swap);
        vgGetImageSubData(d, dst32, 4, VG_sRGBA_8888, 0, 0, 1, 1);
        REPORT("filter", dst32[0] == 0x0000FFFFu);
        vgDestroyImage(s); vgDestroyImage(d);
    }

    /* 12. glyphs: two 8x8 squares, 10 apart, starting at (4,4) */
    {
        VGFont font = vgCreateFont(2);
        VGPath gp = vgCreatePath(VG_PATH_FORMAT_STANDARD, VG_PATH_DATATYPE_F, 1.f, 0.f, 0, 0, VG_PATH_CAPABILITY_ALL);
        VGfloat org[2] = { 0, 0 }, esc[2] = { 10, 0 }, pen[2] = { 4, 4 };
        VGuint txt[2] = { 1, 1 };
        vguRect(gp, 0, 0, 8, 8);
        vgSetGlyphToPath(font, 1, gp, VG_FALSE, org, esc);
        vgSeti(VG_MATRIX_MODE, VG_MATRIX_GLYPH_USER_TO_SURFACE); vgLoadIdentity();
        vgSeti(VG_MATRIX_MODE, VG_MATRIX_PATH_USER_TO_SURFACE);
        vgSetfv(VG_GLYPH_ORIGIN, 2, pen);
        vgClear(0, 0, W, H);
        vgDrawGlyphs(font, 2, txt, NULL, NULL, VG_FILL_PATH, VG_FALSE);
        vgFinish();
        PX(8, 8, a); PX(13, 8, b); PX(18, 8, c);
        REPORT("glyphs", ISC(a, 255, 0, 0, 255, 5) && b[3] == 0 && ISC(c, 255, 0, 0, 255, 5));
        vgDestroyPath(gp); vgDestroyFont(font);
    }

    /* 13. extensions: advertised in the string */
    {
        const char *ex = (const char*)vgGetString(VG_EXTENSIONS);
        REPORT("ext string", ex && strstr(ex, "VG_KHR_EGL_image") && strstr(ex, "VG_KHR_iterative_average_blur") &&
               strstr(ex, "VG_KHR_advanced_blending") && strstr(ex, "VG_KHR_parametric_filter"));
    }

    /* 13b. VG_KHR_EGL_sync: advertised exactly when the driver has fence syncs; if so, a fence on this context works */
    {
        const char *ex = (const char*)vgGetString(VG_EXTENSIONS);
        EGLDisplay dpy = eglGetCurrentDisplay();
        const char *ee = eglQueryString(dpy, EGL_EXTENSIONS);
        const char *ge = (const char*)glGetString(GL_EXTENSIONS);
        int can = ee && strstr(ee, "EGL_KHR_fence_sync") && ge && strstr(ge, "GL_OES_EGL_sync");
        int adv = ex && strstr(ex, "VG_KHR_EGL_sync") != NULL;
        if(!can) REPORT("egl sync", !adv);
        else {
            typedef void *(*CreateSync)(EGLDisplay, unsigned, const EGLint*);
            typedef int (*WaitSync)(EGLDisplay, void*, EGLint, unsigned long long);
            typedef EGLBoolean (*DestroySync)(EGLDisplay, void*);
            CreateSync cs = (CreateSync)eglGetProcAddress("eglCreateSyncKHR");
            WaitSync ws = (WaitSync)eglGetProcAddress("eglClientWaitSyncKHR");
            DestroySync ds = (DestroySync)eglGetProcAddress("eglDestroySyncKHR");
            int ok = adv && cs && ws && ds;
            if(ok){
                vgClear(0, 0, W, H);
                void *fence = cs(dpy, 0x30F9 /* EGL_SYNC_FENCE_KHR */, NULL);
                /* 0x30F6 = EGL_CONDITION_SATISFIED_KHR; 1 = EGL_SYNC_FLUSH_COMMANDS_BIT_KHR; 1 s timeout */
                ok = fence && ws(dpy, fence, 1, 1000000000ull) == 0x30F6 && ds(dpy, fence);
            }
            REPORT("egl sync", ok);
        }
    }

    /* 14. advanced blending: red, then white with DIFFERENCE -> cyan; MULTIPLY red*green -> black; XOR of two opaque -> clear */
    {
        VGfloat white[4] = { 1, 1, 1, 1 };
        vgSetParameteri(paint, VG_PAINT_TYPE, VG_PAINT_TYPE_COLOR);
        vgSetPaint(paint, VG_FILL_PATH);
        vgClearPath(path, VG_PATH_CAPABILITY_ALL);
        vguRect(path, 0, 0, W, H);

        vgClear(0, 0, W, H);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);   vgDrawPath(path, VG_FILL_PATH);
        vgSeti(VG_BLEND_MODE, VG_BLEND_DIFFERENCE_KHR);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, white); vgDrawPath(path, VG_FILL_PATH);
        vgFinish(); PX(32, 32, a);
        REPORT("blend diff", ISC(a, 0, 255, 255, 255, 5));

        vgSeti(VG_BLEND_MODE, VG_BLEND_SRC_OVER);
        vgClear(0, 0, W, H);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);   vgDrawPath(path, VG_FILL_PATH);
        vgSeti(VG_BLEND_MODE, VG_BLEND_MULTIPLY);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, green); vgDrawPath(path, VG_FILL_PATH);
        vgFinish(); PX(32, 32, b);
        REPORT("blend multiply", ISC(b, 0, 0, 0, 255, 5));

        vgSeti(VG_BLEND_MODE, VG_BLEND_SRC_OVER);
        vgClear(0, 0, W, H);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);   vgDrawPath(path, VG_FILL_PATH);
        vgSeti(VG_BLEND_MODE, VG_BLEND_XOR_KHR);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, green); vgDrawPath(path, VG_FILL_PATH);
        vgFinish(); PX(32, 32, c);
        REPORT("blend xor", c[3] == 0);

        vgSeti(VG_BLEND_MODE, VG_BLEND_SRC_OVER);
        vgSetParameterfv(paint, VG_PAINT_COLOR, 4, red);
    }

    /* 15. iterative average blur: one bright pixel in a 9x1 row, box 3 */
    {
        uint32_t row[9], out[9];
        for(int i = 0; i < 9; i++) row[i] = (i == 4) ? 0xFFFFFFFFu : 0x000000FFu;
        VGImage s = vgCreateImage(VG_sRGBA_8888, 9, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        VGImage d = vgCreateImage(VG_sRGBA_8888, 9, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        vgImageSubData(s, row, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        vgIterativeAverageBlurKHR(d, s, 3.f, 1.f, 1, VG_TILE_PAD);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("avg blur", abs((int)(out[4] >> 24) - 85) <= 2 && abs((int)(out[3] >> 24) - 85) <= 2 && (out[1] >> 24) == 0);
        vgDestroyImage(s); vgDestroyImage(d);
    }

    /* 15b. parametric filter: one opaque white pixel (x=4) in a 9x1 row, blurred with a box of 3 (alpha 85 at x=3..5) */
    {
        const VGbitfield OUTVIS = VG_PF_OUTER_FLAG_KHR | VG_PF_OBJECT_VISIBLE_FLAG_KHR;
        uint32_t row[9], one[9], out[9];
        for(int i = 0; i < 9; i++){ row[i] = (i == 4) ? 0xFFFFFFFFu : 0u; one[i] = (i == 4) ? 0x000000FFu : 0u; }
        VGImage s = vgCreateImage(VG_sRGBA_8888, 9, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        VGImage b = vgCreateImage(VG_sRGBA_8888, 9, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        VGImage d = vgCreateImage(VG_sRGBA_8888, 9, 1, VG_IMAGE_QUALITY_NONANTIALIASED);
        vgImageSubData(s, row, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        vgIterativeAverageBlurKHR(b, s, 3.f, 1.f, 1, VG_TILE_PAD);

        /* glow: red outside the object, object visible */
        VGPaint pr = vgCreatePaint(); vgSetColor(pr, 0xFF0000FFu);
        vgParametricFilterKHR(d, s, b, 1.f, 0, 0, OUTVIS, VG_INVALID_HANDLE, pr);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("pf glow", (out[3] >> 24) == 255 && abs((int)(out[3] & 255) - 85) <= 3 && (out[4] == 0xFFFFFFFFu) &&
               (out[0] & 255) == 0);

        /* knockout: the object itself disappears */
        vgParametricFilterKHR(d, s, b, 1.f, 0, 0, VG_PF_OUTER_FLAG_KHR | VG_PF_KNOCKOUT_FLAG_KHR,
                              VG_INVALID_HANDLE, pr);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("pf knockout", (out[4] & 255) == 0 && abs((int)(out[3] & 255) - 85) <= 3);

        /* inner glow: 1 - blur (0.667) of red over white -> (255,85,85,255) at x=4 */
        vgParametricFilterKHR(d, s, b, 1.f, 0, 0, VG_PF_INNER_FLAG_KHR | VG_PF_OBJECT_VISIBLE_FLAG_KHR,
                              VG_INVALID_HANDLE, pr);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("pf inner", abs((int)(out[4] >> 24) - 255) <= 3 && abs((int)((out[4] >> 16) & 255) - 85) <= 3 &&
               abs((int)((out[4] >> 8) & 255) - 85) <= 3 && (out[4] & 255) == 255);

        /* drop shadow: unblurred alpha at x=4 shifted by +2 -> red at x=6, nothing at x=2 */
        vgImageSubData(b, one, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        vgParametricFilterKHR(d, s, b, 1.f, 2.f, 0, OUTVIS, VG_INVALID_HANDLE, pr);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("pf shadow", out[6] == 0xFF0000FFu && (out[2] & 255) == 0 && out[4] == 0xFFFFFFFFu);

        /* gradient paint: ratio = alpha * strength */
        VGfloat stops[10] = { 0, 1, 0, 0, 0,  1, 1, 0, 0, 1 };   /* red, alpha 0 -> red, alpha 1 (ramp is not premultiplied) */
        VGPaint pg = vgCreatePaint();
        vgSetParameteri(pg, VG_PAINT_TYPE, VG_PAINT_TYPE_LINEAR_GRADIENT);
        vgSetParameterfv(pg, VG_PAINT_COLOR_RAMP_STOPS, 10, stops);
        vgParametricFilterKHR(d, s, b, 0.5f, 2.f, 0, VG_PF_OUTER_FLAG_KHR, VG_INVALID_HANDLE, pg);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("pf gradient", abs((int)(out[6] & 255) - 128) <= 3 && (out[6] >> 24) == 255);

        /* errors */
        VGPaint pl = vgCreatePaint(); vgSetParameteri(pl, VG_PAINT_TYPE, VG_PAINT_TYPE_RADIAL_GRADIENT);
        VGfloat bad[10] = { 0, 0, 0, 0, 1,  1, 1, 0, 0, 1 };                      /* first stop alpha != 0 */
        VGPaint pb = vgCreatePaint();
        vgSetParameteri(pb, VG_PAINT_TYPE, VG_PAINT_TYPE_LINEAR_GRADIENT);
        vgSetParameterfv(pb, VG_PAINT_COLOR_RAMP_STOPS, 10, bad);
        vgGetError();
        vgParametricFilterKHR(d, s, b, 1.f, 0, 0, OUTVIS, VG_INVALID_HANDLE, pl);
        int e1 = vgGetError() == VG_ILLEGAL_ARGUMENT_ERROR;
        vgParametricFilterKHR(d, s, b, 1.f, 0, 0, OUTVIS, pb, VG_INVALID_HANDLE);
        int e2 = vgGetError() == VG_ILLEGAL_ARGUMENT_ERROR;
        vgParametricFilterKHR(s, s, b, 1.f, 0, 0, OUTVIS, VG_INVALID_HANDLE, pr);
        int e3 = vgGetError() == VG_ILLEGAL_ARGUMENT_ERROR;
        vgParametricFilterKHR(VG_INVALID_HANDLE, s, b, 1.f, 0, 0, OUTVIS, VG_INVALID_HANDLE, pr);
        int e4 = vgGetError() == VG_BAD_HANDLE_ERROR;
        REPORT("pf errors", e1 && e2 && e3 && e4);

        /* VGU helpers: blur + filter in one call */
        vgImageSubData(s, row, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        VGUErrorCode ue = vguGlowKHR(d, s, 3.f, 1.f, 1, 1.f, OUTVIS, VG_IMAGE_QUALITY_NONANTIALIASED, 0xFF0000FFu);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("vgu glow", ue == VGU_NO_ERROR && abs((int)(out[3] & 255) - 85) <= 3 && out[4] == 0xFFFFFFFFu);

        ue = vguDropShadowKHR(d, s, 1.f, 1.f, 1, 1.f, 2.f, 0.f, OUTVIS, VG_IMAGE_QUALITY_NONANTIALIASED, 0x000000FFu);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("vgu shadow", ue == VGU_NO_ERROR && out[6] == 0x000000FFu && out[4] == 0xFFFFFFFFu);

        ue = vguGradientGlowKHR(d, s, 3.f, 1.f, 1, 1.f, 0.f, 0.f, OUTVIS, VG_IMAGE_QUALITY_NONANTIALIASED, 2, stops);
        vgGetImageSubData(d, out, 36, VG_sRGBA_8888, 0, 0, 9, 1);
        REPORT("vgu gradglow", ue == VGU_NO_ERROR && abs((int)(out[3] & 255) - 85) <= 3 && (out[3] >> 24) == 255);

        VGfloat bst[15] = { 0, 0, 0, 0, 0,  0.5f, 0, 0, 0, 0,  1, 1, 1, 1, 1 };
        ue = vguGradientBevelKHR(d, s, 3.f, 1.f, 1, 1.f, 1.f, 0.f, OUTVIS, VG_IMAGE_QUALITY_NONANTIALIASED, 3, bst);
        int bev_ok = (ue == VGU_NO_ERROR);
        ue = vguBevelKHR(d, s, 3.f, 1.f, 1, 1.f, 1.f, 0.f, OUTVIS, VG_IMAGE_QUALITY_NONANTIALIASED, 0xFFFFFFFFu, 0x000000FFu);
        REPORT("vgu bevel", bev_ok && ue == VGU_NO_ERROR);

        ue = vguGlowKHR(VG_INVALID_HANDLE, s, 3.f, 1.f, 1, 1.f, OUTVIS, VG_IMAGE_QUALITY_NONANTIALIASED, 0xFF0000FFu);
        REPORT("vgu errors", ue == VGU_BAD_HANDLE_ERROR);
        vgGetError();

        vgDestroyPaint(pr); vgDestroyPaint(pg); vgDestroyPaint(pl); vgDestroyPaint(pb);
        vgDestroyImage(s); vgDestroyImage(b); vgDestroyImage(d);
    }

    /* 16. EGL image: GL texture -> EGLImage -> VGImage; and the texture behind a VGImage */
    {
        typedef void *(*CreateFn)(EGLDisplay, EGLContext, unsigned, void*, const EGLint*);
        typedef unsigned (*DestroyFn)(EGLDisplay, void*);
        CreateFn create = (CreateFn)eglGetProcAddress("eglCreateImageKHR");
        DestroyFn destroy = (DestroyFn)eglGetProcAddress("eglDestroyImageKHR");
        void *img = NULL; GLuint tex = 0;
        uint32_t px4[4] = { 0xFF0000FFu, 0x00FF00FFu, 0x0000FFFFu, 0xFFFFFFFFu };     /* R, G, B, W (RGBA bytes) */
        uint8_t bytes[16];
        for(int i = 0; i < 4; i++){ bytes[i*4] = px4[i] >> 24; bytes[i*4+1] = px4[i] >> 16; bytes[i*4+2] = px4[i] >> 8; bytes[i*4+3] = px4[i]; }
        glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, bytes);
        if(create) img = create(dpy, ctx, 0x30B1 /* EGL_GL_TEXTURE_2D_KHR */, (void*)(uintptr_t)tex, NULL);
        if(!img){
            printf("test %-14s: SKIP (no eglCreateImageKHR / EGL_KHR_gl_texture_2D_image)\n", "egl-image");
        } else {
            VGImage vi = vgCreateEGLImageTargetKHR((VGeglImageKHR)img);
            uint32_t back32[4] = {0, 0, 0, 0};
            if(vi) vgGetImageSubData(vi, back32, 8, VG_sRGBA_8888, 0, 0, 2, 2);
            REPORT("egl-image", vi != VG_INVALID_HANDLE && vgGetParameteri(vi, VG_IMAGE_WIDTH) == 2 &&
                   back32[0] == px4[0] && back32[3] == px4[3]);
            if(vi) vgDestroyImage(vi);
            if(destroy) destroy(dpy, img);
        }
        glDeleteTextures(1, &tex);

        VGImage vi = vgCreateImage(VG_sRGBA_8888, 4, 4, VG_IMAGE_QUALITY_NONANTIALIASED);
        VGImage kid = vgChildImage(vi, 0, 0, 2, 2);
        unsigned t = 0;
        REPORT("img export", vg_shim_image_export(vi, &t) == 0 && t != 0 && vg_shim_image_export(kid, &t) == -2);
        vgDestroyImage(kid); vgDestroyImage(vi);
    }

    vgSeti(VG_IMAGE_QUALITY, VG_IMAGE_QUALITY_FASTER);
    vgDestroyPath(path); vgDestroyPaint(paint);
    VGErrorCode e = vgGetError();
    printf("vgError         : %s\n", vgerr(e));
    printf("self-test       : %s\n", (fails || e != VG_NO_ERROR) ? "FAIL" : "PASS");
    return (fails || e != VG_NO_ERROR) ? 2 : 0;
}
