/* gl_es_fwd.inc - on ES contexts, send calls to our libGLESv2.so.2, which holds the
 * emulations that are compiled out of libGL (norm16, OES/EXT_texture_view, BCn, blend/clip hooks).
 * On by default, GLX_ES_EMU=0 turns it off. libGLESv2 must be linked with -Wl,-Bsymbolic-functions. */
static void* (*es_hook)(const char*);
static void* es_lib;

static void es_fwd_load(void) {
    char path[4096];
    Dl_info di;
    const char* slash;
    if (!dladdr((void*)&es_fwd_load, &di) || !di.dli_fname || !(slash = strrchr(di.dli_fname, '/'))) return;
    snprintf(path, sizeof path, "%.*s/libGLESv2.so.2", (int)(slash - di.dli_fname), di.dli_fname);
    es_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (es_lib) es_hook = (void* (*)(const char*))dlsym(es_lib, "shim_gles_get_hook");
    if (!es_hook) fprintf(stderr, "[glx] ES emulation: cannot use %s\n", path);
}

/* libGLESv2 loaded and not disabled (any context type) */
static int es_lib_ok(void) {
    static int en = -1;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (en < 0) { const char* e = getenv("GLX_ES_EMU"); en = !e || atoi(e) != 0; }
    if (!en) return 0;
    pthread_once(&once, es_fwd_load);
    return es_hook != NULL;
}

static int es_fwd_on(void) {
    return T_glx.ctx && T_glx.ctx->es_native && T_glx.ctx->ver >= 2 && es_lib_ok();
}

/* implementation from libGLESv2, or NULL. 'self' guards against symbol interposition loops. */
static void* es_fwd(const char* name, void* self) {
    if (!es_fwd_on()) return NULL;
    void* p = es_hook(name);
    return p == self ? NULL : p;
}

#define ES_FWD_V(fn, T, args) do { __typeof__(T) p_ = (__typeof__(T))es_fwd(#fn, (void*)fn); if (p_) { p_ args; return; } } while (0)
#define ES_FWD_R(fn, T, args) do { __typeof__(T) p_ = (__typeof__(T))es_fwd(#fn, (void*)fn); if (p_) return p_ args; } while (0)

/* ---- norm16 on desktop contexts ----
 * The driver rejects R16/RG16/RGB16/RGBA16(_SNORM); libGLESv2 already emulates them. */
static int dn16_ifmt(unsigned f) {
    return f == 0x822A || f == 0x822C || f == 0x8054 || f == 0x805B || (f >= 0x8F98 && f <= 0x8F9B);
}
/* implementation in libGLESv2 for a desktop context, or NULL */
static void* dn16_fn(const char* name, void* self) {
    if (!T_glx.ctx || T_glx.ctx->es_native || !es_lib_ok()) return NULL;
    void* p = es_hook(name);
    return p == self ? NULL : p;
}
