/* shaderTessellationAndGeometryPointSize on drivers that lack it (partial).
 * Tessellation and geometry accesses to PointSize are redirected to a Private
 * variable holding 1.0 and the two capabilities are removed, so points produced
 * by those stages are always 1 pixel. Other sizes are NOT emulated.
 * VK_EMU_TGPOINTSIZE=0 turns it off.
 * Not covered: whole gl_PerVertex copies, whole-array copies of a PointSize
 * array, modules that also hold a vertex entry point, inline shader modules
 * (maintenance5), shader objects.
 * Pure SPIR-V code, no Vulkan dependency. */
#ifndef WSI_VK_TG_POINT_SIZE_H
#define WSI_VK_TG_POINT_SIZE_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t def;      /* word offset of the defining instruction, 0 = none */
    uint32_t redirect; /* this id is replaced by the dummy pointer */
    uint8_t  builtin;  /* variable decorated BuiltIn PointSize */
} tg_id;

static uint32_t tg_def_op(const uint32_t* in, const tg_id* ids, uint32_t bound, uint32_t id) {
    return (id < bound && ids[id].def) ? (in[ids[id].def] & 0xffff) : 0;
}

/* Returns a malloc'ed module, or NULL when nothing has to (or can) be changed.
 * *lost is set when a value other than the constant 1.0 gets discarded. */
