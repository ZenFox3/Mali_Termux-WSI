/* Vertex shader rewrite for multiViewport emulation. Pure C, no Vulkan types.
 * gl_ViewportIndex becomes a Private variable; a new main() runs the original one
 * and moves the vertex outside the view volume unless the index equals `want`. */
#ifndef WSI_VK_MV_SPIRV_H
#define WSI_VK_MV_SPIRV_H
#include "vk_fill_spirv.h"   /* fs_buf, fs_put, FS, fs_copy, FS_EACH */

/* NULL if the shader does not declare a ViewportIndex output, or is unsupported. */
static uint32_t* wsi_mv_rewrite(const uint32_t* code, size_t len, const char* entry,
                                uint32_t want, size_t* out_len) {
    if (len < 5 || code[0] != 0x07230203) return NULL;
    uint32_t bound = code[3], next = bound;
    if (!bound || bound > (1u << 22)) return NULL;
    const uint32_t** def = calloc(bound, sizeof *def);
    fs_buf b = {0};
    if (!def) return NULL;
    const uint32_t* ep = NULL;
    uint32_t tvoid = 0, tbool = 0, tfloat = 0, tv4 = 0, vi = 0, pos = 0;
    int member = -1;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16, id = 0;
        if (op == 15 && wc > 3 && in[1] == 0 &&
            !strncmp((const char*)(in + 3), entry, (wc - 3) * 4)) ep = in;
        if (op >= 19 && op <= 38 && wc > 1) id = in[1];
        else if ((op == 43 || op == 59) && wc > 2) id = in[2];
        if (id && id < bound) def[id] = in;
        if (op == 19) tvoid = in[1];
        if (op == 20) tbool = in[1];
        if (op == 22 && wc == 3 && in[2] == 32) tfloat = in[1];
        if (op == 23 && wc == 4 && tfloat && in[2] == tfloat && in[3] == 4) tv4 = in[1];
    }
    /* find the two builtins among the output variables */
    for (uint32_t id = 1; id < bound; id++) {
        const uint32_t* v = def[id];
        if (!v || (v[0] & 0xffff) != 59 || v[3] != 3) continue;
        const uint32_t* pt = v[1] < bound ? def[v[1]] : NULL;
        if (!pt) continue;
        FS_EACH(i) {
            const uint32_t* d = code + i;
            uint32_t op = d[0] & 0xffff, n = d[0] >> 16;
            if (op == 71 && n > 3 && d[1] == id && d[2] == 11) {
                if (d[3] == 10) vi = id;
                if (d[3] == 0) { pos = id; member = -1; }
            }
            if (op == 72 && n > 4 && d[1] == pt[3] && d[3] == 11 && d[4] == 0) {
                pos = id; member = (int)d[2];
            }
        }
    }
    if (!ep || !vi || !pos || !tvoid || !tv4) goto fail;
    uint32_t tint = def[def[vi][1]][3];
    uint32_t tfn = 0;
    for (uint32_t i = 1; i < bound; i++)
        if (def[i] && (def[i][0] & 0xffff) == 33 && (def[i][0] >> 16) == 3 && def[i][2] == tvoid) tfn = i;
    if (!tfn) goto fail;

    int add_bool = !tbool;
    if (add_bool) tbool = next++;
    uint32_t priv_ptr = next++, zero = next++, cwant = next++, two = next++, one = next++,
             away = next++, ptr_v4 = next++, cmember = next++, wrap = next++;

    fs_put(&b, code[0]); fs_put(&b, code[1]); fs_put(&b, 0); fs_put(&b, 0); fs_put(&b, 0);
    int declared = 0;
    for (size_t i = 5; i < len && (code[i] >> 16) && i + (code[i] >> 16) <= len; i += code[i] >> 16) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 17 && (in[1] == 57 || in[1] == 71 || in[1] == 5254)) continue;  /* capabilities */
        if (op == 10 && wc > 1 &&
            !strncmp((const char*)(in + 1), "SPV_EXT_shader_viewport_index_layer", (wc - 1) * 4)) continue;
        if (op == 15) {
            if (in != ep) continue;
            size_t s = b.n;
            fs_copy(&b, in);
            uint32_t k = 3;
            while (k < wc) { uint32_t w = in[k++];
                if (!(w & 0xff) || !(w & 0xff00) || !(w & 0xff0000) || !(w >> 24)) break; }
            size_t o = s + k;                          /* before 1.4: in/out only */
            for (; k < wc; k++)
                if ((in[k] != vi || code[1] >= 0x10400) && !b.bad) b.w[o++] = in[k];
            if (!b.bad) { b.n = o; b.w[s] = ((uint32_t)(o - s) << 16) | 15; b.w[s + 2] = wrap; }
            continue;
        }
        if (op == 16 || op == 331) {
            if (in[1] != ep[2]) continue;
            size_t s = b.n;
            fs_copy(&b, in);
            if (!b.bad) b.w[s + 1] = wrap;
            continue;
        }
        if (op == 71 && in[1] == vi) continue;
        if (op == 59 && in[2] == vi) continue;         /* redeclared below */
        if (op == 54 && !declared) {
            if (add_bool) FS(&b, 20, tbool);
            FS(&b, 32, priv_ptr, 6, tint);
            FS(&b, 43, tint, zero, 0);
            FS(&b, 59, priv_ptr, vi, 6, zero);         /* Private, starts at 0 */
            FS(&b, 43, tint, cwant, want);
            FS(&b, 43, tint, cmember, member < 0 ? 0u : (uint32_t)member);
            FS(&b, 43, tfloat, two, 0x40000000u);
            FS(&b, 43, tfloat, one, 0x3f800000u);
            FS(&b, 44, tv4, away, two, two, two, one);
            FS(&b, 32, ptr_v4, 3, tv4);
            declared = 1;
        }
        fs_copy(&b, in);
    }
    uint32_t val = next++, ne = next++, move = next++, end = next++;
    FS(&b, 54, tvoid, wrap, 0, tfn);
    FS(&b, 248, next++);
    FS(&b, 57, tvoid, next++, ep[2]);
    FS(&b, 61, tint, val, vi);
    FS(&b, 171, tbool, ne, val, cwant);                /* INotEqual */
    FS(&b, 247, end, 0);
    FS(&b, 250, ne, move, end);
    FS(&b, 248, move);
    if (member < 0) FS(&b, 62, pos, away);
    else {
        uint32_t p = next++;
        FS(&b, 65, ptr_v4, p, pos, cmember);
        FS(&b, 62, p, away);
    }
    FS(&b, 249, end);
    FS(&b, 248, end);
    fs_put(&b, (1u << 16) | 253);
    fs_put(&b, (1u << 16) | 56);
    if (b.bad || !declared) goto fail;
    b.w[3] = next;
    *out_len = b.n;
    free(def);
    return b.w;
fail:
    free(def); free(b.w);
    return NULL;
}
#endif
