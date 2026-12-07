/* VGU 1.1 path helpers (line, polygon, rect, round rect, ellipse, arc).
 * They only use the public VG calls, so they work with any path datatype. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <VG/openvg.h>
#include <VG/vgu.h>
#define VG_VGEXT_PROTOTYPES 1
#include <VG/vgext.h>   /* vgParametricFilterKHR, vgIterativeAverageBlurKHR, VG_PF_*_KHR */
#include <VG/vgshim.h>

#define SHAPI __attribute__((visibility("default")))
#define PI_F 3.14159265358979f

/* Encode float coords into the path's datatype (value = scale*raw + bias) and append. */
static VGUErrorCode emit(VGPath path, int nseg, const VGubyte *segs, const float *c, int nc){
    VGint dt; VGfloat sc, bs;
    if(!vgGetPathInfoSH(path, &dt, &sc, &bs)) return VGU_BAD_HANDLE_ERROR;
    if(sc == 0) sc = 1;
    void *buf = malloc((size_t)(nc ? nc : 1) * 4);
    if(!buf) return VGU_OUT_OF_MEMORY_ERROR;
    for(int i = 0; i < nc; i++){
        float v = (c[i] - bs) / sc;
        switch(dt){
        case VG_PATH_DATATYPE_S_8:  { long r = lroundf(v); ((VGbyte*)buf)[i]  = (VGbyte)(r < -128 ? -128 : (r > 127 ? 127 : r)); break; }
        case VG_PATH_DATATYPE_S_16: { long r = lroundf(v); ((VGshort*)buf)[i] = (VGshort)(r < -32768 ? -32768 : (r > 32767 ? 32767 : r)); break; }
        case VG_PATH_DATATYPE_S_32: ((VGint*)buf)[i] = (VGint)lroundf(v); break;
        default:                    ((VGfloat*)buf)[i] = v; break;
        }
    }
    /* S_8/S_16 buffers were sized with 4 bytes per value, which is enough for every datatype */
    vgAppendPathData(path, nseg, segs, buf);
    free(buf);
    return VGU_NO_ERROR;
}

SHAPI VGUErrorCode vguLine(VGPath path, VGfloat x0, VGfloat y0, VGfloat x1, VGfloat y1){
    VGubyte s[2] = { VG_MOVE_TO_ABS, VG_LINE_TO_ABS };
    float c[4] = { x0, y0, x1, y1 };
    return emit(path, 2, s, c, 4);
}

SHAPI VGUErrorCode vguPolygon(VGPath path, const VGfloat *pts, VGint count, VGboolean closed){
    if(!pts || count <= 0 || ((uintptr_t)pts & 3)) return VGU_ILLEGAL_ARGUMENT_ERROR;
    int nseg = count + (closed ? 1 : 0);
    VGubyte *s = malloc((size_t)nseg);
    if(!s) return VGU_OUT_OF_MEMORY_ERROR;
    s[0] = VG_MOVE_TO_ABS;
    for(int i = 1; i < count; i++) s[i] = VG_LINE_TO_ABS;
    if(closed) s[count] = VG_CLOSE_PATH;
    VGUErrorCode e = emit(path, nseg, s, pts, count * 2);
    free(s);
    return e;
}

SHAPI VGUErrorCode vguRect(VGPath path, VGfloat x, VGfloat y, VGfloat w, VGfloat h){
    if(w <= 0 || h <= 0) return VGU_ILLEGAL_ARGUMENT_ERROR;
    VGubyte s[5] = { VG_MOVE_TO_ABS, VG_HLINE_TO_REL, VG_VLINE_TO_REL, VG_HLINE_TO_REL, VG_CLOSE_PATH };
    float c[5] = { x, y, w, h, -w };
    return emit(path, 5, s, c, 5);
}

SHAPI VGUErrorCode vguRoundRect(VGPath path, VGfloat x, VGfloat y, VGfloat w, VGfloat h, VGfloat aw, VGfloat ah){
    if(w <= 0 || h <= 0) return VGU_ILLEGAL_ARGUMENT_ERROR;
    if(aw < 0) aw = 0;
    if(aw > w) aw = w;
    if(ah < 0) ah = 0;
    if(ah > h) ah = h;
    float rx = aw * .5f, ry = ah * .5f;
    VGubyte s[10] = { VG_MOVE_TO_ABS, VG_HLINE_TO_REL, VG_SCCWARC_TO_REL, VG_VLINE_TO_REL, VG_SCCWARC_TO_REL,
                      VG_HLINE_TO_REL, VG_SCCWARC_TO_REL, VG_VLINE_TO_REL, VG_SCCWARC_TO_REL, VG_CLOSE_PATH };
    float c[26] = {
        x + rx, y,
        w - aw,
        rx, ry, 0,  rx,  ry,
        h - ah,
        rx, ry, 0, -rx,  ry,
        -(w - aw),
        rx, ry, 0, -rx, -ry,
        -(h - ah),
        rx, ry, 0,  rx, -ry };
    return emit(path, 10, s, c, 26);
}

