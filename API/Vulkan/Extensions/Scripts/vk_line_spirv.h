/* Adds a stipple test to a fragment shader: a new function, called first thing by the
 * entry point, discards the fragment from a noperspective input that goes 0..1 along
 * the line. Its screen space gradient is 1/length, so no viewport size is needed.
 * Pure C, no Vulkan types. */
#ifndef WSI_VK_LINE_SPIRV_H
#define WSI_VK_LINE_SPIRV_H
#include "vk_fill_spirv.h"

/* highest location (below 16) with `need` (1 or 2, counting downwards) that neither module
 * decorates, or -1 */
static int wsi_ln_free_location(const uint32_t* a, size_t an, const uint32_t* b, size_t bn, int need) {
    uint32_t used = 0;
    for (int m = 0; m < 2; m++) {
        const uint32_t* code = m ? b : a;
        size_t len = m ? bn : an;
        FS_EACH(i) {
            const uint32_t* in = code + i;
            if ((in[0] & 0xffff) == 71 && (in[0] >> 16) > 3 && in[2] == 30 && in[3] < 16)
                used |= 1u << in[3];
        }
    }
    for (int l = 15; l >= need - 1; l--)
        if (!(used & ((need == 2 ? 3u : 1u) << (l - need + 1)))) return l;
    return -1;
}

/* bresenham counts pixels along the major axis, otherwise along the line.
 * Returns NULL if the module can't be handled. Caller frees. */
