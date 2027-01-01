/* gl_zf_desktop.inc - EXT_multi_draw_arrays, EXT_debug_marker, EXT_debug_label on desktop GL.
 * Native extension: calls go to the driver and the name is not added twice.
 * Otherwise: emulated (multi draw via our core path, debug via KHR_debug). */

GLC void glMultiDrawArrays(unsigned mode, const int* first, const int* count, int n);
GLC void glMultiDrawElements(unsigned mode, const int* count, unsigned type, const void* const* idx, int n);

static const char* const zfd_ext[] = { "GL_EXT_multi_draw_arrays", "GL_EXT_debug_marker", "GL_EXT_debug_label" };
#define ZFD_MARKER 1
#define ZFD_LABEL  2
#define ZFD_N      3

static int zfd_native(int which) {
    static int cache[ZFD_N];                      /* 0 = unknown, 1 = no, 2 = yes */
    if (!cache[which]) {
        int n = 0;
        RP(glGetIntegerv, F_geti)(0x821D, &n);
        if (n <= 0) return 0;                     /* no context yet: do not cache */
        int found = 1;
        for (int i = 0; i < n && found == 1; i++) {
            const char* s = (const char*)RP(glGetStringi, F_gstri)(0x1F03, (unsigned)i);
            if (s && !strcmp(s, zfd_ext[which])) found = 2;
        }
        cache[which] = found;
    }
    return cache[which] == 2;
}

/* core name first, then the KHR_debug name used by ES < 3.2 */
static void* zfd_proc(const char* core, const char* khr) {
    void* p = (void*)eglGetProcAddress(core);
    return p ? p : (void*)eglGetProcAddress(khr);
}

/* Emulation is possible only if the driver has the KHR_debug entry point. */
static int zfd_can(int which) {
    if (which == ZFD_MARKER) return zfd_proc("glPushDebugGroup", "glPushDebugGroupKHR") != NULL;
    if (which == ZFD_LABEL)  return zfd_proc("glObjectLabel", "glObjectLabelKHR") != NULL;
    return 1;
}

/* Desktop contexts also list everything libGLESv2 adds on top of the driver, so a new GLES
 * extension shows up here without a second edit. */
#define ZFX_MAX 64
static const char* zfx_name(int n);

/* n-th name we add (missing natively and emulatable), or NULL */
static const char* zfd_name(int n) {
    for (int i = 0; i < ZFD_N; i++)
        if (!zfd_native(i) && zfd_can(i) && n-- == 0) return zfd_ext[i];
    return zfx_name(n);
}
static int zfd_count(void) { int n = 0; while (zfd_name(n)) n++; return n; }

#define ZFD_NATIVE(which, fn) ((zfd_native(which)) ? (void*)eglGetProcAddress(fn) : NULL)

GLC void glMultiDrawArraysEXT(unsigned mode, const int* first, const int* count, int n) {
    void* p = ZFD_NATIVE(0, "glMultiDrawArraysEXT");
    if (p) ((void (*)(unsigned, const int*, const int*, int))p)(mode, first, count, n);
    else glMultiDrawArrays(mode, first, count, n);
}
GLC void glMultiDrawElementsEXT(unsigned mode, const int* count, unsigned type, const void* const* idx, int n) {
    void* p = ZFD_NATIVE(0, "glMultiDrawElementsEXT");
    if (p) ((void (*)(unsigned, const int*, unsigned, const void* const*, int))p)(mode, count, type, idx, n);
    else glMultiDrawElements(mode, count, type, idx, n);
}

/* EXT_debug_marker: length 0 means NUL-terminated */
GLC void glPushGroupMarkerEXT(int len, const char* m) {
    void* p = ZFD_NATIVE(ZFD_MARKER, "glPushGroupMarkerEXT");
    if (p) { ((void (*)(int, const char*))p)(len, m); return; }
    p = zfd_proc("glPushDebugGroup", "glPushDebugGroupKHR");
    if (p) ((void (*)(unsigned, unsigned, int, const char*))p)(0x824A /* SOURCE_APPLICATION */, 0, len ? len : -1, m ? m : "");
}
GLC void glPopGroupMarkerEXT(void) {
    void* p = ZFD_NATIVE(ZFD_MARKER, "glPopGroupMarkerEXT");
    if (!p) p = zfd_proc("glPopDebugGroup", "glPopDebugGroupKHR");
    if (p) ((void (*)(void))p)();
}
GLC void glInsertEventMarkerEXT(int len, const char* m) {
    void* p = ZFD_NATIVE(ZFD_MARKER, "glInsertEventMarkerEXT");
    if (p) { ((void (*)(int, const char*))p)(len, m); return; }
    p = zfd_proc("glDebugMessageInsert", "glDebugMessageInsertKHR");
    if (p) ((void (*)(unsigned, unsigned, unsigned, unsigned, int, const char*))p)(
        0x824A, 0x8268 /* TYPE_MARKER */, 0, 0x826B /* SEVERITY_NOTIFICATION */, len ? len : -1, m ? m : "");
}