SHAPI VGUErrorCode vguEllipse(VGPath path, VGfloat cx, VGfloat cy, VGfloat w, VGfloat h){
    if(w <= 0 || h <= 0) return VGU_ILLEGAL_ARGUMENT_ERROR;
    VGubyte s[4] = { VG_MOVE_TO_ABS, VG_SCCWARC_TO_ABS, VG_SCCWARC_TO_ABS, VG_CLOSE_PATH };
    float c[12] = {
        cx + w*.5f, cy,
        w*.5f, h*.5f, 0, cx - w*.5f, cy,
        w*.5f, h*.5f, 0, cx + w*.5f, cy };
    return emit(path, 4, s, c, 12);
}

SHAPI VGUErrorCode vguArc(VGPath path, VGfloat x, VGfloat y, VGfloat w, VGfloat h,
                          VGfloat start, VGfloat extent, VGUArcType type){
    if(w <= 0 || h <= 0) return VGU_ILLEGAL_ARGUMENT_ERROR;
    if(type != VGU_ARC_OPEN && type != VGU_ARC_CHORD && type != VGU_ARC_PIE) return VGU_ILLEGAL_ARGUMENT_ERROR;
    if(extent > 360.f) extent = 360.f;
    if(extent < -360.f) extent = -360.f;
    float rx = w * .5f, ry = h * .5f;
    float a0 = start * PI_F / 180.f, ext = extent * PI_F / 180.f;
    int k = (int)ceilf(fabsf(extent) / 90.f); if(k < 1) k = 1;      /* chunks of at most 90 degrees */
    VGubyte s[8]; float c[32]; int ns = 0, nc = 0;
    s[ns++] = VG_MOVE_TO_ABS; c[nc++] = x + rx*cosf(a0); c[nc++] = y + ry*sinf(a0);
    for(int i = 1; i <= k; i++){
        float a = a0 + ext * i / k;
        s[ns++] = extent >= 0 ? VG_SCCWARC_TO_ABS : VG_SCWARC_TO_ABS;
        c[nc++] = rx; c[nc++] = ry; c[nc++] = 0;
        c[nc++] = x + rx*cosf(a); c[nc++] = y + ry*sinf(a);
    }
    if(type == VGU_ARC_PIE){ s[ns++] = VG_LINE_TO_ABS; c[nc++] = x; c[nc++] = y; s[ns++] = VG_CLOSE_PATH; }
    else if(type == VGU_ARC_CHORD) s[ns++] = VG_CLOSE_PATH;
    return emit(path, ns, s, c, nc);
}

/* ---- warp matrices (Heckbert), column-major VG layout {sx, shy, w0, shx, sy, w1, tx, ty, w2} ---- */
static VGUErrorCode sq2quad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, float *m){
    float dx1 = x1 - x2, dx2 = x3 - x2, dx3 = x0 - x1 + x2 - x3;
    float dy1 = y1 - y2, dy2 = y3 - y2, dy3 = y0 - y1 + y2 - y3;
    float a, b, d, e, g = 0, h = 0;
    if(fabsf(dx3) < 1e-12f && fabsf(dy3) < 1e-12f){          /* parallelogram: affine */
        a = x1 - x0; b = x2 - x1; d = y1 - y0; e = y2 - y1;
    } else {
        float det = dx1*dy2 - dx2*dy1;
        if(fabsf(det) < 1e-12f) return VGU_BAD_WARP_ERROR;
        g = (dx3*dy2 - dx2*dy3) / det; h = (dx1*dy3 - dx3*dy1) / det;
        a = x1 - x0 + g*x1; b = x3 - x0 + h*x3; d = y1 - y0 + g*y1; e = y3 - y0 + h*y3;
    }
    m[0] = a; m[1] = d; m[2] = g; m[3] = b; m[4] = e; m[5] = h; m[6] = x0; m[7] = y0; m[8] = 1;
    return VGU_NO_ERROR;
}
static VGUErrorCode inv3x3(const float *m, float *o){
    float a=m[0],b=m[1],c=m[2],d=m[3],e=m[4],f=m[5],g=m[6],h=m[7],i=m[8];
    float det = a*(e*i-f*h) - b*(d*i-f*g) + c*(d*h-e*g);
    if(fabsf(det) < 1e-12f) return VGU_BAD_WARP_ERROR;
    float k = 1.f / det;
    o[0]=(e*i-f*h)*k; o[1]=(c*h-b*i)*k; o[2]=(b*f-c*e)*k;
    o[3]=(f*g-d*i)*k; o[4]=(a*i-c*g)*k; o[5]=(c*d-a*f)*k;
    o[6]=(d*h-e*g)*k; o[7]=(b*g-a*h)*k; o[8]=(a*e-b*d)*k;
    return VGU_NO_ERROR;
}
static void mul3(const float *a, const float *b, float *r){
    for(int i = 0; i < 3; i++) for(int j = 0; j < 3; j++){
        r[j*3+i] = 0; for(int k = 0; k < 3; k++) r[j*3+i] += a[k*3+i] * b[j*3+k];
    }
}

