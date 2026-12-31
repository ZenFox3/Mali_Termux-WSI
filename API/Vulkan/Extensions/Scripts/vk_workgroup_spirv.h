/* Compute shader rewrite for a smaller hardware workgroup. LocalSize is divided by
 * (fx,fy,fz) and a wrapper runs the original main() fx*fy*fz times, filling the
 * LocalInvocationID / Index and GlobalInvocationID it reads. The group count does
 * not change. Refused: Workgroup memory, control barriers, subgroup features. */
#ifndef WSI_VK_WORKGROUP_SPIRV_H
#define WSI_VK_WORKGROUP_SPIRV_H
#include "vk_fill_spirv.h"

/* NULL with *why = NULL: nothing to do. NULL with *why set: cannot be emulated. */
static uint32_t* wsi_cs_rewrite(const uint32_t* code, size_t len,
        const uint32_t* spec_id, const uint32_t* spec_val, uint32_t nspec,
        uint32_t limit, size_t* out_len, const char** why) {
    *why = NULL;
    if (len < 5 || code[0] != 0x07230203) return NULL;
    uint32_t bound = code[3], next = bound;
    if (!bound || bound > (1u << 22) || !limit) return NULL;
    const uint32_t** def = calloc(bound, sizeof *def);
    uint32_t* val = calloc(bound, sizeof *val);       /* values of 32-bit constants */
    uint32_t* spec = calloc(bound, sizeof *spec);     /* SpecId + 1 */
    uint32_t* bi = calloc(bound, sizeof *bi);         /* BuiltIn + 1 */
    uint32_t* out = NULL;
    fs_buf types = {0}, b = {0}, w = {0};
    if (!def || !val || !spec || !bi) goto done;

    const uint32_t* ep = NULL;
    uint32_t entries = 0, tuint = 0, tbool = 0, tuvec3 = 0, wgsize = 0, size[3] = {1, 1, 1};
    uint32_t size_ids[3] = {0};
    const char* bad = NULL;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 15) { entries++; if (in[1] == 5) ep = in; }
        if (op == 17 && ((in[1] >= 61 && in[1] <= 68) || in[1] == 4423 || in[1] == 4431))
            bad = "uses subgroup operations";
        if (op == 224) bad = "uses barrier()";
        if (op == 59 && wc >= 4 && in[3] == 4) bad = "uses shared memory";
        if (op == 16 && wc == 6 && in[2] == 17) memcpy(size, in + 3, 12);
        if (op == 331 && wc == 6 && in[2] == 38) memcpy(size_ids, in + 3, 12);
        if (op == 71 && wc == 4 && in[1] < bound) {
            if (in[2] == 1) spec[in[1]] = in[3] + 1;
            if (in[2] == 11) { bi[in[1]] = in[3] + 1; if (in[3] == 25) wgsize = in[1]; }
        }
        if (op == 21 && wc == 4 && in[2] == 32 && !in[3]) tuint = in[1];
        if (op == 20) tbool = in[1];
        if ((op == 21 || op == 23 || op == 32) && in[1] < bound) def[in[1]] = in;
        if ((op == 43 || op == 50) && wc == 4 && in[2] < bound) val[in[2]] = in[3];
        if ((op == 44 || op == 51) && wc > 2 && in[2] < bound) def[in[2]] = in;
    }
    if (!ep) goto done;
    for (uint32_t id = 1; id < bound; id++)       /* apply specialization */
        for (uint32_t k = 0; spec[id] && k < nspec; k++)
            if (spec_id[k] == spec[id] - 1) val[id] = spec_val[k];
    if (wgsize && wgsize < bound && def[wgsize] && (def[wgsize][0] >> 16) == 6)
        for (int d = 0; d < 3; d++) size_ids[d] = def[wgsize][3 + d];
    for (int d = 0; d < 3; d++)
        if (size_ids[d] && size_ids[d] < bound) size[d] = val[size_ids[d]];
    uint64_t total = (uint64_t)size[0] * size[1] * size[2];
    if (!total || total <= limit) goto done;
    if (total > (1u << 16)) { *why = "workgroup too large"; goto done; }
    if (entries != 1) bad = "has several entry points";
    if (bad) { *why = bad; goto done; }

    /* largest hardware size that divides the original exactly */
    uint32_t neu[3] = {1, 1, 1}, best = 0;
    for (uint32_t x = 1; x <= size[0] && x <= limit; x++) {
        if (size[0] % x) continue;
        for (uint32_t y = 1; y <= size[1] && x * y <= limit; y++) {
            if (size[1] % y) continue;
            for (uint32_t z = 1; z <= size[2] && x * y * z <= limit; z++)
                if (!(size[2] % z) && x * y * z > best) {
                    best = x * y * z;
                    neu[0] = x; neu[1] = y; neu[2] = z;
                }
        }
    }
    uint32_t f[3] = { size[0] / neu[0], size[1] / neu[1], size[2] / neu[2] };

