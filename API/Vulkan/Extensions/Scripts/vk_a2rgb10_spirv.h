/* Vertex shader rewrite: inputs at the given locations are read as vec4, R and B
 * swapped, then stored into the original variable (now Private). Pure C. */
#ifndef WSI_VK_A2RGB10_SPIRV_H
#define WSI_VK_A2RGB10_SPIRV_H
#include "vk_fill_spirv.h"
#define AF_MAX 32

/* Returns the new module (caller frees). NULL with *err = 0: the shader reads none of
 * the locations; *err = 1: it uses a construct that is not handled. */
static uint32_t* wsi_af_rewrite(const uint32_t* code, size_t len, const char* entry,
                                uint32_t locs, size_t* out_len, int* err) {
    *err = 1;
    if (len < 5 || code[0] != 0x07230203) return NULL;
    uint32_t bound = code[3], next = bound;
    if (!bound || bound > (1u << 22)) return NULL;
    const uint32_t** def = calloc(bound, sizeof *def);
    if (!def) return NULL;

    struct { uint32_t id, type, comps, neu, ptr_in, ptr_priv; } v[AF_MAX];
    uint32_t nv = 0, tfloat = 0, tvec4 = 0;
    const uint32_t* ep = NULL;
    int aggregate = 0, fail = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == 15 && wc > 3 && in[1] == 0 &&
            !strncmp((const char*)(in + 3), entry, (wc - 3) * 4)) ep = in;
        if (op == 22 && wc == 3 && in[2] == 32) { tfloat = in[1]; if (in[1] < bound) def[in[1]] = in; }
        if ((op == 23 || op == 32) && wc == 4 && in[1] < bound) def[in[1]] = in;
    }
    if (ep) {
        size_t k = 3, wc = ep[0] >> 16;
        while (k < wc) {
            uint32_t x = ep[k++];
            if (!(x & 0xff) || !(x & 0xff00) || !(x & 0xff0000) || !(x >> 24)) break;
        }
        for (; k < wc; k++) {
            uint32_t id = ep[k], ptr = 0, loc = ~0u, component = 0;
            FS_EACH(i) {
                const uint32_t* in = code + i;
                uint32_t op = in[0] & 0xffff, n = in[0] >> 16;
                if (op == 59 && n >= 4 && in[2] == id && in[3] == 1) ptr = in[1];
                if (op == 71 && n == 4 && in[1] == id && in[2] == 30) loc = in[3];
                if (op == 71 && n == 4 && in[1] == id && in[2] == 31) component = 1;
            }
            if (!ptr || ptr >= bound || !def[ptr] || loc >= 32) continue;
            uint32_t t = def[ptr][3], comps = 0;
            if (t == tfloat) comps = 1;
            else if (t < bound && def[t] && (def[t][0] & 0xffff) == 23 && def[t][2] == tfloat)
                comps = def[t][3];
            if (!comps) { aggregate = 1; continue; }
            if (!(locs & (1u << loc))) continue;
            if (component || nv == AF_MAX) { fail = 1; break; }
            v[nv].id = id; v[nv].type = t; v[nv].comps = comps; nv++;
        }
    }
    if (!ep || fail || !nv) {
        *err = !ep || fail || aggregate;   /* a matrix or array may cover the location */
        free(def);
        return NULL;
    }

    fs_buf types = {0}, b = {0};
    FS_EACH(i) {
        const uint32_t* in = code + i;
        if ((in[0] & 0xffff) == 23 && (in[0] >> 16) == 4 && in[2] == tfloat && in[3] == 4) tvec4 = in[1];
    }
    if (!tvec4) { tvec4 = next++; FS(&types, 23, tvec4, tfloat, 4); }
    uint32_t ptr_vec4 = next++;
    FS(&types, 32, ptr_vec4, 1, tvec4);
    for (uint32_t k = 0; k < nv; k++) {
        v[k].neu = next++; v[k].ptr_priv = next++; v[k].ptr_in = ptr_vec4;
        FS(&types, 32, v[k].ptr_priv, 6, v[k].type);
    }
