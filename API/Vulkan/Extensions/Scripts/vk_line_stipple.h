/* smoothLines and the three stippled*Lines of VK_EXT_line_rasterization for drivers without
 * them. Stippled lines stay native; a geometry shader and a fragment test are added. Smooth
 * lines are widened into a quad, and coverage goes into the alpha of location 0.
 * VK_EMU_STIPPLE=0 turns it off, VK_EMU_LINE_DUMP=prefix writes the generated shaders.
 * Not covered (drawn solid): pipelines with geometry or tessellation shaders or without a
 * fragment shader, dynamic line stipple, triangles with polygonMode LINE.
 * Differences from hardware: the pattern restarts at every segment of a line strip; smooth
 * lines are not clipped against w<=0, ignore dynamic line width, and get their quad size
 * from a static viewport or assume one at least 128 pixels wide and high. */
#ifndef WSI_VK_LINE_STIPPLE_H
#define WSI_VK_LINE_STIPPLE_H
#include "vk_line_spirv.h"

static int wsi_ln_on;
typedef struct ln_mod { VkShaderModule h; uint32_t* code; size_t len; struct ln_mod* next; } ln_mod;
static ln_mod* ln_mods;
static pthread_mutex_t ln_mu = PTHREAD_MUTEX_INITIALIZER;

static int wsi_ln_can(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_STIPPLE");
    if (off && off[0] == '0') return 0;
    PFN_vkGetPhysicalDeviceFeatures get = (PFN_vkGetPhysicalDeviceFeatures)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures");
    PFN_vkGetPhysicalDeviceFeatures2 get2 = (PFN_vkGetPhysicalDeviceFeatures2)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures2");
    if (!get || !get2) return 0;
    VkPhysicalDeviceLineRasterizationFeaturesEXT l = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &l };
    get2(pd, &f);
    return f.features.geometryShader && l.rectangularLines && l.bresenhamLines &&
           !l.smoothLines && !l.stippledRectangularLines && !l.stippledBresenhamLines &&
           !l.stippledSmoothLines;
}

static void wsi_ln_features(VkPhysicalDevice pd, void* pNext) {
    if (!wsi_ln_can(pd)) return;
    for (VkBaseOutStructure* p = pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT) {
            VkPhysicalDeviceLineRasterizationFeaturesEXT* l = (void*)p;
            l->smoothLines = l->stippledSmoothLines = VK_TRUE;
            l->stippledRectangularLines = l->stippledBresenhamLines = VK_TRUE;
        }
}

/* hide the emulated bits from the driver, and add geometryShader to the core features */
static int wsi_ln_device(VkPhysicalDevice pd, const void* pNext) {
    for (const VkBaseInStructure* p = pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT) {
            VkPhysicalDeviceLineRasterizationFeaturesEXT* l = (void*)(uintptr_t)p;
            if ((!l->smoothLines && !l->stippledSmoothLines && !l->stippledRectangularLines &&
                 !l->stippledBresenhamLines) || !wsi_ln_can(pd))
                return 0;
            l->smoothLines = l->stippledSmoothLines = VK_FALSE;
            l->stippledRectangularLines = l->stippledBresenhamLines = VK_FALSE;
            return 1;
        }
    return 0;
}

/* next in line: the whole chain below this hook */
static PFN_vkVoidFunction ln_next(const char* n) {
    PFN_vkVoidFunction f = wsi_ds_lookup(n);
    return f ? f : ds_next(n);
}

static VkResult VKAPI_CALL wsi_ln_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci,
        const VkAllocationCallbacks* a, VkShaderModule* out) {
    PFN_vkCreateShaderModule next = (PFN_vkCreateShaderModule)ln_next("vkCreateShaderModule");
    VkResult r = next(d, ci, a, out);
    if (!r) {
        ln_mod* m = calloc(1, sizeof *m);
        uint32_t* code = malloc(ci->codeSize);
        if (m && code) {
            memcpy(code, ci->pCode, ci->codeSize);
            m->h = *out; m->code = code; m->len = ci->codeSize / 4;
            pthread_mutex_lock(&ln_mu); m->next = ln_mods; ln_mods = m;
            pthread_mutex_unlock(&ln_mu);
        } else { free(m); free(code); }
    }
    return r;
}

static void VKAPI_CALL wsi_ln_DestroyShaderModule(VkDevice d, VkShaderModule h,
        const VkAllocationCallbacks* a) {
    PFN_vkDestroyShaderModule next = (PFN_vkDestroyShaderModule)ln_next("vkDestroyShaderModule");
    pthread_mutex_lock(&ln_mu);
    for (ln_mod** p = &ln_mods; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            ln_mod* m = *p;
            *p = m->next; free(m->code); free(m);
            break;
        }
    pthread_mutex_unlock(&ln_mu);
    next(d, h, a);
}

static ln_mod* ln_find(VkShaderModule h) {   /* ln_mu held */
    ln_mod* m = ln_mods;
    while (m && m->h != h) m = m->next;
    return m;
}