SHAPI VGUErrorCode vguComputeWarpSquareToQuad(VGfloat dx0, VGfloat dy0, VGfloat dx1, VGfloat dy1,
        VGfloat dx2, VGfloat dy2, VGfloat dx3, VGfloat dy3, VGfloat *matrix){
    if(!matrix || ((uintptr_t)matrix & 3)) return VGU_ILLEGAL_ARGUMENT_ERROR;
    float m[9]; VGUErrorCode e = sq2quad(dx0, dy0, dx1, dy1, dx2, dy2, dx3, dy3, m);
    if(e == VGU_NO_ERROR) memcpy(matrix, m, sizeof m);
    return e;
}
SHAPI VGUErrorCode vguComputeWarpQuadToSquare(VGfloat sx0, VGfloat sy0, VGfloat sx1, VGfloat sy1,
        VGfloat sx2, VGfloat sy2, VGfloat sx3, VGfloat sy3, VGfloat *matrix){
    if(!matrix || ((uintptr_t)matrix & 3)) return VGU_ILLEGAL_ARGUMENT_ERROR;
    float m[9], r[9]; VGUErrorCode e = sq2quad(sx0, sy0, sx1, sy1, sx2, sy2, sx3, sy3, m);
    if(e == VGU_NO_ERROR) e = inv3x3(m, r);
    if(e == VGU_NO_ERROR) memcpy(matrix, r, sizeof r);
    return e;
}
SHAPI VGUErrorCode vguComputeWarpQuadToQuad(VGfloat dx0, VGfloat dy0, VGfloat dx1, VGfloat dy1,
        VGfloat dx2, VGfloat dy2, VGfloat dx3, VGfloat dy3,
        VGfloat sx0, VGfloat sy0, VGfloat sx1, VGfloat sy1, VGfloat sx2, VGfloat sy2, VGfloat sx3, VGfloat sy3,
        VGfloat *matrix){
    if(!matrix || ((uintptr_t)matrix & 3)) return VGU_ILLEGAL_ARGUMENT_ERROR;
    float s2q[9], q2s[9], r[9]; VGUErrorCode e;
    if((e = sq2quad(dx0, dy0, dx1, dy1, dx2, dy2, dx3, dy3, s2q)) != VGU_NO_ERROR) return e;
    if((e = sq2quad(sx0, sy0, sx1, sy1, sx2, sy2, sx3, sy3, q2s)) != VGU_NO_ERROR) return e;
    if((e = inv3x3(q2s, q2s)) != VGU_NO_ERROR) return e;
    mul3(s2q, q2s, r);                       /* dst quad <- square <- src quad */
    memcpy(matrix, r, sizeof r);
    return VGU_NO_ERROR;
}

/* ================= VG_KHR_parametric_filter: VGU_IMAGE_IN_USE_ERROR = 0xF010 =================
 * Each helper follows the pseudo-code of the extension. Differences: C instead of C++, the blur image is
 * built with all channels enabled (a user VG_FILTER_CHANNEL_MASK would otherwise leave its alpha empty),
 * and the gradient bevel handles a ramp whose stops are all below 0.5 (the pseudo-code reads past the array). */
#define PF_VGU_IN_USE ((VGUErrorCode)0xF010)

static VGUErrorCode pf_map(void){
    switch(vgGetError()){
    case VG_NO_ERROR:            return VGU_NO_ERROR;
    case VG_BAD_HANDLE_ERROR:    return VGU_BAD_HANDLE_ERROR;
    case VG_IMAGE_IN_USE_ERROR:  return PF_VGU_IN_USE;
    case VG_OUT_OF_MEMORY_ERROR: return VGU_OUT_OF_MEMORY_ERROR;
    default:                     return VGU_ILLEGAL_ARGUMENT_ERROR;
    }
}

