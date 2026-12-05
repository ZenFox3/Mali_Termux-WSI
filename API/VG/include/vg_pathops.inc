/* Path queries and edits: length, point along path, modify, transform, interpolate, bounds.
 * Included by libOpenVG_shim.c. */

static int seg_range_ok(const SHPath *p, int start, int num){ return start >= 0 && num > 0 && start + num <= p->nseg; }

typedef struct { float ax, ay, bx, by, len; } Edge;

/* edges of the flattened path produced by segments [start, start+num) */
static int collect_edges(const Flat *f, int start, int num, Edge **out){
    int cap = 0, n = 0; Edge *e = NULL;
    for(int c = 0; c < f->nc; c++){
        for(int i = f->st[c] + 1; i < f->st[c] + f->cnt[c]; i++){
            if(f->sg[i] < start || f->sg[i] >= start + num) continue;
            if(n == cap){ cap = cap ? cap * 2 : 64; Edge *t = realloc(e, cap * sizeof *e); if(!t){ free(e); return -1; } e = t; }
            const float *a = f->pts.p + (i-1)*2, *b = f->pts.p + i*2;
            e[n].ax = a[0]; e[n].ay = a[1]; e[n].bx = b[0]; e[n].by = b[1];
            e[n].len = hypotf(b[0]-a[0], b[1]-a[1]); n++;
        }
    }
    *out = e; return n;
}

static int path_edges(const SHPath *p, int start, int num, Edge **e, Flat *f){
    memset(f, 0, sizeof *f); f->track = 1;
    flatten(p, 16.f, f);
    if(f->oom){ fl_free(f); return -1; }
    return collect_edges(f, start, num, e);
}

SHAPI VGfloat vgPathLength(VGPath h, VGint start, VGint num){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return -1; }
    if(!seg_range_ok(p, start, num)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return -1; }
    Flat f; Edge *e = NULL; int n = path_edges(p, start, num, &e, &f);
    if(n < 0){ seterr(VG_OUT_OF_MEMORY_ERROR); return -1; }
    double total = 0; for(int i = 0; i < n; i++) total += e[i].len;
    free(e); fl_free(&f);
    return (VGfloat)total;
}

SHAPI void vgPointAlongPath(VGPath h, VGint start, VGint num, VGfloat dist,
                            VGfloat *x, VGfloat *y, VGfloat *tx, VGfloat *ty){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!seg_range_ok(p, start, num)){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    Flat f; Edge *e = NULL; int n = path_edges(p, start, num, &e, &f);
    if(n < 0){ seterr(VG_OUT_OF_MEMORY_ERROR); return; }
    float px = 0, py = 0, dx = 0, dy = 0;
    if(n == 0){                                    /* no edges: report the first point of the range */
        for(int i = 0; i < f.pts.n / 2; i++) if(f.sg[i] >= start && f.sg[i] < start + num){ px = f.pts.p[i*2]; py = f.pts.p[i*2+1]; break; }
    } else {
        double total = 0; for(int i = 0; i < n; i++) total += e[i].len;
        if(dist < 0) dist = 0;
        if(dist > total) dist = (float)total;
        int k = 0; double acc = 0;
        while(k < n - 1 && acc + e[k].len < dist){ acc += e[k].len; k++; }
        float t = e[k].len > 0 ? (float)((dist - acc) / e[k].len) : 0.f;
        if(t > 1) t = 1;
        px = e[k].ax + (e[k].bx - e[k].ax) * t; py = e[k].ay + (e[k].by - e[k].ay) * t;
        int d = k;                                   /* tangent: nearest edge with length */
        while(d < n - 1 && e[d].len <= 0) d++;
        while(d > 0 && e[d].len <= 0) d--;
        if(e[d].len > 0){ dx = (e[d].bx - e[d].ax) / e[d].len; dy = (e[d].by - e[d].ay) / e[d].len; }
    }
    free(e); fl_free(&f);
    if(x) *x = px;
    if(y) *y = py;
    if(tx) *tx = dx;
    if(ty) *ty = dy;
}

SHAPI void vgModifyPathCoords(VGPath h, VGint start, VGint num, const void *data){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!seg_range_ok(p, start, num) || !data){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    int off = 0;
    for(int i = 0; i < start; i++) off += seg_np(p->seg[i] & 0x1E);
    int k = 0;
    for(int i = start; i < start + num; i++){
        int np = seg_np(p->seg[i] & 0x1E);
        for(int j = 0; j < np; j++) p->data[off++] = p->scale * rdc(data, p->datatype, k++) + p->bias;
    }
}