static VkShaderModule ln_module(VkDevice d, const uint32_t* code, size_t len, const char* tag) {
    const char* dump = getenv("VK_EMU_LINE_DUMP");
    if (dump && *dump) {
        static int idx;
        char path[512];
        snprintf(path, sizeof path, "%s_%d_%s.spv", dump, idx++, tag);
        FILE* f = fopen(path, "wb");
        if (f) { fwrite(code, 4, len, f); fclose(f); }
    }
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = len * 4;
    ci.pCode = code;
    PFN_vkCreateShaderModule mk = (PFN_vkCreateShaderModule)g_real_gipa(g_c->inst, "vkCreateShaderModule");
    VkShaderModule out = VK_NULL_HANDLE;
    if (mk(d, &ci, NULL, &out)) out = VK_NULL_HANDLE;
    return out;
}

/* build the GS and the patched FS for one pipeline; 0 if not possible */
static int ln_build(VkDevice d, const VkPipelineShaderStageCreateInfo* vs,
        const VkPipelineShaderStageCreateInfo* fs, const VkPipelineRasterizationLineStateCreateInfoEXT* ls,
        int smooth, float width, float dim, VkShaderModule* gs_out, VkShaderModule* fs_out) {
    uint32_t *gc = NULL, *fc = NULL;
    size_t gn = 0, fn = 0;
    pthread_mutex_lock(&ln_mu);
    ln_mod* v = ln_find(vs->module);
    ln_mod* f = ln_find(fs->module);
    if (v && f) {
        int loc = wsi_ln_free_location(v->code, v->len, f->code, f->len, smooth ? 2 : 1);
        if (smooth && loc > 0) {
            uint32_t pat = ls->stippledLineEnable ? ls->lineStipplePattern : 0xffff;
            fs_smooth_k = (width + 2.0f) / dim;
            gc = wsi_fill_build_gs(v->code, v->len, vs->pName, FS_SMOOTH, (uint32_t)loc, &gn);
            fc = wsi_ln_patch_fs_smooth(f->code, f->len, fs->pName, (uint32_t)loc, width,
                    ls->stippledLineEnable ? ls->lineStippleFactor : 1, pat, &fn);
        } else if (!smooth && loc >= 0) {
            gc = wsi_fill_build_gs(v->code, v->len, vs->pName, FS_STIPPLE, (uint32_t)loc, &gn);
            fc = wsi_ln_patch_fs(f->code, f->len, fs->pName, (uint32_t)loc, ls->lineStippleFactor,
                    ls->lineStipplePattern,
                    ls->lineRasterizationMode != VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT, &fn);
        }
    }
    pthread_mutex_unlock(&ln_mu);
    if (gc && fc) {
        *gs_out = ln_module(d, gc, gn, "gs");
        *fs_out = ln_module(d, fc, fn, "fs");
    }
    free(gc);
    free(fc);
    return *gs_out && *fs_out;
}