static VGUErrorCode pf_effect(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative, VGfloat strength,
                              VGfloat dx, VGfloat dy, VGbitfield flags, VGbitfield quality, VGPaint hl, VGPaint sh){
    VGUErrorCode e;
    vgGetError();                                                        /* clear the error state */
    VGint w = vgGetParameteri(src, VG_IMAGE_WIDTH), h = vgGetParameteri(src, VG_IMAGE_HEIGHT);
    if(w <= 0 || h <= 0){ e = pf_map(); return e == VGU_NO_ERROR ? VGU_BAD_HANDLE_ERROR : e; }
    VGImage blur = vgCreateImage(VG_A_8, w, h, quality);
    if(blur == VG_INVALID_HANDLE){ e = pf_map(); return e == VGU_NO_ERROR ? VGU_OUT_OF_MEMORY_ERROR : e; }
    VGint mask = vgGeti(VG_FILTER_CHANNEL_MASK);
    vgSeti(VG_FILTER_CHANNEL_MASK, VG_RED | VG_GREEN | VG_BLUE | VG_ALPHA);
    vgIterativeAverageBlurKHR(blur, src, dimX, dimY, iterative, VG_TILE_PAD);
    vgSeti(VG_FILTER_CHANNEL_MASK, mask);
    vgParametricFilterKHR(dst, src, blur, strength, dx, dy, flags, hl, sh);
    vgDestroyImage(blur);
    return pf_map();
}

static VGPaint pf_color_paint(VGuint rgba){
    VGPaint p = vgCreatePaint();
    if(p != VG_INVALID_HANDLE) vgSetColor(p, rgba);
    return p;
}
static VGPaint pf_ramp_paint(VGuint n, const VGfloat *stops){
    VGPaint p = vgCreatePaint();
    if(p == VG_INVALID_HANDLE) return p;
    vgSetParameterfv(p, VG_PAINT_COLOR_RAMP_STOPS, (VGint)n * 5, stops);
    vgSetParameteri(p, VG_PAINT_COLOR_RAMP_SPREAD_MODE, VG_COLOR_RAMP_SPREAD_PAD);
    vgSetParameteri(p, VG_PAINT_TYPE, VG_PAINT_TYPE_LINEAR_GRADIENT);
    vgSetParameteri(p, VG_PAINT_COLOR_RAMP_PREMULTIPLIED, VG_FALSE);
    return p;
}
static void pf_destroy(VGPaint a, VGPaint b){
    if(a != VG_INVALID_HANDLE) vgDestroyPaint(a);
    if(b != VG_INVALID_HANDLE) vgDestroyPaint(b);
}

SHAPI VGUErrorCode vguDropShadowKHR(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative,
        VGfloat strength, VGfloat distance, VGfloat angle, VGbitfield filterFlags, VGbitfield allowedQuality,
        VGuint shadowColorRGBA){
    float dx = distance * cosf(angle * PI_F / 180.f), dy = distance * sinf(angle * PI_F / 180.f);
    VGPaint sh = pf_color_paint(shadowColorRGBA);
    if(sh == VG_INVALID_HANDLE) return VGU_OUT_OF_MEMORY_ERROR;
    VGUErrorCode e = pf_effect(dst, src, dimX, dimY, iterative, strength, dx, dy, filterFlags, allowedQuality,
                               VG_INVALID_HANDLE, sh);
    pf_destroy(sh, VG_INVALID_HANDLE);
    return e;
}

SHAPI VGUErrorCode vguGlowKHR(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative,
        VGfloat strength, VGbitfield filterFlags, VGbitfield allowedQuality, VGuint glowColorRGBA){
    VGPaint g = pf_color_paint(glowColorRGBA);
    if(g == VG_INVALID_HANDLE) return VGU_OUT_OF_MEMORY_ERROR;
    VGUErrorCode e = pf_effect(dst, src, dimX, dimY, iterative, strength, 0, 0, filterFlags, allowedQuality,
                               VG_INVALID_HANDLE, g);
    pf_destroy(g, VG_INVALID_HANDLE);
    return e;
}