/* ---- transform: every segment becomes absolute; arcs become cubics ---- */
static void xf(const VGfloat *M, float x, float y, float *ox, float *oy){
    *ox = M[0]*x + M[3]*y + M[6]; *oy = M[1]*x + M[4]*y + M[7];
}
static int emit_xf(SHPath *d, int cmd, const VGfloat *M, const float *pts, int npts){
    float v[6];
    for(int i = 0; i < npts; i++) xf(M, pts[i*2], pts[i*2+1], &v[i*2], &v[i*2+1]);
    return push(d, (VGubyte)(cmd | VG_ABSOLUTE), npts * 2, v);
}
static int emit_arc_cubics(SHPath *d, const VGfloat *M, float x0, float y0, float rx, float ry, float rot,
                           float x, float y, int large, int sweep){
    ArcP a;
    if(!arc_center(x0, y0, rx, ry, rot, x, y, large, sweep, &a)){ float p[2] = { x, y }; return emit_xf(d, VG_LINE_TO, M, p, 1); }
    int n = (int)ceilf(fabsf(a.dt) / (PI_F / 2) - 1e-4f); if(n < 1) n = 1;
    for(int i = 0; i < n; i++){
        float t0 = a.t1 + a.dt * i / n, t1 = a.t1 + a.dt * (i + 1) / n;
        float al = 4.f / 3.f * tanf((t1 - t0) / 4.f);
        float e[8] = { a.rx*cosf(t0), a.ry*sinf(t0),
                       a.rx*cosf(t0) - al*a.rx*sinf(t0), a.ry*sinf(t0) + al*a.ry*cosf(t0),
                       a.rx*cosf(t1) + al*a.rx*sinf(t1), a.ry*sinf(t1) - al*a.ry*cosf(t1),
                       a.rx*cosf(t1), a.ry*sinf(t1) };
        float w[6];
        for(int k = 0; k < 3; k++){                 /* ellipse space -> user space (control 1, 2, end) */
            float ex = e[(k+1)*2], ey = e[(k+1)*2+1];
            w[k*2] = a.c*ex - a.s*ey + a.cx; w[k*2+1] = a.s*ex + a.c*ey + a.cy;
        }
        if(!emit_xf(d, VG_CUBIC_TO, M, w, 3)) return 0;
    }
    return 1;
}

static int path_transform_into(SHPath *out, const SHPath *src, const VGfloat *M){
    const float *d = src->data;
    float cx = 0, cy = 0, sx = 0, sy = 0, lx = 0, ly = 0; int prev = 0;
    for(int i = 0; i < src->nseg; i++){
        int cmd = src->seg[i] & 0x1E, rel = src->seg[i] & 1;
        float ox = rel ? cx : 0, oy = rel ? cy : 0, p[6]; int ok = 1;
        switch(cmd){
        case VG_CLOSE_PATH: ok = push(out, VG_CLOSE_PATH | VG_ABSOLUTE, 0, NULL); cx = sx; cy = sy; prev = 0; break;
        case VG_MOVE_TO: cx = sx = ox + d[0]; cy = sy = oy + d[1]; d += 2; p[0] = cx; p[1] = cy; ok = emit_xf(out, VG_MOVE_TO, M, p, 1); prev = 0; break;
        case VG_LINE_TO: cx = ox + d[0]; cy = oy + d[1]; d += 2; p[0] = cx; p[1] = cy; ok = emit_xf(out, VG_LINE_TO, M, p, 1); prev = 0; break;
        case VG_HLINE_TO: cx = ox + d[0]; d += 1; p[0] = cx; p[1] = cy; ok = emit_xf(out, VG_LINE_TO, M, p, 1); prev = 0; break;
        case VG_VLINE_TO: cy = oy + d[0]; d += 1; p[0] = cx; p[1] = cy; ok = emit_xf(out, VG_LINE_TO, M, p, 1); prev = 0; break;
        case VG_QUAD_TO: p[0] = ox + d[0]; p[1] = oy + d[1]; p[2] = ox + d[2]; p[3] = oy + d[3]; d += 4;
            ok = emit_xf(out, VG_QUAD_TO, M, p, 2); lx = p[0]; ly = p[1]; cx = p[2]; cy = p[3]; prev = 1; break;
        case VG_SQUAD_TO: p[0] = prev == 1 ? 2*cx - lx : cx; p[1] = prev == 1 ? 2*cy - ly : cy; p[2] = ox + d[0]; p[3] = oy + d[1]; d += 2;
            ok = emit_xf(out, VG_QUAD_TO, M, p, 2); lx = p[0]; ly = p[1]; cx = p[2]; cy = p[3]; prev = 1; break;
        case VG_CUBIC_TO: p[0] = ox + d[0]; p[1] = oy + d[1]; p[2] = ox + d[2]; p[3] = oy + d[3]; p[4] = ox + d[4]; p[5] = oy + d[5]; d += 6;
            ok = emit_xf(out, VG_CUBIC_TO, M, p, 3); lx = p[2]; ly = p[3]; cx = p[4]; cy = p[5]; prev = 2; break;
        case VG_SCUBIC_TO: p[0] = prev == 2 ? 2*cx - lx : cx; p[1] = prev == 2 ? 2*cy - ly : cy;
            p[2] = ox + d[0]; p[3] = oy + d[1]; p[4] = ox + d[2]; p[5] = oy + d[3]; d += 4;
            ok = emit_xf(out, VG_CUBIC_TO, M, p, 3); lx = p[2]; ly = p[3]; cx = p[4]; cy = p[5]; prev = 2; break;
        default: {                                                  /* the four arcs */
            float x = ox + d[3], y = oy + d[4];
            int large = (cmd == VG_LCCWARC_TO || cmd == VG_LCWARC_TO), ccw = (cmd == VG_SCCWARC_TO || cmd == VG_LCCWARC_TO);
            ok = emit_arc_cubics(out, M, cx, cy, d[0], d[1], d[2], x, y, large, ccw);
            d += 5; cx = x; cy = y; prev = 0; break; }
        }
        if(!ok) return 0;
    }
    return 1;
}