static uint32_t* wsi_tg_rewrite(const uint32_t* in, size_t n, size_t* out_n, int* lost) {
    *lost = 0;
    if (n < 5 || in[0] != 0x07230203u) return NULL;
    uint32_t bound = in[3];
    if (!bound || bound > (1u << 22)) return NULL;

    int has_cap = 0;
    size_t first_fn = 0;
    for (size_t o = 5; o < n;) {
        uint32_t wc = in[o] >> 16, op = in[o] & 0xffff;
        if (!wc || o + wc > n) return NULL;
        if (op == 17 && wc == 2 && (in[o+1] == 23 || in[o+1] == 24)) has_cap = 1;
        if (op == 15 && wc > 3 && in[o+1] == 0) return NULL; /* vertex entry point */
        if (op == 54 && !first_fn) first_fn = o;
        o += wc;
    }
    if (!has_cap || !first_fn) return NULL;

    tg_id* ids = (tg_id*)calloc(bound, sizeof *ids);
    if (!ids) return NULL;
    uint32_t f32 = 0, ptr_priv = 0;

    for (size_t o = 5; o < n; o += in[o] >> 16) {
        const uint32_t* w = in + o;
        uint32_t wc = w[0] >> 16, op = w[0] & 0xffff, id = 0;
        if (op == 71 && wc >= 4 && w[2] == 11 && w[3] == 1 && w[1] < bound) ids[w[1]].builtin = 1;
        if ((op >= 19 && op <= 39) && wc >= 2) id = w[1];                 /* types */
        else if ((op == 43 || op == 59 || op == 65 || op == 66) && wc >= 3) id = w[2];
        if (id && id < bound) ids[id].def = (uint32_t)o;
        if (op == 22 && wc >= 3 && w[2] == 32) f32 = w[1];
        if (op == 32 && wc == 4 && w[2] == 6 && f32 && w[3] == f32) ptr_priv = w[1];
    }
    if (!f32) { free(ids); return NULL; }

    uint32_t dummy = bound;
    int found = 0;

    /* standalone float variables decorated BuiltIn PointSize */
    for (uint32_t v = 1; v < bound; v++) {
        if (!ids[v].builtin || tg_def_op(in, ids, bound, v) != 59) continue;
        uint32_t pt = in[ids[v].def + 1];
        if (tg_def_op(in, ids, bound, pt) == 32 && in[ids[pt].def + 3] == f32) {
            ids[v].redirect = 1;
            found = 1;
        }
    }

    /* access chains that end on PointSize */
    for (size_t o = first_fn; o < n; o += in[o] >> 16) {
        const uint32_t* w = in + o;
        uint32_t wc = w[0] >> 16, op = w[0] & 0xffff;
        if ((op != 65 && op != 66) || wc < 5 || w[2] >= bound || w[3] >= bound) continue;
        uint32_t base = w[3], bop = tg_def_op(in, ids, bound, base);
        if (bop != 59 && bop != 65 && bop != 66) continue;
        uint32_t pt = in[ids[base].def + 1];
        if (tg_def_op(in, ids, bound, pt) != 32) continue;
        uint32_t t = in[ids[pt].def + 3];
        int hit = 0;
        uint32_t i = 4;
        for (; i < wc; i++) {
            uint32_t top = tg_def_op(in, ids, bound, t);
            if (top == 28 || top == 29) { t = in[ids[t].def + 2]; continue; }
            if (top != 30) break;
            if (tg_def_op(in, ids, bound, w[i]) != 43) break;
            uint32_t m = in[ids[w[i]].def + 3];
            if (m + 2 >= (in[ids[t].def] >> 16)) break;
            int is_ps = 0;
            for (size_t d = 5; d < first_fn; d += in[d] >> 16)
                if ((in[d] & 0xffff) == 72 && (in[d] >> 16) >= 5 && in[d+1] == t &&
                    in[d+2] == m && in[d+3] == 11 && in[d+4] == 1) { is_ps = 1; break; }
            if (is_ps) { hit = (i == wc - 1); break; }
            t = in[ids[t].def + 2 + m];
        }
        /* element of a standalone PointSize array */
        if (bop == 59 && ids[base].builtin && !ids[base].redirect && i == wc) hit = 1;
        if (hit) { ids[w[2]].redirect = 1; found = 1; }
    }

    uint32_t* out = (uint32_t*)malloc((n * 2 + 64) * sizeof *out);
    if (!out) { free(ids); return NULL; }
    memcpy(out, in, 5 * sizeof *out);
    size_t k = 5;
    uint32_t next = bound + 1;
    uint32_t one = 0;
    int in_body = 0;

#define TG_R(x) ((x) < bound && ids[x].redirect)
    for (size_t o = 5; o < n; o += in[o] >> 16) {
        const uint32_t* w = in + o;
        uint32_t wc = w[0] >> 16, op = w[0] & 0xffff;
        if (op == 17 && wc == 2 && (w[1] == 23 || w[1] == 24)) continue;

        if (found && o == first_fn) {
            if (!ptr_priv) {
                ptr_priv = next++;
                out[k++] = (4u << 16) | 32u; out[k++] = ptr_priv; out[k++] = 6; out[k++] = f32;
            }
            one = next++;
            out[k++] = (4u << 16) | 43u; out[k++] = f32; out[k++] = one; out[k++] = 0x3f800000u;
            out[k++] = (5u << 16) | 59u; out[k++] = ptr_priv; out[k++] = dummy;
            out[k++] = 6; out[k++] = one;
        }
        if (o == first_fn) in_body = 1;

        /* names and decorations of removed access chains */
        if ((op == 5 || op == 71) && wc >= 2 && TG_R(w[1]) &&
            tg_def_op(in, ids, bound, w[1]) != 59) continue;
        if (in_body && (op == 65 || op == 66) && wc >= 3 && TG_R(w[2])) continue;

        size_t at = k;
        memcpy(out + k, w, wc * sizeof *out);
        k += wc;

        /* SPIR-V 1.4+: entry points list every global they use */
        if (found && op == 15 && in[1] >= 0x00010400u) {
            out[k++] = dummy;
            out[at] = ((wc + 1) << 16) | 15u;
        }
        if (!in_body) continue;

        uint32_t first = 0, last = 0;
        if (op == 61 && wc >= 4) first = last = 3;                       /* OpLoad */
        else if (op == 62 && wc >= 3) {                                  /* OpStore */
            first = last = 1;
            if (TG_R(w[1]) && !(tg_def_op(in, ids, bound, w[2]) == 43 &&
                                in[ids[w[2]].def + 3] == 0x3f800000u)) *lost = 1;
        }
        else if (op == 63 && wc >= 3) { first = 1; last = 2; }           /* OpCopyMemory */
        else if (op == 83 && wc >= 4) first = last = 3;                  /* OpCopyObject */
        else if (op == 57 && wc > 4) { first = 4; last = wc - 1; }       /* OpFunctionCall */
        for (uint32_t q = first; first && q <= last; q++)
            if (TG_R(w[q])) out[at + q] = dummy;
    }
#undef TG_R
    out[3] = next;
    free(ids);
    *out_n = k;
    return out;
}
#endif