#define TYPE(var, ...) if (!(var)) { (var) = next++; FS(&types, __VA_ARGS__); }
    TYPE(tuint, 21, tuint, 32, 0)
    TYPE(tbool, 20, tbool)
    FS_EACH(i) {
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) == 23 && in[2] == tuint && in[3] == 3) tuvec3 = in[1];
    }
    TYPE(tuvec3, 23, tuvec3, tuint, 3)
#undef TYPE
#define CONST(v) ({ uint32_t id_ = next++; FS(&types, 43, tuint, id_, (v)); id_; })
    uint32_t c0 = CONST(0), c1 = CONST(1), cF = CONST(f[0] * f[1] * f[2]);
    uint32_t cf[3], co[3];
    for (int d = 0; d < 3; d++) { cf[d] = CONST(f[d]); co[d] = CONST(size[d]); }
#undef CONST
    uint32_t cfxy = next++, coxy = next++;
    FS(&types, 43, tuint, cfxy, f[0] * f[1]);
    FS(&types, 43, tuint, coxy, size[0] * size[1]);

    /* built-in inputs that become Private */
    struct { uint32_t id, type, kind, ptr; } v[8];
    uint32_t nv = 0, wg_var = 0, wg_type = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) != 59 || in[3] != 1 || in[2] >= bound || !bi[in[2]]) continue;
        uint32_t kind = bi[in[2]] - 1;
        if (in[1] >= bound || !def[in[1]]) continue;
        if (kind == 26) { wg_var = in[2]; wg_type = def[in[1]][3]; }
        if (kind >= 27 && kind <= 29 && nv < 8) {
            v[nv].id = in[2]; v[nv].type = def[in[1]][3]; v[nv].kind = kind;
            v[nv].ptr = next++;
            FS(&types, 32, v[nv].ptr, 6, v[nv].type);
            nv++;
        }
    }
    uint32_t pin = next++, in_local = next++, new_wg = 0;
    FS(&types, 32, pin, 1, tuvec3);
    if (!wg_var) { wg_var = next++; wg_type = tuvec3; new_wg = wg_var; }
#define CS_VAR(x) ({ int r_ = -1; for (uint32_t k_ = 0; k_ < nv; k_++) if (v[k_].id == (x)) r_ = (int)k_; r_; })

    /* the wrapper: for (i = 0; i < F; i++) { set built-ins; main(); } */
    uint32_t fn = next++, l0 = next++, head = next++, cond = next++, body = next++,
             cont = next++, merge = next++, it = next++, itn = next++, more = next++;
    uint32_t tvoid = 0, tfn = 0, main_id = ep[2];
    FS_EACH(i) {
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) == 54 && in[2] == main_id) { tvoid = in[1]; tfn = in[4]; }
    }
    if (!tvoid) goto done;
#define BIN(op, type, a, c) ({ uint32_t r_ = next++; FS(&w, op, type, r_, a, c); r_; })
#define GET(a, d) ({ uint32_t r_ = next++; FS(&w, 81, tuint, r_, a, d); r_; })
    FS(&w, 54, tvoid, fn, 0, tfn);
    FS(&w, 248, l0);
    uint32_t real = next++, group = next++;
    FS(&w, 61, tuvec3, real, in_local);
    FS(&w, 61, wg_type, group, wg_var);
    if (wg_type != tuvec3) { uint32_t g = next++; FS(&w, 124, tuvec3, g, group); group = g; }
    uint32_t r[3], g[3];
    for (int d = 0; d < 3; d++) {
        r[d] = GET(real, d);
        r[d] = BIN(132, tuint, r[d], cf[d]);            /* real * f */
        g[d] = GET(group, d);
        g[d] = BIN(132, tuint, g[d], co[d]);            /* group * original size */
    }
    FS(&w, 249, head);
    FS(&w, 248, head);
    FS(&w, 245, tuint, it, c0, l0, itn, cont);
    FS(&w, 246, merge, cont, 0);
    FS(&w, 249, cond);
    FS(&w, 248, cond);
    FS(&w, 176, tbool, more, it, cF);                   /* i < F */
    FS(&w, 250, more, body, merge);
    FS(&w, 248, body);
    uint32_t k[3], loc[3], glob[3];
    k[0] = BIN(137, tuint, it, cf[0]);                  /* i % fx */
    k[1] = BIN(134, tuint, it, cf[0]);
    k[1] = BIN(137, tuint, k[1], cf[1]);                /* (i / fx) % fy */
    k[2] = BIN(134, tuint, it, cfxy);
    for (int d = 0; d < 3; d++) {
        loc[d] = BIN(128, tuint, r[d], k[d]);
        glob[d] = BIN(128, tuint, g[d], loc[d]);
    }
    uint32_t index = BIN(132, tuint, loc[2], coxy);
    uint32_t row = BIN(132, tuint, loc[1], co[0]);
    index = BIN(128, tuint, index, row);
    index = BIN(128, tuint, index, loc[0]);
    for (uint32_t n = 0; n < nv; n++) {
        uint32_t x = index, base = tuint;
        if (v[n].kind != 29) {
            uint32_t* src = v[n].kind == 27 ? loc : glob;
            x = next++; base = tuvec3;
            FS(&w, 80, tuvec3, x, src[0], src[1], src[2]);
        }
        if (v[n].type != base) { uint32_t y = next++; FS(&w, 124, v[n].type, y, x); x = y; }
        FS(&w, 62, v[n].id, x);
    }
    uint32_t call = next++;
    FS(&w, 57, tvoid, call, main_id);
    FS(&w, 249, cont);
    FS(&w, 248, cont);
    FS(&w, 128, tuint, itn, it, c1);
    FS(&w, 249, head);
    FS(&w, 248, merge);
    FS(&w, 253);
    FS(&w, 56);
