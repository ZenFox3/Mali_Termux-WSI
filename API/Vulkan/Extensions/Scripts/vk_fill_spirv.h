/* Builds a geometry shader that draws a triangle's edges (or corners) and passes
 * every vertex shader output through unchanged. Pure C, no Vulkan types. */
#ifndef WSI_VK_FILL_SPIRV_H
#define WSI_VK_FILL_SPIRV_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define FS_MAXV 40
typedef struct { uint32_t* w; size_t n, cap; int bad; } fs_buf;

static void fs_put(fs_buf* b, uint32_t v) {
    if (b->n == b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        uint32_t* t = realloc(b->w, c * 4);
        if (!t) { b->bad = 1; return; }
        b->w = t; b->cap = c;
    }
    b->w[b->n++] = v;
}
static void fs_op(fs_buf* b, uint32_t op, int n, const uint32_t* a) {
    fs_put(b, ((uint32_t)(n + 1) << 16) | op);
    for (int i = 0; i < n; i++) fs_put(b, a[i]);
}
#define FS(b, op, ...) do { const uint32_t a_[] = { __VA_ARGS__ }; \
    fs_op(b, op, (int)(sizeof a_ / 4), a_); } while (0)
static void fs_copy(fs_buf* b, const uint32_t* in) {
    for (uint32_t i = 0; i < in[0] >> 16; i++) fs_put(b, in[i]);
}

typedef struct {
    uint32_t id, ptr, type;      /* original output variable, its pointer type and pointee */
    int member;                  /* -1 = whole variable, else index of Position in the block */
    uint32_t mtype;
    uint32_t in, in_ptr, out_ptr;
    uint32_t sin, sout;          /* block only: our own input and output Block types */
} fs_var;

#define FS_EACH(i) for (size_t i = 5; i < len && (code[i] >> 16) && i + (code[i] >> 16) <= len; i += code[i] >> 16)

/* FS_STIPPLE takes a line, passes it through and adds a noperspective float (0 at the
 * first vertex, 1 at the second) at Location cull_base. */
/* FS_SMOOTH widens a line into a triangle strip by +-fs_smooth_k (NDC) and adds t at
 * Location cull_base and a -1..1 "across" coordinate at cull_base - 1. */
enum { FS_LINES, FS_POINTS, FS_CULL, FS_STIPPLE, FS_SMOOTH };
static float fs_smooth_k;

/* NULL if the vertex shader can't be handled. Caller frees.
 * FS_CULL draws the triangle unless, for some i, all three vertices have a negative
 * value in component i of the two vec4 outputs at Location cull_base, cull_base+1. */
