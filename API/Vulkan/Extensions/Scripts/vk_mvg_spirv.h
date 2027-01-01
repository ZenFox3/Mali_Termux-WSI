/* SPIR-V rewrites for the multiview tess/geom emulation. Pure C, no Vulkan types.
 * - mvg_view_const: gl_ViewIndex becomes a constant
 * - mvg_gs_layer:   an existing geometry shader writes gl_Layer before every emit
 * - mvg_build_gs:   pass-through geometry shader after a VS or TES, writes gl_Layer */
#ifndef WSI_VK_MVG_SPIRV_H
#define WSI_VK_MVG_SPIRV_H
#include "vk_fill_spirv.h"   /* fs_buf, fs_put, FS, fs_copy, FS_EACH */

#define MVG_MAXV 64
#define MVG_MAXM 64

/* words in a literal string starting at w, 0 if unterminated */
static uint32_t mvg_strwords(const uint32_t* w, uint32_t max) {
    for (uint32_t k = 0; k < max; k++)
        if (!(w[k] & 0xff) || !(w[k] & 0xff00) || !(w[k] & 0xff0000) || !(w[k] >> 24)) return k + 1;
    return 0;
}

static const uint32_t** mvg_defs(const uint32_t* code, size_t len) {
    if (len < 5 || code[0] != 0x07230203 || !code[3] || code[3] > (1u << 22)) return NULL;
    uint32_t bound = code[3];
    const uint32_t** def = calloc(bound, sizeof *def);
    if (!def) return NULL;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16, id = 0;
        if (op == 54) break;
        if (op >= 19 && op <= 38 && wc > 1) id = in[1];
        else if (((op >= 41 && op <= 52) || op == 59) && wc > 2) id = in[2];
        if (id && id < bound) def[id] = in;
    }
    return def;
}

/* id decorated with BuiltIn `bi` that is a variable of storage class `sc`, or 0 */
static uint32_t mvg_builtin_var(const uint32_t* code, size_t len, const uint32_t** def,
                                uint32_t bi, uint32_t sc) {
    FS_EACH(i) {
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) == 71 && (in[0] >> 16) > 3 && in[2] == 11 && in[3] == bi &&
            in[1] < code[3] && def[in[1]] && (def[in[1]][0] & 0xffff) == 59 && def[in[1]][3] == sc)
            return in[1];
    }
    return 0;
}

static int mvg_has_cap(const uint32_t* code, size_t len, uint32_t cap) {
    FS_EACH(i) if ((code[i] & 0xffff) == 17 && (code[i] >> 16) > 1 && code[i + 1] == cap) return 1;
    return 0;
}

/* NULL if the module does not read gl_ViewIndex. Caller frees. */
static uint32_t* mvg_view_const(const uint32_t* code, size_t len, uint32_t view, size_t* out_len) {
    const uint32_t** def = mvg_defs(code, len);
    if (!def) return NULL;
    uint32_t var = mvg_builtin_var(code, len, def, 4440, 1 /* Input */);
    const uint32_t* pt = var && def[var][1] < code[3] ? def[def[var][1]] : NULL;
    if (!pt || (pt[0] & 0xffff) != 32) { free(def); return NULL; }
    uint32_t tint = pt[3], next = code[3], priv = next++, cst = next++;
    fs_buf b = {0};
    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 17 && in[1] == 4439) continue;                       /* MultiView */
        if (op == 10 && wc > 1 &&
            !strncmp((const char*)(in + 1), "SPV_KHR_multiview", (wc - 1) * 4)) continue;
        if ((op == 71 || op == 5) && in[1] == var) continue;           /* decorations, name */
        if (op == 15 && code[1] < 0x10400) {                           /* drop from interface */
            uint32_t k = 3 + mvg_strwords(in + 3, wc - 3);
            size_t s = b.n;
            for (uint32_t j = 0; j < wc; j++)
                if (j < k || in[j] != var) fs_put(&b, in[j]);
            if (!b.bad) b.w[s] = ((uint32_t)(b.n - s) << 16) | 15;
            continue;
        }
        if (op == 59 && in[2] == var) {                                /* Private constant */
            FS(&b, 32, priv, 6, tint);
            FS(&b, 43, tint, cst, view);
            FS(&b, 59, priv, var, 6, cst);
            continue;
        }
        fs_copy(&b, in);
    }
    free(def);
    if (b.bad) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
}