#undef BIN
#undef GET

    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int seen_func = 0, decorated = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        /* the first annotation or type ends the debug section: decorate there */
        if (!decorated && (op == 71 || op == 72 || (op >= 19 && op <= 39))) {
            FS(&b, 71, in_local, 11, 27);
            if (new_wg) FS(&b, 71, new_wg, 11, 26);
            decorated = 1;
        }
        if (op == 15) {
            size_t first = b.n, s = 3;
            fs_put(&b, 0);
            while (s < wc) {
                uint32_t x = in[s++];
                if (!(x & 0xff) || !(x & 0xff00) || !(x & 0xff0000) || !(x >> 24)) break;
            }
            fs_put(&b, in[1]);
            fs_put(&b, fn);
            for (size_t j = 3; j < s; j++) fs_put(&b, in[j]);
            for (size_t j = s; j < wc; j++)
                if (CS_VAR(in[j]) < 0 || code[1] >= 0x10400) fs_put(&b, in[j]);
            fs_put(&b, in_local);
            if (new_wg) fs_put(&b, new_wg);
            if (!b.bad) b.w[first] = (uint32_t)((b.n - first) << 16) | 15;
            continue;
        }
        if ((op == 16 && wc == 6 && in[2] == 17) || (op == 331 && wc == 6 && in[2] == 38)) {
            FS(&b, 16, fn, 17, neu[0], neu[1], neu[2]);
            continue;
        }
        if ((op == 16 || op == 331) && in[1] == main_id) {
            size_t at = b.n;
            fs_copy(&b, in);
            if (!b.bad) b.w[at + 1] = fn;
            continue;
        }
        if (op == 71 && wc == 4 && in[2] == 11 && (in[3] == 25 || CS_VAR(in[1]) >= 0))
            continue;                 /* the shader keeps seeing the original size */
        if (op == 59 && !seen_func && CS_VAR(in[2]) >= 0) continue;          /* moved */
        if (op == 54 && !seen_func) {
            for (size_t j = 0; j < types.n; j++) fs_put(&b, types.w[j]);
            for (uint32_t n = 0; n < nv; n++) FS(&b, 59, v[n].ptr, v[n].id, 6);
            FS(&b, 59, pin, in_local, 1);
            if (new_wg) FS(&b, 59, pin, new_wg, 1);
            seen_func = 1;
        }
        if (op == 57)
            for (uint32_t j = 4; j < wc; j++)
                if (CS_VAR(in[j]) >= 0) *why = "passes a built-in by pointer";
        if ((op == 65 || op == 66) && wc > 3 && CS_VAR(in[3]) >= 0 &&
            in[1] < bound && def[in[1]]) {
            /* Private pointer type for this chain, declared before the first function */
            uint32_t pt = next++, ins[4] = { (4u << 16) | 32, 0, 6, 0 };
            ins[1] = pt; ins[3] = def[in[1]][3];
            size_t at = 0;
            for (size_t j = 5; !b.bad && j < b.n && (b.w[j] >> 16); j += b.w[j] >> 16)
                if ((b.w[j] & 0xffff) == 54) { at = j; break; }
            for (int j = 0; j < 4; j++) fs_put(&b, 0);
            if (b.bad || !at) { *why = "unexpected layout"; continue; }
            memmove(b.w + at + 4, b.w + at, (b.n - 4 - at) * 4);
            memcpy(b.w + at, ins, sizeof ins);
            size_t here = b.n;
            fs_copy(&b, in);
            if (!b.bad) b.w[here + 1] = pt;
            continue;
        }
        fs_copy(&b, in);
    }
#undef CS_VAR
    for (size_t j = 0; j < w.n; j++) fs_put(&b, w.w[j]);
    if (b.bad || w.bad || types.bad || *why) goto done;
    b.w[3] = next;
    *out_len = b.n;
    out = b.w;
    b.w = NULL;
done:
    free(b.w); free(w.w); free(types.w);
    free(def); free(val); free(spec); free(bi);
    return out;
}
#endif
