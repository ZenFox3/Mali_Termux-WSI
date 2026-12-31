/* SPIR-V rewrite for depthClamp emulation. Pure C, no Vulkan types.
 * Before every OpReturn of the entry function (vertex, tess eval), or before every
 * OpEmitVertex (geometry):  z = w > 0 ? clamp(z, 0, w) : w
 * No new variables, capabilities or varyings. */
#ifndef WSI_VK_DEPTH_CLAMP_SPIRV_H
#define WSI_VK_DEPTH_CLAMP_SPIRV_H
#include "vk_fill_spirv.h"   /* fs_buf, fs_put, FS, fs_copy, FS_EACH */

/* model: 0 = Vertex, 2 = TessellationEvaluation, 3 = Geometry.
 * NULL if the entry point has no Position output. Caller frees. */
static uint32_t* wsi_dc_rewrite(const uint32_t* code, size_t len, const char* entry,
                                uint32_t model, size_t* out_len) {
    if (len < 5 || code[0] != 0x07230203) return NULL;
    uint32_t bound = code[3], next = bound;
    if (!bound || bound > (1u << 22)) return NULL;
    const uint32_t** def = calloc(bound, sizeof *def);
    if (!def) return NULL;

    const uint32_t* ep = NULL;
    uint32_t tfloat = 0, tbool = 0, tint = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 15 && wc > 3 && in[1] == model &&
            !strncmp((const char*)(in + 3), entry, (wc - 3) * 4)) ep = in;
        if (op == 20) tbool = in[1];
        if (op == 21 && wc == 4 && in[2] == 32) tint = in[1];
        if (op == 22 && wc == 3 && in[2] == 32) tfloat = in[1];
        if (op == 32 && wc == 4 && in[1] < bound) def[in[1]] = in;   /* OpTypePointer */
    }

    uint32_t var = 0, member = 0;
    int in_block = 0;
    if (ep) {
        size_t k = 3, ewc = ep[0] >> 16;          /* skip the entry point name */
        while (k < ewc) {
            uint32_t x = ep[k++];
            if (!(x & 0xff) || !(x & 0xff00) || !(x & 0xff0000) || !(x >> 24)) break;
        }
        for (; k < ewc && !var; k++) {
            uint32_t id = ep[k], type = 0;
            FS_EACH(i) {                           /* is it an Output variable? */
                const uint32_t* v = code + i;
                if ((v[0] & 0xffff) == 59 && (v[0] >> 16) >= 4 && v[2] == id && v[3] == 3 &&
                    v[1] < bound && def[v[1]]) type = def[v[1]][3];
            }
            if (!type) continue;
            FS_EACH(i) {
                const uint32_t* d = code + i;
                uint32_t op = d[0] & 0xffff, n = d[0] >> 16;
                if (op == 71 && n == 4 && d[1] == id && d[2] == 11 && d[3] == 0) var = id;
                if (op == 72 && n == 5 && d[1] == type && d[3] == 11 && d[4] == 0) {
                    var = id; in_block = 1; member = d[2];
                }
            }
        }
    }
    free(def);
    if (!var) return NULL;

    fs_buf types = {0}, b = {0};
    if (!tfloat) { tfloat = next++; FS(&types, 22, tfloat, 32); }
    if (!tbool)  { tbool = next++;  FS(&types, 20, tbool); }
    if (!tint)   { tint = next++;   FS(&types, 21, tint, 32, 0); }
    uint32_t pf = next++, c2 = next++, c3 = next++, cm = next++, f0 = next++;
    FS(&types, 32, pf, 3, tfloat);
    FS(&types, 43, tint, c2, 2);
    FS(&types, 43, tint, c3, 3);
    FS(&types, 43, tint, cm, member);
    FS(&types, 43, tfloat, f0, 0);

    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int seen_func = 0, in_entry = 0, patched = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff;
        if (op == 54) {                                   /* OpFunction */
            if (!seen_func) for (size_t k = 0; k < types.n; k++) fs_put(&b, types.w[k]);
            seen_func = 1;
            in_entry = in[2] == ep[2];
        }
        int here = model == 3 ? (op == 218 || op == 220)  /* OpEmit(Stream)Vertex */
                              : (op == 253 && in_entry);  /* OpReturn */
        if (here) {
            uint32_t pz = next++, pw = next++, z = next++, w = next++, lo = next++,
                     a = next++, hi = next++, c = next++, front = next++, r = next++;
            if (in_block) {
                FS(&b, 65, pf, pz, var, cm, c2);
                FS(&b, 65, pf, pw, var, cm, c3);
            } else {
                FS(&b, 65, pf, pz, var, c2);
                FS(&b, 65, pf, pw, var, c3);
            }
            FS(&b, 61, tfloat, z, pz);
            FS(&b, 61, tfloat, w, pw);
            FS(&b, 184, tbool, lo, z, f0);                /* z < 0 */
            FS(&b, 169, tfloat, a, lo, f0, z);
            FS(&b, 186, tbool, hi, a, w);                 /* z > w */
            FS(&b, 169, tfloat, c, hi, w, a);
            FS(&b, 186, tbool, front, w, f0);             /* w > 0 */
            FS(&b, 169, tfloat, r, front, c, w);
            FS(&b, 62, pz, r);
            patched = 1;
        }
        fs_copy(&b, in);
    }
    int bad = b.bad || types.bad || !patched;
    free(types.w);
    if (bad) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
}
#endif