/* EXT_debug_label object types -> KHR_debug identifiers (others are identical) */
static unsigned zfd_type(unsigned t) {
    switch (t) {
    case 0x9151: return 0x82E0;   /* buffer */
    case 0x8B48: return 0x82E1;   /* shader */
    case 0x8B40: return 0x82E2;   /* program */
    case 0x9153: return 0x82E3;   /* query */
    case 0x8A4F: return 0x82E4;   /* program pipeline */
    case 0x9154: return 0x8074;   /* vertex array */
    default:     return t;
    }
}
GLC void glLabelObjectEXT(unsigned type, unsigned obj, int len, const char* label) {
    void* p = ZFD_NATIVE(ZFD_LABEL, "glLabelObjectEXT");
    if (p) { ((void (*)(unsigned, unsigned, int, const char*))p)(type, obj, len, label); return; }
    p = zfd_proc("glObjectLabel", "glObjectLabelKHR");
    if (p) ((void (*)(unsigned, unsigned, int, const char*))p)(zfd_type(type), obj, len ? len : -1, label);
}
GLC void glGetObjectLabelEXT(unsigned type, unsigned obj, int size, int* len, char* label) {
    void* p = ZFD_NATIVE(ZFD_LABEL, "glGetObjectLabelEXT");
    if (!p) { type = zfd_type(type); p = zfd_proc("glGetObjectLabel", "glGetObjectLabelKHR"); }
    if (p) ((void (*)(unsigned, unsigned, int, int*, char*))p)(type, obj, size, len, label);
}

/* ---- zf_impl extensions on GLX ES contexts ----
 * libGLESv2_shim.c compiles its injection out under GLX_SHIM_BUILD, so libGL adds them here. */
extern const char* const zf_extensions[];
void* zf_get_proc(const char* name);

static int zfes_has(const char* name) {
    int n = 0;
    RP(glGetIntegerv, F_geti)(0x821D, &n);
    for (int i = 0; i < n; i++) {
        const char* s = (const char*)RP(glGetStringi, F_gstri)(0x1F03, (unsigned)i);
        if (s && !strcmp(s, name)) return 1;
    }
    return 0;
}
/* current context is a real ES context, 3.1 or newer (zf_impl needs it) */
static int zfes_on(void) {
    if (!T_glx.ctx || !T_glx.ctx->es_native) return 0;
    const char* v = (const char*)RP(glGetString, F_gstr)(0x1F02);
    int maj = 0, min = 0;
    if (!v || sscanf(v, "OpenGL ES %d.%d", &maj, &min) != 2) return 0;
    return maj > 3 || (maj == 3 && min >= 1);
}
/* n-th name we add (driver lacks it), or NULL */
static const char* zfes_name(int n) {
    if (!zfes_on()) return NULL;
    for (int i = 0; zf_extensions[i]; i++)
        if (!ext_hidden(zf_extensions[i]) && !zfes_has(zf_extensions[i]) && n-- == 0) return zf_extensions[i];
    return NULL;
}
static int zfes_count(void) { int n = 0; while (zfes_name(n)) n++; return n; }

/* extension that owns an entry point of zf_impl; order matters */
static const char* zfes_owner(const char* fn) {
    if (strstr(fn, "BaseInstance"))    return "GL_EXT_base_instance";
    if (strstr(fn, "MultiDraw"))       return strstr(fn, "Indirect") ? "GL_EXT_multi_draw_indirect" : "GL_EXT_multi_draw_arrays";
    if (strstr(fn, "Instanced") || strstr(fn, "AttribDivisor")) return "GL_EXT_instanced_arrays";
    if (strstr(fn, "MapBuffer"))       return "GL_EXT_map_buffer_range";
    if (strstr(fn, "DrawBuffers"))     return "GL_EXT_draw_buffers";
    if (strstr(fn, "ClearTex"))        return "GL_EXT_clear_texture";
    if (strstr(fn, "Marker"))          return "GL_EXT_debug_marker";
    if (strstr(fn, "Label"))           return "GL_EXT_debug_label";
    return "GL_EXT_separate_shader_objects";
}
/* our implementation, only if the current ES context lacks the extension natively */
static void* zfes_proc(const char* name) {
    if (!T_glx.ctx || (T_glx.ctx->es_native && !zfes_on())) return NULL;
    void* p = zf_get_proc(name);
    return (p && !zfes_has(zfes_owner(name))) ? p : NULL;
}

static int zfx_known(const char* s) {
    for (int i = 0; i < ZFD_N; i++) if (!strcmp(s, zfd_ext[i])) return 1;
    for (int i = 0; i < EMU_N3; i++) if (!strcmp(s, emu_arb3[i])) return 1;
    return zfes_has(s);                           /* already in the driver list */
}
static const char* zfx_name(int n) {
    static const char* tab[ZFX_MAX];
    static int count = -1;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (!T_glx.ctx || T_glx.ctx->es_native || !es_lib_ok()) return NULL;
    pthread_mutex_lock(&mu);
    if (count < 0) {
        void (*geti)(unsigned, int*) = (void (*)(unsigned, int*))es_hook("glGetIntegerv");
        const unsigned char* (*gets)(unsigned, unsigned) =
            (const unsigned char* (*)(unsigned, unsigned))es_hook("glGetStringi");
        int total = 0;
        if (geti && gets) geti(0x821D, &total);
        if (total > 0) {                          /* 0 = no context yet: retry later */
            count = 0;
            for (int i = 0; i < total && count < ZFX_MAX; i++) {
                const char* s = (const char*)gets(0x1F03, (unsigned)i);
                if (s && !zfx_known(s)) tab[count++] = strdup(s);
            }
        }
    }
    const char* r = (n >= 0 && n < count) ? tab[n] : NULL;
    pthread_mutex_unlock(&mu);
    return r;
}