static VkResult VKAPI_CALL wsi_ln_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    PFN_vkCreateGraphicsPipelines next =
        (PFN_vkCreateGraphicsPipelines)ln_next("vkCreateGraphicsPipelines");
    typedef struct {
        VkPipelineRasterizationLineStateCreateInfoEXT *ls, saved;
        VkPipelineDynamicStateCreateInfo dy;
        VkDynamicState* states;
        VkPipelineShaderStageCreateInfo st[3];
        VkShaderModule gs, fs;
        VkPipelineRasterizationStateCreateInfo rs;
    } ln_tmp;
    VkGraphicsPipelineCreateInfo* ci = malloc((n + 1) * sizeof *ci);
    ln_tmp* t = calloc(n + 1, sizeof *t);
    if (!ci || !t) { free(ci); free(t); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    memcpy(ci, in, n * sizeof *ci);
    /* first pass reads the app's structs: several pipelines may share one */
    for (uint32_t i = 0; i < n; i++) {
        const VkPipelineRasterizationStateCreateInfo* rs = ci[i].pRasterizationState;
        if (!rs) continue;
        for (const VkBaseInStructure* p = rs->pNext; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT)
                t[i].ls = (void*)(uintptr_t)p;
        if (!t[i].ls) continue;
        t[i].saved = *t[i].ls;
        const int smooth =
            t[i].saved.lineRasterizationMode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
        const int stipple = t[i].saved.stippledLineEnable;
        if (!smooth && !stipple) continue;

        int dynamic = 0, dyn_width = 0, dyn_vp = 0;
        const VkPipelineDynamicStateCreateInfo* dy = ci[i].pDynamicState;
        for (uint32_t k = 0; dy && k < dy->dynamicStateCount; k++)
        {
            VkDynamicState s = dy->pDynamicStates[k];
            if (s == VK_DYNAMIC_STATE_LINE_STIPPLE_EXT) dynamic = 1;
            if (s == VK_DYNAMIC_STATE_LINE_WIDTH) dyn_width = 1;
            if (s == VK_DYNAMIC_STATE_VIEWPORT || s == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT_EXT)
                dyn_vp = 1;
        }
        if (dy && (dynamic || smooth)) {                                  /* the driver must not see it */
            t[i].states = malloc(dy->dynamicStateCount * sizeof *t[i].states);
            if (t[i].states) {
                t[i].dy = *dy;
                t[i].dy.dynamicStateCount = 0;
                for (uint32_t k = 0; k < dy->dynamicStateCount; k++)
                    if (dy->pDynamicStates[k] != VK_DYNAMIC_STATE_LINE_STIPPLE_EXT &&
                        !(smooth && (dy->pDynamicStates[k] == VK_DYNAMIC_STATE_CULL_MODE_EXT ||
                                     dy->pDynamicStates[k] == VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT)))
                        t[i].states[t[i].dy.dynamicStateCount++] = dy->pDynamicStates[k];
                t[i].dy.pDynamicStates = t[i].states;
                ci[i].pDynamicState = &t[i].dy;
            }
        }

        const VkPipelineInputAssemblyStateCreateInfo* ia = ci[i].pInputAssemblyState;
        if (rs->rasterizerDiscardEnable || !ia || (ia->topology != VK_PRIMITIVE_TOPOLOGY_LINE_LIST &&
                                                   ia->topology != VK_PRIMITIVE_TOPOLOGY_LINE_STRIP))
            continue;
        const VkPipelineShaderStageCreateInfo *vs = NULL, *fs = NULL;
        for (uint32_t k = 0; k < ci[i].stageCount; k++) {
            if (ci[i].pStages[k].stage == VK_SHADER_STAGE_VERTEX_BIT) vs = &ci[i].pStages[k];
            if (ci[i].pStages[k].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = &ci[i].pStages[k];
        }
        float width = dyn_width ? 1.0f : rs->lineWidth, dim = 128.0f;
        const VkPipelineViewportStateCreateInfo* vps = ci[i].pViewportState;
        if (!dyn_vp && vps && vps->pViewports && vps->viewportCount) {
            float vw = vps->pViewports[0].width, vh = vps->pViewports[0].height;
            if (vh < 0) vh = -vh;
            dim = vw < vh ? vw : vh;
            if (dim < 1) dim = 1;
        }

        if ((dynamic && stipple) || ci[i].stageCount != 2 || !vs || !fs ||
            !ln_build(d, vs, fs, &t[i].saved, smooth, width, dim, &t[i].gs, &t[i].fs)) {
            fprintf(stderr, "vulkan_error:: line emulation: cannot handle this pipeline, drawn plain\n");
            continue;
        }
        t[i].st[0] = *vs;
        t[i].st[1] = *fs;
        t[i].st[1].module = t[i].fs;
        t[i].st[2] = *vs;
        t[i].st[2].pNext = NULL;
        t[i].st[2].flags = 0;
        t[i].st[2].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
        t[i].st[2].module = t[i].gs;
        t[i].st[2].pName = "main";
        ci[i].pStages = t[i].st;
        ci[i].stageCount = 3;
        if (smooth) {                                   /* it is a triangle strip now */
            t[i].rs = *rs;
            t[i].rs.polygonMode = VK_POLYGON_MODE_FILL;
            t[i].rs.cullMode = VK_CULL_MODE_NONE;
            t[i].rs.depthBiasEnable = VK_FALSE;
            ci[i].pRasterizationState = &t[i].rs;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!t[i].ls) continue;
        t[i].ls->stippledLineEnable = VK_FALSE;
        if (t[i].ls->lineRasterizationMode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT)
            t[i].ls->lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT;
    }
    VkResult r = next(d, cache, n, ci, a, out);
    PFN_vkDestroyShaderModule drop =
        (PFN_vkDestroyShaderModule)g_real_gipa(g_c->inst, "vkDestroyShaderModule");
    for (uint32_t i = 0; i < n; i++) {
        if (t[i].ls) *t[i].ls = t[i].saved;
        if (t[i].gs) drop(d, t[i].gs, NULL);
        if (t[i].fs) drop(d, t[i].fs, NULL);
        free(t[i].states);
    }
    free(t);
    free(ci);
    return r;
}

/* dynamic stipple is not emulated, and the driver has no use for the value */
static void VKAPI_CALL wsi_ln_CmdSetLineStippleEXT(VkCommandBuffer cb, uint32_t f, uint16_t p) {
    (void)cb; (void)f; (void)p;
}

static PFN_vkVoidFunction wsi_ln_lookup(const char* n) {
    if (!wsi_ln_on) return NULL;
#define LN(f) if (!strcmp(n, "vk" #f)) return (PFN_vkVoidFunction)wsi_ln_##f
    LN(CreateShaderModule); LN(DestroyShaderModule); LN(CreateGraphicsPipelines);
    LN(CmdSetLineStippleEXT);
#undef LN
    if (!strcmp(n, "vkCmdSetLineStippleKHR")) return (PFN_vkVoidFunction)wsi_ln_CmdSetLineStippleEXT;
    return NULL;
}
#endif