static uint32_t* wsi_fill_build_gs(const uint32_t* code, size_t len, const char* entry,
                                   int mode, uint32_t cull_base, size_t* out_len) {
    const int points = mode == FS_POINTS, cull = mode == FS_CULL, smooth = mode == FS_SMOOTH;
    const int stip = mode == FS_STIPPLE || smooth;       /* line input, adds t */
    int cv[2] = { -1, -1 };                              /* index in v[] of the cull varyings */
    if (len < 5 || code[0] != 0x07230203) return NULL;
    uint32_t bound = code[3];
    if (!bound || bound > (1u << 22)) return NULL;
    const uint32_t** def = calloc(bound, sizeof *def);   /* types, constants, variables */
    if (!def) return NULL;
    const uint32_t* ep = NULL;
    uint32_t tvoid = 0, tfn = 0, tint = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16, id = 0;
        if (op == 54) break;                             /* first function */
        if (op == 15 && wc > 3 && in[1] == 0 &&
            !strncmp((const char*)(in + 3), entry, (wc - 3) * 4)) ep = in;
        if (op >= 19 && op <= 38 && wc > 1) id = in[1];
        else if (((op >= 41 && op <= 52) || op == 59) && wc > 2) id = in[2];
        if (id && id < bound) def[id] = in;
        if (op == 19) tvoid = in[1];
        if (op == 21 && wc == 4 && in[2] == 32 && in[3] == 1) tint = in[1];
    }
    fs_var v[FS_MAXV];
    int nv = 0, have_pos = 0, pi = -1;
    if (ep) {
        uint32_t wc = ep[0] >> 16, k = 3;
        while (k < wc) {                                 /* skip the name */
            uint32_t w = ep[k++];
            if (!(w & 0xff) || !(w & 0xff00) || !(w & 0xff0000) || !(w >> 24)) break;
        }
        for (; k < wc; k++) {
            uint32_t id = ep[k];
            const uint32_t* var = id < bound ? def[id] : NULL;
            if (!var || (var[0] & 0xffff) != 59 || var[3] != 3 /* Output */) continue;
            const uint32_t* pt = var[1] < bound ? def[var[1]] : NULL;
            if (!pt || (pt[0] & 0xffff) != 32) goto fail;
            fs_var x = { .id = id, .ptr = var[1], .type = pt[3], .member = -1 };
            int builtin = -1, block = 0;
            FS_EACH(i) {
                const uint32_t* in = code + i;
                uint32_t op = in[0] & 0xffff, n = in[0] >> 16;
                if (op == 71 && n > 3 && in[1] == id && in[2] == 11) builtin = (int)in[3];
                if (op == 72 && n > 4 && in[1] == x.type && in[3] == 11) {
                    block = 1;
                    if (in[4] == 0) x.member = (int)in[2];
                }
            }
            if (builtin > 0) continue;                   /* PointSize, ClipDistance, ... */
            if (builtin == 0) { have_pos = 1; pi = nv; }
            if (block) {
                if (x.member < 0) {                      /* user block: would be lost */
                    if (cull || stip) goto fail;
                    continue;
                }
                const uint32_t* st = def[x.type];
                if (!st || (st[0] & 0xffff) != 30) goto fail;
                x.mtype = st[2 + x.member];
                have_pos = 1;
                pi = nv;
            }
            if (nv == FS_MAXV) goto fail;
            if (cull) FS_EACH(i) {
                const uint32_t* in = code + i;
                if ((in[0] & 0xffff) == 71 && (in[0] >> 16) > 3 && in[1] == id && in[2] == 30 &&
                    in[3] - cull_base < 2) cv[in[3] - cull_base] = nv;
            }
            v[nv++] = x;
        }
    }
    if (!have_pos || (cull && (cv[0] < 0 || cv[1] < 0))) goto fail;
    for (uint32_t i = 1; i < bound; i++) {
        const uint32_t* t = def[i];
        if (t && (t[0] & 0xffff) == 33 && (t[0] >> 16) == 3 && t[2] == tvoid) tfn = i;
    }

    fs_buf b = {0};
    uint32_t next = bound + (smooth ? 1 : 0);             /* bound itself: the ext import */
    fs_put(&b, code[0]); fs_put(&b, code[1]); fs_put(&b, 0); fs_put(&b, 0); fs_put(&b, 0);
    FS_EACH(i) if ((code[i] & 0xffff) == 17) fs_copy(&b, code + i);
    FS(&b, 17, 2);                                       /* Capability Geometry */
    FS_EACH(i) if ((code[i] & 0xffff) == 10) fs_copy(&b, code + i);
    uint32_t glsl = 0;
    if (smooth) {                                        /* OpExtInstImport "GLSL.std.450" */
        glsl = bound;
        FS(&b, 11, glsl, 0x4c534c47, 0x6474732e, 0x3035342e, 0);
    }
    FS_EACH(i) if ((code[i] & 0xffff) == 14) fs_copy(&b, code + i);

    int add_void = !tvoid, add_fn = !tfn, add_int = !tint;
    if (add_void) tvoid = next++;
    if (add_fn) tfn = next++;
    if (add_int) tint = next++;
    uint32_t fmain = next++, label = next++, cst[4];
    for (int i = 0; i < 4; i++) cst[i] = next++;
    for (int i = 0; i < nv; i++) {
        v[i].in = next++;
        /* Mali draws nothing when input and output share one gl_PerVertex type */
        if (v[i].member >= 0) { v[i].sin = next++; v[i].sout = next++; }
    }

    uint32_t tvar = 0, t01[2] = {0, 0};
    if (stip) { tvar = next++; t01[0] = next++; t01[1] = next++; }
    const uint32_t svar = smooth ? next++ : 0;
    size_t at = b.n;                                     /* EntryPoint Geometry "main" */
    fs_put(&b, 0); fs_put(&b, 3); fs_put(&b, fmain); fs_put(&b, 0x6e69616d); fs_put(&b, 0);
    for (int i = 0; i < nv; i++) { fs_put(&b, v[i].in); fs_put(&b, v[i].id); }
    if (stip) fs_put(&b, tvar);
    if (smooth) fs_put(&b, svar);
    if (!b.bad) b.w[at] = ((uint32_t)(b.n - at) << 16) | 15;
    FS(&b, 16, fmain, stip ? 20u : 22u);                 /* InputLines / Triangles */
    FS(&b, 16, fmain, 0, 1);                             /* Invocations 1 */
    FS(&b, 16, fmain, cull || smooth ? 29u : points ? 27u : 28u);  /* TriangleStrip / Points / LineStrip */
    FS(&b, 16, fmain, 26, smooth ? 4u : stip ? 2u : points || cull ? 3u : 4u);  /* OutputVertices */

    FS_EACH(i) {                                         /* annotations */
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, n = in[0] >> 16;
        int replaced = 0;                                /* the VS block, not used here */
        for (int k = 0; k < nv; k++)
            if (v[k].member >= 0 && n > 1 && in[1] == v[k].type) replaced = 1;
        if (replaced) continue;
        if (op == 72) { fs_copy(&b, in); continue; }
        if (op != 71 || n < 3 || in[1] >= bound || !def[in[1]]) continue;
        uint32_t dop = def[in[1]][0] & 0xffff;
        if (dop != 59) { fs_copy(&b, in); continue; }
        for (int k = 0; k < nv; k++) {
            if (v[k].id != in[1] || in[2] == 35 || in[2] == 36 || in[2] == 37) continue;  /* xfb */
            fs_copy(&b, in);
            size_t s = b.n;
            fs_copy(&b, in);
            if (!b.bad) b.w[s + 1] = v[k].in;
        }
    }

    if (stip) {
        FS(&b, 71, tvar, 30, cull_base);                 /* Location */
        FS(&b, 71, tvar, 13);                            /* NoPerspective */
    }
    if (smooth) {
        FS(&b, 71, svar, 30, cull_base - 1);
        FS(&b, 71, svar, 13);
    }
    for (int i = 0; i < nv; i++) {
        if (v[i].member < 0) continue;
        FS(&b, 71, v[i].sin, 2);                         /* Block */
        FS(&b, 72, v[i].sin, 0, 11, 0);                  /* BuiltIn Position */
        FS(&b, 71, v[i].sout, 2);
        FS(&b, 72, v[i].sout, 0, 11, 0);
    }

    FS_EACH(i) {                                         /* types and constants */
        uint32_t op = code[i] & 0xffff;
        if (op == 54) break;
        if ((op >= 19 && op <= 39) || (op >= 41 && op <= 52)) fs_copy(&b, code + i);
    }
    if (add_void) FS(&b, 19, tvoid);
    if (add_fn) FS(&b, 33, tfn, tvoid);
    if (add_int) FS(&b, 21, tint, 32, 1);
    for (uint32_t i = 0; i < 4; i++) FS(&b, 43, tint, cst[i], i);
    uint32_t tbool = 0, tfloat = 0, fzero = 0, tpf = 0, fneg = 0, ftiny = 0, fk = 0;
    if (cull) {
        uint32_t vec = v[cv[0]].type;
        if (vec < bound && def[vec] && (def[vec][0] & 0xffff) == 23) tfloat = def[vec][2];
        for (uint32_t i = 1; i < bound; i++)
            if (def[i] && (def[i][0] & 0xffff) == 20) tbool = i;
        if (!tfloat) { free(def); free(b.w); return NULL; }
        if (!tbool) { tbool = next++; FS(&b, 20, tbool); }
        fzero = next++;
        FS(&b, 43, tfloat, fzero, 0);
    }
    if (stip) {
        for (uint32_t i = 1; i < bound; i++)
            if (def[i] && (def[i][0] & 0xffff) == 22 && def[i][2] == 32) tfloat = i;
        if (!tfloat) { tfloat = next++; FS(&b, 22, tfloat, 32); }
        uint32_t pf = next++;
        FS(&b, 43, tfloat, t01[0], 0);
        FS(&b, 43, tfloat, t01[1], 0x3f800000);
        FS(&b, 32, pf, 3, tfloat);
        FS(&b, 59, pf, tvar, 3);
        tpf = pf;
    }
    if (smooth) {
        union { float f; uint32_t u; } k, tiny;
        k.f = fs_smooth_k;
        tiny.f = 1e-20f;
        fneg = next++; ftiny = next++; fk = next++; fzero = next++;
        FS(&b, 43, tfloat, fneg, 0xbf800000);
        FS(&b, 43, tfloat, ftiny, tiny.u);
        FS(&b, 43, tfloat, fk, k.u);
        FS(&b, 43, tfloat, fzero, 0);
        FS(&b, 59, tpf, svar, 3);
    }
    for (int i = 0; i < nv; i++) {
        uint32_t arr = next++, parr = next++;
        v[i].in_ptr = next++;
        v[i].out_ptr = next++;
        uint32_t t = v[i].member < 0 ? v[i].type : v[i].mtype;
        uint32_t in_type = v[i].type, out_var_ptr = v[i].ptr;
        if (v[i].member >= 0) {
            FS(&b, 30, v[i].sin, t);                     /* OpTypeStruct */
            FS(&b, 30, v[i].sout, t);
            in_type = v[i].sin;
            out_var_ptr = next++;
            FS(&b, 32, out_var_ptr, 3, v[i].sout);
        }
        FS(&b, 28, arr, in_type, cst[stip ? 2 : 3]);
        FS(&b, 32, parr, 1, arr);
        FS(&b, 32, v[i].in_ptr, 1, t);
        FS(&b, 32, v[i].out_ptr, 3, t);
        FS(&b, 59, parr, v[i].in, 1);
        FS(&b, 59, out_var_ptr, v[i].id, 3);
    }

    FS(&b, 54, tvoid, fmain, 0, tfn);
    FS(&b, 248, label);
    if (cull) {
        uint32_t lt[3][8], any = 0;
        for (uint32_t k = 0; k < 3; k++)
            for (int j = 0; j < 2; j++) {
                uint32_t src = next++, val = next++;
                FS(&b, 65, v[cv[j]].in_ptr, src, v[cv[j]].in, cst[k]);
                FS(&b, 61, v[cv[j]].type, val, src);
                for (uint32_t c = 0; c < 4; c++) {
                    uint32_t x = next++;
                    lt[k][j * 4 + c] = next++;
                    FS(&b, 81, tfloat, x, val, c);
                    FS(&b, 184, tbool, lt[k][j * 4 + c], x, fzero);      /* FOrdLessThan */
                }
            }
        for (int c = 0; c < 8; c++) {                    /* all three vertices outside */
            uint32_t two = next++, all = next++;
            FS(&b, 167, tbool, two, lt[0][c], lt[1][c]);                 /* LogicalAnd */
            FS(&b, 167, tbool, all, two, lt[2][c]);
            if (any) { uint32_t o = next++; FS(&b, 166, tbool, o, any, all); any = o; }
            else any = all;
        }
        uint32_t drop = next++, keep = next++;
        FS(&b, 247, keep, 0);                            /* SelectionMerge */
        FS(&b, 250, any, drop, keep);                    /* BranchConditional */
        FS(&b, 248, drop);
        fs_put(&b, (1u << 16) | 253);                    /* Return: nothing emitted */
        FS(&b, 248, keep);
    }
    uint32_t nx = 0, ny = 0;
    if (smooth) {                                        /* normal of the line in NDC, length k */
        uint32_t ndc[2][2], d[2];
        for (int end = 0; end < 2; end++) {
            uint32_t t = v[pi].member < 0 ? v[pi].type : v[pi].mtype;
            uint32_t src = next++, val = next++, w = next++;
            if (v[pi].member < 0) FS(&b, 65, v[pi].in_ptr, src, v[pi].in, cst[end]);
            else FS(&b, 65, v[pi].in_ptr, src, v[pi].in, cst[end], cst[0]);
            FS(&b, 61, t, val, src);
            FS(&b, 81, tfloat, w, val, 3);
            for (uint32_t c = 0; c < 2; c++) {
                uint32_t x = next++;
                ndc[end][c] = next++;
                FS(&b, 81, tfloat, x, val, c);
                FS(&b, 136, tfloat, ndc[end][c], x, w);
            }
        }
        for (int c = 0; c < 2; c++) { d[c] = next++; FS(&b, 131, tfloat, d[c], ndc[1][c], ndc[0][c]); }
        uint32_t x2 = next++, y2 = next++, s2 = next++, root = next++, len = next++, sc = next++;
        uint32_t my = next++;
        FS(&b, 133, tfloat, x2, d[0], d[0]);
        FS(&b, 133, tfloat, y2, d[1], d[1]);
        FS(&b, 129, tfloat, s2, x2, y2);
        FS(&b, 12, tfloat, root, glsl, 31, s2);
        FS(&b, 12, tfloat, len, glsl, 40, root, ftiny);
        FS(&b, 136, tfloat, sc, fk, len);
        nx = next++; ny = next++;
        FS(&b, 127, tfloat, my, d[1]);
        FS(&b, 133, tfloat, nx, my, sc);
        FS(&b, 133, tfloat, ny, d[0], sc);
    }
    static const int lorder[4] = { 0, 1, 2, 0 }, sorder[4] = { 0, 0, 1, 1 };
    const int *order = smooth ? sorder : lorder;
    for (int e = 0; e < (smooth ? 4 : stip ? 2 : points || cull ? 3 : 4); e++) {
        for (int i = 0; i < nv; i++) {
            uint32_t t = v[i].member < 0 ? v[i].type : v[i].mtype;
            uint32_t src = next++, val = next++, dst = v[i].id;
            if (v[i].member < 0) {
                FS(&b, 65, v[i].in_ptr, src, v[i].in, cst[order[e]]);
            } else {
                FS(&b, 65, v[i].in_ptr, src, v[i].in, cst[order[e]], cst[0]);
                dst = next++;
                FS(&b, 65, v[i].out_ptr, dst, v[i].id, cst[0]);
            }
            FS(&b, 61, t, val, src);
            if (smooth && i == pi) {                     /* move sideways, in clip space */
                uint32_t w = next++, ux = next++, uy = next++, ox = next++, oy = next++;
                uint32_t off = next++, moved = next++, side = (e & 1) ? t01[1] : fneg;
                FS(&b, 81, tfloat, w, val, 3);
                FS(&b, 133, tfloat, ux, nx, side);
                FS(&b, 133, tfloat, uy, ny, side);
                FS(&b, 133, tfloat, ox, ux, w);
                FS(&b, 133, tfloat, oy, uy, w);
                FS(&b, 80, t, off, ox, oy, fzero, fzero);
                FS(&b, 129, t, moved, val, off);
                val = moved;
            }
            FS(&b, 62, dst, val);
        }
        if (stip) FS(&b, 62, tvar, t01[smooth ? e >> 1 : e]);
        if (smooth) FS(&b, 62, svar, (e & 1) ? t01[1] : fneg);
        fs_put(&b, (1u << 16) | 218);                    /* EmitVertex */
    }
    fs_put(&b, (1u << 16) | 219);                        /* EndPrimitive */
    fs_put(&b, (1u << 16) | 253);                        /* Return */
    fs_put(&b, (1u << 16) | 56);                         /* FunctionEnd */

    free(def);
    if (b.bad) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
fail:
    free(def);
    return NULL;
}
#endif