static uint32_t* wsi_ln_patch_fs(const uint32_t* code, size_t len, const char* entry, uint32_t loc,
                                 uint32_t factor, uint32_t pattern, int bresenham, size_t* out_len) {
    if (len < 5 || code[0] != 0x07230203) return NULL;
    uint32_t next = code[3], fmain = 0, tvoid = 0, tfloat = 0, tuint = 0, tbool = 0, tfn = 0, glsl = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 54) break;
        if (op == 11 && wc > 2 && !strncmp((const char*)(in + 2), "GLSL.std.450", (wc - 2) * 4)) glsl = in[1];
        if (op == 15 && wc > 3 && in[1] == 4 && !strncmp((const char*)(in + 3), entry, (wc - 3) * 4))
            fmain = in[2];
        if (op == 19) tvoid = in[1];
        if (op == 20) tbool = in[1];
        if (op == 21 && wc == 4 && in[2] == 32 && in[3] == 0) tuint = in[1];
        if (op == 22 && wc > 2 && in[2] == 32) tfloat = in[1];
    }
    if (!fmain || !tvoid) return NULL;
    FS_EACH(i)
        if ((code[i] & 0xffff) == 33 && (code[i] >> 16) == 3 && code[i + 2] == tvoid) tfn = code[i + 1];
    if (!tfn) return NULL;                               /* the entry point needs it anyway */

    const int add_float = !tfloat, add_uint = !tuint, add_bool = !tbool, add_glsl = !glsl;
    if (add_float) tfloat = next++;
    if (add_uint) tuint = next++;
    if (add_bool) tbool = next++;
    if (add_glsl) glsl = next++;
    const uint32_t ptr = next++, var = next++, fn = next++;
    const uint32_t cfac = next++, cpat = next++, c0 = next++, c1 = next++, c15 = next++;
    const uint32_t fzero = next++, ftiny = next++;
    union { float f; uint32_t u; } fac, tiny;
    fac.f = (float)(factor ? factor : 1);
    tiny.f = 1e-20f;

    fs_buf b = {0};
    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int did_deco = 0, did_types = 0, in_main = 0, pending = 0, called = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 14 && add_glsl) {                      /* OpExtInstImport "GLSL.std.450" */
            FS(&b, 11, glsl, 0x4c534c47, 0x6474732e, 0x3035342e, 0);
        }
        if (!did_deco && ((op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == 59)) {
            FS(&b, 71, var, 30, loc);
            FS(&b, 71, var, 13);
            did_deco = 1;
        }
        if (op == 54 && !did_types) {
            if (add_float) FS(&b, 22, tfloat, 32);
            if (add_uint) FS(&b, 21, tuint, 32, 0);
            if (add_bool) FS(&b, 20, tbool);
            FS(&b, 32, ptr, 1, tfloat);
            FS(&b, 59, ptr, var, 1);
            FS(&b, 43, tfloat, cfac, fac.u);
            FS(&b, 43, tfloat, fzero, 0);
            FS(&b, 43, tfloat, ftiny, tiny.u);
            FS(&b, 43, tuint, cpat, pattern & 0xffff);
            FS(&b, 43, tuint, c0, 0);
            FS(&b, 43, tuint, c1, 1);
            FS(&b, 43, tuint, c15, 15);
            did_types = 1;
        }
        if (pending && op != 59 && op != 8 && op != 317) {  /* after the locals */
            FS(&b, 57, tvoid, next, fn);
            next++;
            pending = 0;
            called = 1;
        }
        if (op == 15 && wc > 3 && in[2] == fmain) {      /* add our input to the interface */
            fs_put(&b, ((wc + 1) << 16) | 15);
            for (uint32_t k = 1; k < wc; k++) fs_put(&b, in[k]);
            fs_put(&b, var);
            continue;
        }
        fs_copy(&b, in);
        if (op == 54) in_main = in[2] == fmain;
        if (op == 248 && in_main) { pending = 1; in_main = 0; }
    }

    uint32_t l0 = next++, lkill = next++, lend = next++;
    uint32_t v = next++, dx = next++, dy = next++, x = next++, y = next++, m = next++, m2 = next++;
    uint32_t d = next++, q = next++, q2 = next++, n = next++, bit = next++, sh = next++;
    uint32_t on = next++, off = next++;
    FS(&b, 54, tvoid, fn, 0, tfn);
    FS(&b, 248, l0);
    FS(&b, 61, tfloat, v, var);
    FS(&b, 207, tfloat, dx, v);                          /* DPdx */
    FS(&b, 208, tfloat, dy, v);
    if (bresenham) {
        FS(&b, 12, tfloat, x, glsl, 4, dx);              /* FAbs */
        FS(&b, 12, tfloat, y, glsl, 4, dy);
        FS(&b, 12, tfloat, m, glsl, 40, x, y);           /* FMax */
    } else {
        uint32_t s = next++;
        FS(&b, 133, tfloat, x, dx, dx);
        FS(&b, 133, tfloat, y, dy, dy);
        FS(&b, 129, tfloat, s, x, y);
        FS(&b, 12, tfloat, m, glsl, 31, s);              /* Sqrt */
    }
    FS(&b, 12, tfloat, m2, glsl, 40, m, ftiny);
    FS(&b, 136, tfloat, d, v, m2);                       /* pixels from the start */
    FS(&b, 136, tfloat, q, d, cfac);
    FS(&b, 12, tfloat, q2, glsl, 40, q, fzero);
    FS(&b, 109, tuint, n, q2);                           /* ConvertFToU */
    FS(&b, 199, tuint, bit, n, c15);
    FS(&b, 194, tuint, sh, cpat, bit);
    FS(&b, 199, tuint, on, sh, c1);
    FS(&b, 170, tbool, off, on, c0);
    FS(&b, 247, lend, 0);
    FS(&b, 250, off, lkill, lend);
    FS(&b, 248, lkill);
    fs_put(&b, (1u << 16) | 252);                        /* Kill */
    FS(&b, 248, lend);
    fs_put(&b, (1u << 16) | 253);
    fs_put(&b, (1u << 16) | 56);

    if (b.bad || !did_deco || !did_types || !called) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
}
/* Smooth lines: coverage from the pixel space gradients of t and s (see FS_SMOOTH), with
 * the stipple test on the same distances (pattern 0xffff: none). Coverage multiplies the
 * alpha of the vec4 output at location 0; without one, fragments under half are dropped. */