SHAPI VGUErrorCode vguBevelKHR(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative,
        VGfloat strength, VGfloat distance, VGfloat angle, VGbitfield filterFlags, VGbitfield allowedQuality,
        VGuint highlightColorRGBA, VGuint shadowColorRGBA){
    float dx = distance * cosf(angle * PI_F / 180.f), dy = distance * sinf(angle * PI_F / 180.f);
    VGPaint hl = pf_color_paint(highlightColorRGBA), sh = pf_color_paint(shadowColorRGBA);
    if(hl == VG_INVALID_HANDLE || sh == VG_INVALID_HANDLE){ pf_destroy(hl, sh); return VGU_OUT_OF_MEMORY_ERROR; }
    VGUErrorCode e = pf_effect(dst, src, dimX, dimY, iterative, strength, dx, dy, filterFlags, allowedQuality, hl, sh);
    pf_destroy(hl, sh);
    return e;
}

SHAPI VGUErrorCode vguGradientGlowKHR(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative,
        VGfloat strength, VGfloat distance, VGfloat angle, VGbitfield filterFlags, VGbitfield allowedQuality,
        VGuint stopsCount, const VGfloat *glowColorRampStops){
    if(!stopsCount || !glowColorRampStops || ((uintptr_t)glowColorRampStops & 3)) return VGU_ILLEGAL_ARGUMENT_ERROR;
    float dx = distance * cosf(angle * PI_F / 180.f), dy = distance * sinf(angle * PI_F / 180.f);
    VGPaint g = pf_ramp_paint(stopsCount, glowColorRampStops);
    if(g == VG_INVALID_HANDLE) return VGU_OUT_OF_MEMORY_ERROR;
    VGUErrorCode e = pf_effect(dst, src, dimX, dimY, iterative, strength, -dx, -dy, filterFlags, allowedQuality,
                               g, VG_INVALID_HANDLE);
    pf_destroy(g, VG_INVALID_HANDLE);
    return e;
}

/* The ramp is split at 0.5: the lower half (mirrored) drives the shadow, the upper half the highlight. */
SHAPI VGUErrorCode vguGradientBevelKHR(VGImage dst, VGImage src, VGfloat dimX, VGfloat dimY, VGuint iterative,
        VGfloat strength, VGfloat distance, VGfloat angle, VGbitfield filterFlags, VGbitfield allowedQuality,
        VGuint stopsCount, const VGfloat *bevelColorRampStops){
    if(!stopsCount || !bevelColorRampStops || ((uintptr_t)bevelColorRampStops & 3)) return VGU_ILLEGAL_ARGUMENT_ERROR;
    float dx = distance * cosf(angle * PI_F / 180.f), dy = distance * sinf(angle * PI_F / 180.f);
    const VGfloat *st = bevelColorRampStops;
    int n = (int)stopsCount, mid, add = 0;
    for(mid = 0; mid < n; mid++){
        if(st[5*mid] == 0.5f) break;
        if(st[5*mid] > 0.5f){ add = 1; break; }                           /* both ramps start with transparent black */
    }
    if(mid == n) add = 1;                                                 /* every stop is below 0.5 */
    int nsh = mid + 1, nhl = add + n - mid;
    VGfloat *fsh = malloc((size_t)nsh * 5 * sizeof *fsh), *fhl = malloc((size_t)nhl * 5 * sizeof *fhl);
    if(!fsh || !fhl){ free(fsh); free(fhl); return VGU_OUT_OF_MEMORY_ERROR; }
    int j = 0;
    if(add){ for(int k = 0; k < 5; k++) fsh[k] = 0; j++; }
    for(int i = mid - add; i >= 0; i--, j++){
        fsh[5*j] = 2.f * (0.5f - st[5*i]);
        for(int k = 1; k < 5; k++) fsh[5*j + k] = st[5*i + k];
    }
    j = 0;
    if(add){ for(int k = 0; k < 5; k++) fhl[k] = 0; j++; }
    for(int i = mid; i < n; i++, j++){
        fhl[5*j] = 2.f * (st[5*i] - 0.5f);
        for(int k = 1; k < 5; k++) fhl[5*j + k] = st[5*i + k];
    }
    VGPaint sh = pf_ramp_paint((VGuint)nsh, fsh), hl = pf_ramp_paint((VGuint)nhl, fhl);
    free(fsh); free(fhl);
    if(sh == VG_INVALID_HANDLE || hl == VG_INVALID_HANDLE){ pf_destroy(hl, sh); return VGU_OUT_OF_MEMORY_ERROR; }
    VGUErrorCode e = pf_effect(dst, src, dimX, dimY, iterative, strength, dx, dy, filterFlags, allowedQuality, hl, sh);
    pf_destroy(hl, sh);
    return e;
}