SHAPI void vgTransformPath(VGPath dh, VGPath sh){
    SHPath *d = h_get(dh, K_PATH), *s = h_get(sh, K_PATH);
    if(!d || !s){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!C) return;
    SHPath tmp; memset(&tmp, 0, sizeof tmp);
    int ok = path_transform_into(&tmp, s, C->m[0]);
    const float *v = tmp.data;
    for(int i = 0; ok && i < tmp.nseg; i++){
        int np = seg_np(tmp.seg[i] & 0x1E);
        ok = push(d, tmp.seg[i], np, v); v += np;
    }
    free(tmp.seg); free(tmp.data);
    if(!ok) seterr(VG_OUT_OF_MEMORY_ERROR);
}

static int seg_compat(VGubyte a, VGubyte b){
    int ca = a & 0x1E, cb = b & 0x1E;
    int arc_a = ca >= VG_SCCWARC_TO && ca <= VG_LCWARC_TO, arc_b = cb >= VG_SCCWARC_TO && cb <= VG_LCWARC_TO;
    if(arc_a && arc_b) return (a & 1) == (b & 1);
    return a == b;
}
/* dst is replaced by (1-amount)*start + amount*end; returns VG_FALSE when the paths are not compatible */
SHAPI VGboolean vgInterpolatePath(VGPath dh, VGPath sh, VGPath eh, VGfloat amount){
    SHPath *d = h_get(dh, K_PATH), *s = h_get(sh, K_PATH), *e = h_get(eh, K_PATH);
    if(!d || !s || !e){ seterr(VG_BAD_HANDLE_ERROR); return VG_FALSE; }
    if(s->nseg != e->nseg || s->ndata != e->ndata) return VG_FALSE;
    for(int i = 0; i < s->nseg; i++) if(!seg_compat(s->seg[i], e->seg[i])) return VG_FALSE;
    SHPath tmp; memset(&tmp, 0, sizeof tmp);
    const float *a = s->data, *b = e->data; int ok = 1;
    for(int i = 0; ok && i < s->nseg; i++){
        int np = seg_np(s->seg[i] & 0x1E); float v[6];
        for(int j = 0; j < np; j++) v[j] = a[j] + (b[j] - a[j]) * amount;
        ok = push(&tmp, s->seg[i], np, v); a += np; b += np;
    }
    if(!ok){ free(tmp.seg); free(tmp.data); seterr(VG_OUT_OF_MEMORY_ERROR); return VG_FALSE; }
    free(d->seg); free(d->data);
    d->seg = tmp.seg; d->data = tmp.data; d->nseg = tmp.nseg; d->ndata = tmp.ndata; d->sc = tmp.sc; d->dc = tmp.dc;
    return VG_TRUE;
}

SHAPI void vgPathTransformedBounds(VGPath h, VGfloat *minx, VGfloat *miny, VGfloat *w, VGfloat *hh){
    SHPath *p = h_get(h, K_PATH);
    if(!p){ seterr(VG_BAD_HANDLE_ERROR); return; }
    if(!minx || !miny || !w || !hh){ seterr(VG_ILLEGAL_ARGUMENT_ERROR); return; }
    if(!C) return;
    Flat f; memset(&f, 0, sizeof f);
    flatten(p, 8.f * mat_scale(C->m[0]), &f);
    if(!f.pts.n){ *minx = *miny = 0; *w = *hh = -1; fl_free(&f); return; }
    float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
    for(int i = 0; i < f.pts.n; i += 2){
        float x, y; xf(C->m[0], f.pts.p[i], f.pts.p[i+1], &x, &y);
        if(x < x0) x0 = x;
        if(x > x1) x1 = x;
        if(y < y0) y0 = y;
        if(y > y1) y1 = y;
    }
    *minx = x0; *miny = y0; *w = x1 - x0; *hh = y1 - y0;
    fl_free(&f);
}