static uint32_t* wsi_ln_patch_fs_smooth(const uint32_t* code, size_t len, const char* entry,
        uint32_t loc, float width, uint32_t factor, uint32_t pattern, size_t* out_len) {
    if (len < 5 || code[0] != 0x07230203) return NULL;
    const uint32_t bound = code[3];
    uint32_t next = bound, fmain = 0, tvoid = 0, tfloat = 0, tuint = 0, tbool = 0, tfn = 0, glsl = 0;
    uint32_t tvec4 = 0, color = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 54) break;
        if (op == 11 && wc > 2 && !strncmp((const char*)(in + 2), "GLSL.std.450", (wc - 2) * 4)) glsl = in[1];
        if (op == 15 && wc > 3 && in[1] == 4 && !strncmp((const char*)(in + 3), entry, (wc - 3) * 4))
            fmain = in[2];
        if (op == 19) tvoid = in[1];
        if (op == 20) tbool = in[1];
        if (op == 21 && wc == 4 && in[2] == 32 && in[3] == 0) tuint = in[1];
        if (op == 22 && wc > 2 && in[2] == 32) tfloat = in[1];
        if (op == 23 && wc > 3 && in[2] == tfloat && in[3] == 4) tvec4 = in[1];
        if (op == 33 && wc == 3 && in[2] == tvoid) tfn = in[1];
    }
    if (!fmain || !tvoid || !tfn) return NULL;
    FS_EACH(i) {                                         /* find the vec4 output at location 0 */
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) != 59 || in[3] != 3) continue;
        uint32_t id = in[2], ptr = in[1], at0 = 0, second = 0, vec = 0;
        for (size_t j = 5; j < len && (code[j] >> 16) && j + (code[j] >> 16) <= len; j += code[j] >> 16) {
            const uint32_t* x = code + j;
            uint32_t op = x[0] & 0xffff, wc = x[0] >> 16;
            if (op == 71 && wc > 3 && x[1] == id && x[2] == 30 && x[3] == 0) at0 = 1;
            if (op == 71 && wc > 3 && x[1] == id && x[2] == 32 && x[3] == 1) second = 1;
            if (op == 32 && wc > 3 && x[1] == ptr) vec = x[3];
        }
        if (at0 && !second && tvec4 && vec == tvec4) color = id;
    }

    const int add_float = !tfloat, add_uint = !tuint, add_bool = !tbool, add_glsl = !glsl;
    if (add_float) tfloat = next++;
    if (add_uint) tuint = next++;
    if (add_bool) tbool = next++;
    if (add_glsl) glsl = next++;
    const uint32_t pin = next++, ppriv = next++, vt = next++, vs = next++, cov = next++;
    const uint32_t pre = next++, post = next++;
    const uint32_t cpat = next++, c0 = next++, c1 = next++, c15 = next++;
    const uint32_t fzero = next++, fone = next++, fhalf = next++, fedge = next++, ffac = next++;
    union { float f; uint32_t u; } edge, fac;
    edge.f = width * 0.5f + 0.5f;
    fac.f = (float)(factor ? factor : 1);

    fs_buf b = {0};
    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int did_deco = 0, did_types = 0, in_main = 0, pending = 0, called = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 14 && add_glsl) FS(&b, 11, glsl, 0x4c534c47, 0x6474732e, 0x3035342e, 0);
        if (!did_deco && ((op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == 59)) {
            FS(&b, 71, vt, 30, loc);
            FS(&b, 71, vt, 13);
            FS(&b, 71, vs, 30, loc - 1);
            FS(&b, 71, vs, 13);
            did_deco = 1;
        }
        if (op == 54 && !did_types) {
            if (add_float) FS(&b, 22, tfloat, 32);
            if (add_uint) FS(&b, 21, tuint, 32, 0);
            if (add_bool) FS(&b, 20, tbool);
            FS(&b, 32, pin, 1, tfloat);
            FS(&b, 32, ppriv, 6, tfloat);
            FS(&b, 59, pin, vt, 1);
            FS(&b, 59, pin, vs, 1);
            FS(&b, 59, ppriv, cov, 6);
            FS(&b, 43, tfloat, fzero, 0);
            FS(&b, 43, tfloat, fone, 0x3f800000);
            FS(&b, 43, tfloat, fhalf, 0x3f000000);
            FS(&b, 43, tfloat, fedge, edge.u);
            FS(&b, 43, tfloat, ffac, fac.u);
            FS(&b, 43, tuint, cpat, pattern & 0xffff);
            FS(&b, 43, tuint, c0, 0);
            FS(&b, 43, tuint, c1, 1);
            FS(&b, 43, tuint, c15, 15);
            did_types = 1;
        }
        if (pending && op != 59 && op != 8 && op != 317) {
            FS(&b, 57, tvoid, next, pre);
            next++;
            pending = 0;
            called = 1;
        }
        if (op == 15 && wc > 3 && in[2] == fmain) {
            const uint32_t extra = code[1] >= 0x10400 ? 3 : 2;   /* 1.4+ lists every global */
            fs_put(&b, ((wc + extra) << 16) | 15);
            for (uint32_t k = 1; k < wc; k++) fs_put(&b, in[k]);
            fs_put(&b, vt);
            fs_put(&b, vs);
            if (extra == 3) fs_put(&b, cov);
            continue;
        }
        if (op == 54) in_main = in[2] == fmain;
        if (op == 56) in_main = 0;
        if (op == 253 && in_main && color) { FS(&b, 57, tvoid, next, post); next++; }
        fs_copy(&b, in);
        if (op == 248 && in_main && !called) pending = 1;
    }