#define AF_VAR(x) ({ int r_ = -1; for (uint32_t k_ = 0; k_ < nv; k_++) if (v[k_].id == (x)) r_ = (int)k_; r_; })

    for (int i = 0; i < 5; i++) fs_put(&b, code[i]);
    int seen_func = 0, in_entry = 0, pending = 0, done = 0;
    FS_EACH(i) {
        const uint32_t* in = code + i;
        uint32_t op = in[0] & 0xffff, wc = in[0] >> 16;
        if (pending && op != 59 && op != 8 && op != 317) {   /* after the OpVariables */
            for (uint32_t k = 0; k < nv; k++) {
                uint32_t val = next++, sw = next++;
                FS(&b, 61, tvec4, val, v[k].neu);
                FS(&b, 79, tvec4, sw, val, val, 2, 1, 0, 3);
                uint32_t res = sw;
                if (v[k].comps == 1) { res = next++; FS(&b, 81, v[k].type, res, sw, 0); }
                else if (v[k].comps == 2) { res = next++; FS(&b, 79, v[k].type, res, sw, sw, 0, 1); }
                else if (v[k].comps == 3) { res = next++; FS(&b, 79, v[k].type, res, sw, sw, 0, 1, 2); }
                FS(&b, 62, v[k].id, res);
            }
            pending = 0; done = 1;
        }
        if (op == 15) {                                     /* entry points */
            size_t first = b.n;
            fs_put(&b, 0);                 /* header, patched below */
            int ours = in == ep;
            size_t k = 3;
            while (k < wc) {
                uint32_t x = in[k++];
                if (!(x & 0xff) || !(x & 0xff00) || !(x & 0xff0000) || !(x >> 24)) break;
            }
            for (size_t j = 1; j < k; j++) fs_put(&b, in[j]);
            for (size_t j = k; j < wc; j++) {
                int n = AF_VAR(in[j]);
                if (n >= 0 && !ours) fail = 1;
                if (n < 0 || code[1] >= 0x10400) fs_put(&b, in[j]);
                if (n >= 0) fs_put(&b, v[n].neu);
            }
            if (!b.bad) b.w[first] = (uint32_t)((b.n - first) << 16) | 15;
            continue;
        }
        if (op == 71 && wc == 4 && in[2] == 30 && AF_VAR(in[1]) >= 0) {
            FS(&b, 71, v[AF_VAR(in[1])].neu, 30, in[3]);
            continue;
        }
        if (op == 59 && wc >= 4 && !seen_func && AF_VAR(in[2]) >= 0) continue;   /* moved */
        if (op == 54) {
            if (!seen_func) {
                for (size_t k = 0; k < types.n; k++) fs_put(&b, types.w[k]);
                for (uint32_t k = 0; k < nv; k++) {
                    FS(&b, 59, v[k].ptr_priv, v[k].id, 6);
                    FS(&b, 59, v[k].ptr_in, v[k].neu, 1);
                }
                seen_func = 1;
            }
            in_entry = in[2] == ep[2];
        }
        if (op == 57)                                       /* pointer passed to a call */
            for (uint32_t j = 4; j < wc; j++) if (AF_VAR(in[j]) >= 0) fail = 1;
        if ((op == 65 || op == 66) && wc > 3 && AF_VAR(in[3]) >= 0) {
            if (in[1] >= bound || !def[in[1]]) { fail = 1; continue; }
            uint32_t pt = next++;
            /* declare the Private pointer type right before the first function */
            size_t at = 0;
            for (size_t j = 5; !b.bad && j < b.n && (b.w[j] >> 16); j += b.w[j] >> 16)
                if ((b.w[j] & 0xffff) == 54) { at = j; break; }
            uint32_t ins[4] = { (4u << 16) | 32, pt, 6, def[in[1]][3] };
            for (int j = 0; j < 4; j++) fs_put(&b, 0);
            if (b.bad || !at) { fail = 1; continue; }
            memmove(b.w + at + 4, b.w + at, (b.n - 4 - at) * 4);
            memcpy(b.w + at, ins, sizeof ins);
            size_t here = b.n;
            fs_copy(&b, in);
            if (!b.bad) b.w[here + 1] = pt;
            continue;
        }
        fs_copy(&b, in);
        if (op == 248 && in_entry && !done) pending = 1;    /* first OpLabel */
    }
#undef AF_VAR
    fail |= b.bad || types.bad || !done;
    free(types.w);
    free(def);
    if (fail) { free(b.w); return NULL; }
    b.w[3] = next;
    *out_len = b.n;
    *err = 0;
    return b.w;
}
#endif