static uint32_t* mvg_gs_layer(const uint32_t* code, size_t len, const char* entry,
                              uint32_t view, size_t* out_len) {
    const uint32_t** def = mvg_defs(code, len);
    if (!def) return NULL;
    uint32_t next = code[3], tint = 0;
    uint32_t layer = mvg_builtin_var(code, len, def, 9, 3 /* Output */);
    if (layer) {
        const uint32_t* pt = def[def[layer][1]];
        if (pt) tint = pt[3];
    }
    for (uint32_t i = 1; !tint && i < code[3]; i++)
        if (def[i] && (def[i][0] & 0xffff) == 21 && def[i][2] == 32 && def[i][3] == 1) tint = i;
    int add_int = !tint, add_var = !layer;
    if (add_int) tint = next++;
    uint32_t ptr = next++, cst = next++;
    if (add_var) layer = next++;
    free(def);

    fs_buf b = {0};
    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int decorated = !add_var, declared = 0, found = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 15) {
            int mine = in[1] == 3 && wc > 3 && !strncmp((const char*)(in + 3), entry, (wc - 3) * 4);
            size_t s = b.n;
            fs_copy(&b, in);
            if (mine) {
                found = 1;
                if (add_var) {
                    fs_put(&b, layer);
                    if (!b.bad) b.w[s] = ((wc + 1) << 16) | 15;
                }
            }
            continue;
        }
        if (!decorated && op >= 19 && op <= 39) { FS(&b, 71, layer, 11, 9); decorated = 1; }
        if (!declared && op == 54) {
            if (add_int) FS(&b, 21, tint, 32, 1);
            FS(&b, 43, tint, cst, view);
            if (add_var) {
                FS(&b, 32, ptr, 3, tint);
                FS(&b, 59, ptr, layer, 3);
            }
            declared = 1;
        }
        if (op == 218 || op == 220) FS(&b, 62, layer, cst);   /* before Emit[Stream]Vertex */
        fs_copy(&b, in);
    }
    if (b.bad || !found || !declared) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
}

typedef struct {
    uint32_t id, type, struct_id;        /* original variable, pointee, block struct or 0 */
    uint32_t in, out, sin, sout;
    uint32_t nm, member[MVG_MAXM], mtype[MVG_MAXM];
} mvg_var;

/* input primitive of the generated shader */
enum { MVG_POINTS, MVG_LINES, MVG_LINES_ADJ, MVG_TRIANGLES, MVG_TRIANGLES_ADJ };

typedef struct { fs_buf decl; uint32_t next, tint, cst[MVG_MAXM]; } mvg_gen;

static uint32_t mvg_int(mvg_gen* g, uint32_t v) {
    if (!g->cst[v]) { g->cst[v] = g->next++; FS(&g->decl, 43, g->tint, g->cst[v], v); }
    return g->cst[v];
}
static uint32_t mvg_ptr(mvg_gen* g, uint32_t sc, uint32_t type) {
    uint32_t id = g->next++;
    FS(&g->decl, 32, id, sc, type);
    return id;
}
static uint32_t mvg_new_var(mvg_gen* g, uint32_t sc, uint32_t type) {
    uint32_t p = mvg_ptr(g, sc, type), id = g->next++;
    FS(&g->decl, 59, p, id, sc);
    return id;
}