#define F2(op, r, x, y) FS(&b, op, tfloat, r, x, y)
#define EXT1(r, fn, x) FS(&b, 12, tfloat, r, glsl, fn, x)
#define NEW(name) const uint32_t name = next++
    NEW(l0); NEW(lkill); NEW(lend);
    NEW(t); NEW(s); NEW(tx); NEW(ty); NEW(sx); NEW(sy);
    NEW(p1); NEW(p2); NEW(det); NEW(Dx); NEW(Dy); NEW(msx); NEW(mty); NEW(Nx); NEW(Ny);
    NEW(a); NEW(c); NEW(l2); NEW(L); NEW(e); NEW(f); NEW(nd); NEW(u0); NEW(u1); NEW(u2); NEW(u);
    NEW(g); NEW(h); NEW(g2); NEW(gl); NEW(as); NEW(perp);
    NEW(w0); NEW(cw); NEW(a0); NEW(cu); NEW(r0); NEW(r1); NEW(cl); NEW(cv0); NEW(cv);
    NEW(q); NEW(q2); NEW(n); NEW(bit); NEW(sh); NEW(on); NEW(off); NEW(thin); NEW(dead);
    FS(&b, 54, tvoid, pre, 0, tfn);
    FS(&b, 248, l0);
    FS(&b, 61, tfloat, t, vt);
    FS(&b, 61, tfloat, s, vs);
    FS(&b, 207, tfloat, tx, t);
    FS(&b, 208, tfloat, ty, t);
    FS(&b, 207, tfloat, sx, s);
    FS(&b, 208, tfloat, sy, s);
    F2(133, p1, tx, sy); F2(133, p2, ty, sx); F2(131, det, p1, p2);
    /* invert the gradients: D is the line, N the sideways edge, both in pixels */
    F2(136, Dx, sy, det);
    FS(&b, 127, tfloat, msx, sx); F2(136, Dy, msx, det);
    FS(&b, 127, tfloat, mty, ty); F2(136, Nx, mty, det);
    F2(136, Ny, tx, det);
    F2(133, a, Dx, Dx); F2(133, c, Dy, Dy); F2(129, l2, a, c); EXT1(L, 31, l2);
    F2(133, e, Nx, Dx); F2(133, f, Ny, Dy); F2(129, nd, e, f);
    F2(133, u0, t, L); F2(133, u1, s, nd); F2(136, u2, u1, L); F2(129, u, u0, u2);
    F2(133, g, sx, sx); F2(133, h, sy, sy); F2(129, g2, g, h); EXT1(gl, 31, g2);
    EXT1(as, 4, s); F2(136, perp, as, gl);
    F2(131, w0, fedge, perp); FS(&b, 12, tfloat, cw, glsl, 43, w0, fzero, fone);
    F2(129, a0, u, fhalf); FS(&b, 12, tfloat, cu, glsl, 43, a0, fzero, fone);
    F2(131, r0, L, u); F2(129, r1, r0, fhalf); FS(&b, 12, tfloat, cl, glsl, 43, r1, fzero, fone);
    F2(133, cv0, cw, cu); F2(133, cv, cv0, cl);
    F2(136, q, u, ffac); FS(&b, 12, tfloat, q2, glsl, 40, q, fzero);
    FS(&b, 109, tuint, n, q2);
    FS(&b, 199, tuint, bit, n, c15);
    FS(&b, 194, tuint, sh, cpat, bit);
    FS(&b, 199, tuint, on, sh, c1);
    FS(&b, 170, tbool, off, on, c0);
    FS(&b, 188, tbool, thin, cv, color ? fzero : fhalf); /* FOrdLessThanEqual */
    FS(&b, 166, tbool, dead, off, thin);
    FS(&b, 62, cov, cv);
    FS(&b, 247, lend, 0);
    FS(&b, 250, dead, lkill, lend);
    FS(&b, 248, lkill);
    fs_put(&b, (1u << 16) | 252);
    FS(&b, 248, lend);
    fs_put(&b, (1u << 16) | 253);
    fs_put(&b, (1u << 16) | 56);
    if (color) {
        NEW(l1); NEW(col); NEW(cval); NEW(al); NEW(am); NEW(res);
        FS(&b, 54, tvoid, post, 0, tfn);
        FS(&b, 248, l1);
        FS(&b, 61, tvec4, col, color);
        FS(&b, 61, tfloat, cval, cov);
        FS(&b, 81, tfloat, al, col, 3);
        F2(133, am, al, cval);
        FS(&b, 82, tvec4, res, am, col, 3);
        FS(&b, 62, color, res);
        fs_put(&b, (1u << 16) | 253);
        fs_put(&b, (1u << 16) | 56);
    }
#undef F2
#undef EXT1
#undef NEW
    if (b.bad || !did_deco || !did_types || !called) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
}
#endif
