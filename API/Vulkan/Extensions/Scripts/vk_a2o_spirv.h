/* alphaToOne in the fragment shader: a function called before every return of the entry
 * point writes 1 to the alpha of all float outputs. With samples != 0 (alphaToCoverage was
 * on) it first turns the original alpha of location 0 into gl_SampleMask. Pure C. */
#ifndef WSI_VK_A2O_SPIRV_H
#define WSI_VK_A2O_SPIRV_H
#include "vk_fill_spirv.h"
#define A2O_MAXV 16

/* NULL if there is nothing to do or the module can't be handled. Caller frees. */
static uint32_t* wsi_a2o_patch_fs(const uint32_t* code, size_t len, const char* entry,
                                  uint32_t samples, size_t* out_len) {
    if (len < 5 || code[0] != 0x07230203) return NULL;
    const uint32_t bound = code[3];
    const uint32_t** def = calloc(bound ? bound : 1, sizeof *def);
    if (!def) return NULL;
    uint32_t next = bound, fmain = 0, tvoid = 0, tfloat = 0, tuint = 0, tfn = 0, glsl = 0, mask = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16, id = 0;
        if (op == 54) break;
        if (op >= 19 && op <= 38 && wc > 1) id = in[1];
        else if (((op >= 41 && op <= 52) || op == 59) && wc > 2) id = in[2];
        if (id && id < bound) def[id] = in;
        if (op == 11 && wc > 2 && !strncmp((const char*)(in + 2), "GLSL.std.450", (wc - 2) * 4)) glsl = in[1];
        if (op == 15 && wc > 3 && in[1] == 4 && !strncmp((const char*)(in + 3), entry, (wc - 3) * 4))
            fmain = in[2];
        if (op == 19) tvoid = in[1];
        if (op == 21 && wc == 4 && in[2] == 32 && in[3] == 0) tuint = in[1];
        if (op == 22 && wc > 2 && in[2] == 32) tfloat = in[1];
        if (op == 33 && wc == 3 && in[2] == tvoid) tfn = in[1];
    }
    struct { uint32_t var, count; } out[A2O_MAXV];       /* count 0: plain vec4 */
    int nout = 0, src = -1;
    FS_EACH(i) {                                         /* outputs with a Location */
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) == 54) break;
        if ((in[0] & 0xffff) != 59 || in[3] != 3 || in[1] >= bound || !def[in[1]]) continue;
        uint32_t id = in[2], type = def[in[1]][3], loc = UINT32_MAX, index = 0, builtin = 0;
        for (size_t j = 5; j < len && (code[j] >> 16) && j + (code[j] >> 16) <= len; j += code[j] >> 16) {
            const uint32_t* x = code + j;
            if ((x[0] & 0xffff) != 71 || (x[0] >> 16) < 4 || x[1] != id) continue;
            if (x[2] == 30) loc = x[3];
            if (x[2] == 32) index = x[3];
            if (x[2] == 11) builtin = x[3];
        }
        if (builtin == 20) mask = id;                    /* SampleMask written by the app */
        if (loc == UINT32_MAX || type >= bound || !def[type]) continue;
        uint32_t count = 0;
        if ((def[type][0] & 0xffff) == 28) {             /* array of outputs */
            const uint32_t* n = def[type][3] < bound ? def[def[type][3]] : NULL;
            count = n && (n[0] & 0xffff) == 43 ? n[3] : 0;
            type = def[type][2];
            if (!count || type >= bound || !def[type]) continue;
        }
        if ((def[type][0] & 0xffff) != 23 || def[type][2] != tfloat || def[type][3] != 4) continue;
        if (nout == A2O_MAXV) break;
        if (loc == 0 && !index) src = nout;
        out[nout].var = id;
        out[nout++].count = count;
    }
    if (!fmain || !tvoid || !tfn || !tfloat || !nout) { free(def); return NULL; }
    const int cover = samples && src >= 0;
    uint32_t melem = 0;
    if (cover && mask) {                                 /* element type of the app's mask */
        const uint32_t* p = def[def[mask][1]];
        const uint32_t* a = p && p[3] < bound ? def[p[3]] : NULL;
        if (a && (a[0] & 0xffff) == 28) melem = a[2];
        if (!melem) { free(def); return NULL; }
    }

    const int add_uint = !tuint, add_glsl = cover && !glsl, add_mask = cover && !mask;
    if (add_uint) tuint = next++;
    if (add_glsl) glsl = next++;
    const uint32_t pf = next++, fone = next++, fzero = next++, fhalf = next++;
    const uint32_t c0 = next++, c1 = next++, c3 = next++, fsmp = next++, post = next++;
    uint32_t idx[32], nidx = 0;
    for (int k = 0; k < nout; k++)
        for (uint32_t e = nidx; e < out[k].count && e < 32; e++) idx[nidx++] = next++;
    uint32_t arr = 0, parr = 0, pelem = 0;
    if (add_mask) { arr = next++; parr = next++; mask = next++; melem = tuint; }
    if (cover) pelem = next++;
    union { float f; uint32_t u; } s;
    s.f = (float)samples;

    fs_buf b = {0};
    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int did_deco = 0, did_types = 0, in_main = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 14 && add_glsl) FS(&b, 11, glsl, 0x4c534c47, 0x6474732e, 0x3035342e, 0);
        if (!did_deco && ((op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == 59)) {
            if (add_mask) FS(&b, 71, mask, 11, 20);      /* BuiltIn SampleMask */
            did_deco = 1;
        }
        if (op == 54 && !did_types) {
            if (add_uint) FS(&b, 21, tuint, 32, 0);
            FS(&b, 32, pf, 3, tfloat);
            FS(&b, 43, tfloat, fone, 0x3f800000);
            FS(&b, 43, tfloat, fzero, 0);
            FS(&b, 43, tfloat, fhalf, 0x3f000000);
            FS(&b, 43, tfloat, fsmp, s.u);
            FS(&b, 43, tuint, c0, 0);
            FS(&b, 43, tuint, c1, 1);
            FS(&b, 43, tuint, c3, 3);
            for (uint32_t e = 0; e < nidx; e++) FS(&b, 43, tuint, idx[e], e);
            if (add_mask) {
                FS(&b, 28, arr, tuint, c1);
                FS(&b, 32, parr, 3, arr);
                FS(&b, 59, parr, mask, 3);
            }
            if (cover) FS(&b, 32, pelem, 3, melem);
            did_types = 1;
        }
        if (add_mask && op == 15 && wc > 3 && in[2] == fmain) {
            fs_put(&b, ((wc + 1) << 16) | 15);
            for (uint32_t k = 1; k < wc; k++) fs_put(&b, in[k]);
            fs_put(&b, mask);
            continue;
        }
        if (op == 54) in_main = in[2] == fmain;
        if (op == 56) in_main = 0;
        if (op == 253 && in_main) { FS(&b, 57, tvoid, next, post); next++; }
        fs_copy(&b, in);
    }

    uint32_t label = next++;
    FS(&b, 54, tvoid, post, 0, tfn);
    FS(&b, 248, label);
    if (cover) {                                         /* coverage from the original alpha */
        uint32_t p = next++, a = next++, cl = next++, m = next++, r = next++, n = next++;
        uint32_t bits = next++, val = next++, mp = next++;
        if (out[src].count) FS(&b, 65, pf, p, out[src].var, c0, c3);
        else FS(&b, 65, pf, p, out[src].var, c3);
        FS(&b, 61, tfloat, a, p);
        FS(&b, 12, tfloat, cl, glsl, 43, a, fzero, fone);
        FS(&b, 133, tfloat, m, cl, fsmp);
        FS(&b, 129, tfloat, r, m, fhalf);
        FS(&b, 109, tuint, n, r);
        FS(&b, 196, tuint, bits, c1, n);                 /* 1 << n */
        FS(&b, 130, tuint, val, bits, c1);
        FS(&b, 65, pelem, mp, mask, c0);
        uint32_t res = next++;
        if (add_mask) FS(&b, 199, melem, res, val, val);
        else {
            uint32_t old = next++;
            FS(&b, 61, melem, old, mp);
            FS(&b, 199, melem, res, old, val);
        }
        FS(&b, 62, mp, res);
    }
    for (int k = 0; k < nout; k++)
        for (uint32_t e = 0; e < (out[k].count ? out[k].count : 1) && e < 32; e++) {
            uint32_t p = next++;
            if (out[k].count) FS(&b, 65, pf, p, out[k].var, idx[e], c3);
            else FS(&b, 65, pf, p, out[k].var, c3);
            FS(&b, 62, p, fone);
        }
    fs_put(&b, (1u << 16) | 253);
    fs_put(&b, (1u << 16) | 56);
    free(def);
    if (b.bad || !did_types) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    return b.w;
}
#endif