/* Outputs of `entry` (execution model `model`: 0 VS, 2 TES) are copied unchanged. */
static uint32_t* mvg_build_gs(const uint32_t* code, size_t len, const char* entry, uint32_t model,
                              int prim, uint32_t view, size_t* out_len) {
    const uint32_t** def = mvg_defs(code, len);
    if (!def) return NULL;
    uint32_t bound = code[3];
    mvg_var* v = calloc(MVG_MAXV, sizeof *v);
    mvg_gen g = { .next = bound };
    fs_buf b = {0}, ann = {0}, body = {0};
    const uint32_t* ep = NULL;
    uint32_t tvoid = 0, tfn = 0, nv = 0;
    if (!v) goto fail;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t wc = in[0] >> 16;
        if ((in[0] & 0xffff) == 15 && wc > 3 && in[1] == model &&
            !strncmp((const char*)(in + 3), entry, (wc - 3) * 4)) ep = in;
    }
    if (!ep) goto fail;
    for (uint32_t i = 1; i < bound; i++) {
        const uint32_t* t = def[i];
        if (!t) continue;
        uint32_t op = t[0] & 0xffff;
        if (op == 19) tvoid = i;
        if (op == 21 && t[2] == 32 && t[3] == 1) g.tint = i;
    }
    for (uint32_t i = 1; tvoid && i < bound; i++)
        if (def[i] && (def[i][0] & 0xffff) == 33 && (def[i][0] >> 16) == 3 && def[i][2] == tvoid) tfn = i;

    int clip = mvg_has_cap(code, len, 32), cull = mvg_has_cap(code, len, 33);
    for (uint32_t k = 3 + mvg_strwords(ep + 3, (ep[0] >> 16) - 3); k < ep[0] >> 16; k++) {
        uint32_t id = ep[k];
        const uint32_t* var = id < bound ? def[id] : NULL;
        if (!var || (var[0] & 0xffff) != 59 || var[3] != 3 /* Output */) continue;
        const uint32_t* pt = var[1] < bound ? def[var[1]] : NULL;
        if (!pt || (pt[0] & 0xffff) != 32 || pt[3] >= bound || !def[pt[3]]) goto fail;
        mvg_var x = { .id = id, .type = pt[3] };
        int builtin = -1, block = 0;
        const uint32_t* st = def[x.type];
        FS_EACH(i) {
            const uint32_t* in = code + i;
            uint32_t op = in[0] & 0xffff, n = in[0] >> 16;
            if (op == 71 && n > 3 && in[1] == id && in[2] == 11) builtin = (int)in[3];
            if (op == 71 && n > 2 && in[1] == x.type && in[2] == 2) block = 1;
        }
        /* only Position, ClipDistance and CullDistance can be carried over */
        if (builtin >= 0 && !(builtin == 0 || (builtin == 3 && clip) || (builtin == 4 && cull)))
            continue;
        if (block && (st[0] & 0xffff) == 30) {
            x.struct_id = x.type;
            uint32_t count = (st[0] >> 16) - 2;
            for (uint32_t m = 0; m < count; m++) {
                int mb = -1;
                FS_EACH(i) {
                    const uint32_t* in = code + i;
                    if ((in[0] & 0xffff) == 72 && (in[0] >> 16) > 4 && in[1] == x.type &&
                        in[2] == m && in[3] == 11) mb = (int)in[4];
                }
                if (mb >= 0 && !(mb == 0 || (mb == 3 && clip) || (mb == 4 && cull))) continue;
                if (x.nm == MVG_MAXM) goto fail;
                x.member[x.nm] = m;
                x.mtype[x.nm++] = st[2 + m];
            }
            if (!x.nm) continue;
        }
        if (nv == MVG_MAXV) goto fail;
        v[nv++] = x;
    }

    int add_void = !tvoid, add_fn = !tfn, add_int = !g.tint;
    if (add_void) tvoid = g.next++;
    if (add_fn) tfn = g.next++;
    if (add_int) g.tint = g.next++;
    if (add_void) FS(&g.decl, 19, tvoid);
    if (add_fn) FS(&g.decl, 33, tfn, tvoid);
    if (add_int) FS(&g.decl, 21, g.tint, 32, 1);

    static const uint32_t in_mode[5] = { 19, 20, 21, 22, 23 };
    static const uint32_t in_count[5] = { 1, 2, 4, 3, 6 };
    static const uint32_t out_mode[5] = { 27, 28, 28, 29, 29 };
    static const uint32_t out_count[5] = { 1, 2, 2, 3, 3 };
    static const uint32_t order[5][3] = { {0}, {0, 1}, {1, 2}, {0, 1, 2}, {0, 2, 4} };
    uint32_t len_const = mvg_int(&g, in_count[prim]);

    for (uint32_t i = 0; i < nv; i++) {
        mvg_var* x = &v[i];
        uint32_t in_elem = x->type, out_type = x->type;
        if (x->struct_id) {
            /* separate input and output block types: Mali draws nothing otherwise */
            x->sin = g.next++; x->sout = g.next++;
            for (int s = 0; s < 2; s++) {
                uint32_t sid = s ? x->sout : x->sin;
                fs_put(&g.decl, ((x->nm + 2) << 16) | 30);
                fs_put(&g.decl, sid);
                for (uint32_t m = 0; m < x->nm; m++) fs_put(&g.decl, x->mtype[m]);
                FS(&ann, 71, sid, 2);
                FS_EACH(k) {
                    const uint32_t* in = code + k;
                    if ((in[0] & 0xffff) != 72 || (in[0] >> 16) < 4 || in[1] != x->struct_id) continue;
                    if (in[3] >= 35 && in[3] <= 37) continue;          /* xfb */
                    for (uint32_t m = 0; m < x->nm; m++)
                        if (x->member[m] == in[2]) {
                            size_t at = ann.n;
                            fs_copy(&ann, in);
                            if (!ann.bad) { ann.w[at + 1] = sid; ann.w[at + 2] = m; }
                        }
                }
            }
            in_elem = x->sin;
            out_type = x->sout;
        }
        uint32_t arr = g.next++;
        FS(&g.decl, 28, arr, in_elem, len_const);
        x->in = mvg_new_var(&g, 1, arr);
        x->out = mvg_new_var(&g, 3, out_type);
        FS_EACH(k) {                                               /* variable decorations */
            const uint32_t* in = code + k;
            uint32_t n = in[0] >> 16;
            if ((in[0] & 0xffff) != 71 || n < 3 || in[1] != x->id) continue;
            if (in[2] == 29 || (in[2] >= 35 && in[2] <= 37)) continue;
            for (int s = 0; s < 2; s++) {
                size_t at = ann.n;
                fs_copy(&ann, in);
                if (!ann.bad) ann.w[at + 1] = s ? x->out : x->in;
            }
        }
    }

    uint32_t layer = mvg_new_var(&g, 3, g.tint);
    uint32_t pid_in = mvg_new_var(&g, 1, g.tint), pid_out = mvg_new_var(&g, 3, g.tint);
    FS(&ann, 71, layer, 11, 9);
    FS(&ann, 71, pid_in, 11, 7);
    FS(&ann, 71, pid_out, 11, 7);
    uint32_t cview = g.next++;
    FS(&g.decl, 43, g.tint, cview, view);

    uint32_t fmain = g.next++;
    FS(&body, 54, tvoid, fmain, 0, tfn);
    FS(&body, 248, g.next++);
    for (uint32_t e = 0; e < out_count[prim]; e++) {
        uint32_t vert = mvg_int(&g, order[prim][e]);
        for (uint32_t i = 0; i < nv; i++) {
            mvg_var* x = &v[i];
            uint32_t n = x->struct_id ? x->nm : 1;
            for (uint32_t m = 0; m < n; m++) {                     /* member by member */
                uint32_t t = x->struct_id ? x->mtype[m] : x->type;
                uint32_t sp = mvg_ptr(&g, 1, t), src = g.next++, val = g.next++, dst = x->out;
                if (x->struct_id) {
                    uint32_t cm = mvg_int(&g, m), dp = mvg_ptr(&g, 3, t);
                    FS(&body, 65, sp, src, x->in, vert, cm);
                    dst = g.next++;
                    FS(&body, 65, dp, dst, x->out, cm);
                } else {
                    FS(&body, 65, sp, src, x->in, vert);
                }
                FS(&body, 61, t, val, src);
                FS(&body, 62, dst, val);
            }
        }
        uint32_t pid = g.next++;
        FS(&body, 61, g.tint, pid, pid_in);
        FS(&body, 62, pid_out, pid);
        FS(&body, 62, layer, cview);
        fs_put(&body, (1u << 16) | 218);                           /* EmitVertex */
    }
    fs_put(&body, (1u << 16) | 219);
    fs_put(&body, (1u << 16) | 253);
    fs_put(&body, (1u << 16) | 56);

    /* assemble the module in SPIR-V section order */
    fs_put(&b, code[0]); fs_put(&b, code[1]); fs_put(&b, 0); fs_put(&b, 0); fs_put(&b, 0);
    FS_EACH(i) if ((code[i] & 0xffff) == 17 && code[i + 1] != 69 && code[i + 1] != 5254 &&
                   code[i + 1] != 3 /* Tessellation */) fs_copy(&b, code + i);
    FS(&b, 17, 2);                                                 /* Geometry */
    FS_EACH(i) if ((code[i] & 0xffff) == 10) fs_copy(&b, code + i);
    FS_EACH(i) if ((code[i] & 0xffff) == 11) fs_copy(&b, code + i);
    FS_EACH(i) if ((code[i] & 0xffff) == 14) fs_copy(&b, code + i);
    size_t at = b.n;
    fs_put(&b, 0); fs_put(&b, 3); fs_put(&b, fmain); fs_put(&b, 0x6e69616d); fs_put(&b, 0);
    for (uint32_t i = 0; i < nv; i++) { fs_put(&b, v[i].in); fs_put(&b, v[i].out); }
    fs_put(&b, layer); fs_put(&b, pid_in); fs_put(&b, pid_out);
    if (!b.bad) b.w[at] = ((uint32_t)(b.n - at) << 16) | 15;
    FS(&b, 16, fmain, in_mode[prim]);
    FS(&b, 16, fmain, 0, 1);                                       /* Invocations 1 */
    FS(&b, 16, fmain, out_mode[prim]);
    FS(&b, 16, fmain, 26, out_count[prim]);                        /* OutputVertices */
    FS_EACH(i) {            /* decorations of types (not of replaced blocks) and SpecId */
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, n = in[0] >> 16;
        if ((op != 71 && op != 72) || n < 3 || in[1] >= bound || !def[in[1]]) continue;
        uint32_t dop = def[in[1]][0] & 0xffff;
        int replaced = 0;
        for (uint32_t k = 0; k < nv; k++) if (v[k].struct_id == in[1]) replaced = 1;
        if (replaced || dop == 59) continue;
        if (dop <= 38 || in[2] == 1 /* SpecId */) fs_copy(&b, in);
    }
    for (size_t i = 0; i < ann.n; i++) fs_put(&b, ann.w[i]);
    FS_EACH(i) {
        uint32_t op = code[i] & 0xffff;
        if (op == 54) break;
        if (op == 1 || (op >= 19 && op <= 39) || (op >= 41 && op <= 46) || (op >= 48 && op <= 52))
            fs_copy(&b, code + i);
    }
    for (size_t i = 0; i < g.decl.n; i++) fs_put(&b, g.decl.w[i]);
    for (size_t i = 0; i < body.n; i++) fs_put(&b, body.w[i]);
    if (b.bad || ann.bad || body.bad || g.decl.bad) goto fail;
    b.w[3] = g.next;
    *out_len = b.n;
    free(def); free(v); free(ann.w); free(body.w); free(g.decl.w);
    return b.w;
fail:
    free(def); free(v); free(b.w); free(ann.w); free(body.w); free(g.decl.w);
    return NULL;
}
#endif
