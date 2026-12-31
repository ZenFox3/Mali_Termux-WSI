/* depthClamp on drivers that lack it. The last pre-rasterization shader clamps
 * gl_Position.z to [0, w], so nothing is clipped by near/far. No fragment shader
 * changes, no gl_FragDepth, no discard: early-ZS stays on.
 * Exact when a triangle is wholly inside or wholly past a plane. A triangle that
 * CROSSES near/far gets depth interpolated from the clamped vertices (approximate).
 * VK_EMU_DEPTHCLAMP=0 off, VK_EMU_DEPTHCLAMP_DUMP=prefix writes prefix.spv.
 * Not covered: mesh shaders, shader objects, dynamic depthClampEnable (EDS3). */
#ifndef WSI_VK_DEPTH_CLAMP_H
#define WSI_VK_DEPTH_CLAMP_H
#include "vk_depth_clamp_spirv.h"

static int wsi_dc_on;
static int wsi_cs_emu;   /* vk_workgroup.h: same sharing */
static VkResult VKAPI_CALL wsi_cs_CreateComputePipelines(VkDevice, VkPipelineCache, uint32_t,
    const VkComputePipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*);
static int wsi_af_emu;   /* vk_a2rgb10.h: it shares the module copies kept here */
static VkResult VKAPI_CALL wsi_af_CreateGraphicsPipelines(VkDevice, VkPipelineCache, uint32_t,
    const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*);
typedef struct dc_mod { VkShaderModule h; uint32_t* code; size_t len; struct dc_mod* next; } dc_mod;
static dc_mod* dc_mods;
static pthread_mutex_t dc_mu = PTHREAD_MUTEX_INITIALIZER;

static PFN_vkVoidFunction wsi_below_dc_lookup(VkDevice d, const char* n);

static int wsi_dc_can(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_DEPTHCLAMP");
    if (off && off[0] == '0') return 0;
    PFN_vkGetPhysicalDeviceFeatures get = (PFN_vkGetPhysicalDeviceFeatures)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures");
    VkPhysicalDeviceFeatures f = {0};
    if (get) get(pd, &f);
    return !f.depthClamp;
}

static VkResult VKAPI_CALL wsi_dc_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci,
        const VkAllocationCallbacks* a, VkShaderModule* out) {
    PFN_vkCreateShaderModule next =
        (PFN_vkCreateShaderModule)wsi_below_dc_lookup(d, "vkCreateShaderModule");
    VkResult r = next(d, ci, a, out);
    if (!r) {
        dc_mod* m = calloc(1, sizeof *m);
        uint32_t* code = malloc(ci->codeSize);
        if (m && code) {
            memcpy(code, ci->pCode, ci->codeSize);
            m->h = *out; m->code = code; m->len = ci->codeSize / 4;
            pthread_mutex_lock(&dc_mu);
            m->next = dc_mods; dc_mods = m;
            pthread_mutex_unlock(&dc_mu);
        } else { free(m); free(code); }
    }
    return r;
}

static void VKAPI_CALL wsi_dc_DestroyShaderModule(VkDevice d, VkShaderModule h,
        const VkAllocationCallbacks* a) {
    PFN_vkDestroyShaderModule next =
        (PFN_vkDestroyShaderModule)wsi_below_dc_lookup(d, "vkDestroyShaderModule");
    pthread_mutex_lock(&dc_mu);
    for (dc_mod** p = &dc_mods; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            dc_mod* m = *p;
            *p = m->next; free(m->code); free(m);
            break;
        }
    pthread_mutex_unlock(&dc_mu);
    next(d, h, a);
}

typedef struct {
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineShaderStageCreateInfo* st;
    VkShaderModuleCreateInfo inl;          /* inline module (maintenance5 / GPL) */
    VkShaderModule mod;
    uint32_t* code;
} dc_tmp;

/* clipping disabled by the app? VK_EXT_depth_clip_enable overrides the default */
static int dc_wanted(const VkPipelineRasterizationStateCreateInfo* rs) {
    if (!rs || !rs->depthClampEnable) return 0;
    for (const VkBaseInStructure* p = (const void*)rs->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT)
            return !((const VkPipelineRasterizationDepthClipStateCreateInfoEXT*)p)->depthClipEnable;
    return 1;
}

/* Replace the last pre-rasterization stage of one pipeline. Returns 0 on failure. */
static int dc_patch_stage(VkDevice d, VkGraphicsPipelineCreateInfo* ci, dc_tmp* t) {
    int pick = -1, rank = 0;
    for (uint32_t k = 0; k < ci->stageCount; k++) {
        VkShaderStageFlagBits s = ci->pStages[k].stage;
        int r = s == VK_SHADER_STAGE_GEOMETRY_BIT ? 3 :
                s == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT ? 2 :
                s == VK_SHADER_STAGE_VERTEX_BIT ? 1 : 0;
        if (r > rank) { rank = r; pick = (int)k; }
    }
    if (pick < 0) return 1;                 /* no pre-raster stage (library part) */
    const VkPipelineShaderStageCreateInfo* s = &ci->pStages[pick];
    uint32_t model = rank == 3 ? 3 : rank == 2 ? 2 : 0;
    const VkShaderModuleCreateInfo* inl = NULL;
    size_t len = 0;
    if (s->module) {
        pthread_mutex_lock(&dc_mu);
        for (dc_mod* m = dc_mods; m; m = m->next)
            if (m->h == s->module) {
                t->code = wsi_dc_rewrite(m->code, m->len, s->pName, model, &len);
                break;
            }
        pthread_mutex_unlock(&dc_mu);
    } else {
        inl = (const VkShaderModuleCreateInfo*)s->pNext;
        if (!inl || inl->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) return 0;
        t->code = wsi_dc_rewrite(inl->pCode, inl->codeSize / 4, s->pName, model, &len);
    }
    if (!t->code) return 0;
    const char* dump = getenv("VK_EMU_DEPTHCLAMP_DUMP");
    if (dump && *dump) {
        char path[512];
        snprintf(path, sizeof path, "%s.spv", dump);
        FILE* f = fopen(path, "wb");
        if (f) { fwrite(t->code, 4, len, f); fclose(f); }
    }
    t->st = malloc(ci->stageCount * sizeof *t->st);
    if (!t->st) return 0;
    memcpy(t->st, ci->pStages, ci->stageCount * sizeof *t->st);
    if (inl) {
        t->inl = *inl;
        t->inl.pCode = t->code;
        t->inl.codeSize = len * 4;
        t->st[pick].pNext = &t->inl;
    } else {
        VkShaderModuleCreateInfo mci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        mci.pCode = t->code;
        mci.codeSize = len * 4;
        PFN_vkCreateShaderModule mk =
            (PFN_vkCreateShaderModule)wsi_below_dc_lookup(d, "vkCreateShaderModule");
        if (mk(d, &mci, NULL, &t->mod)) { t->mod = VK_NULL_HANDLE; return 0; }
        t->st[pick].module = t->mod;
    }
    ci->pStages = t->st;
    return 1;
}

static VkResult VKAPI_CALL wsi_dc_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    PFN_vkCreateGraphicsPipelines next =
        (PFN_vkCreateGraphicsPipelines)wsi_below_dc_lookup(d, "vkCreateGraphicsPipelines");
    VkGraphicsPipelineCreateInfo* ci = malloc((n + 1) * sizeof *ci);
    dc_tmp* t = calloc(n + 1, sizeof *t);
    if (!ci || !t) { free(ci); free(t); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    memcpy(ci, in, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) {
        const VkPipelineRasterizationStateCreateInfo* rs = ci[i].pRasterizationState;
        if (!rs || !rs->depthClampEnable) continue;
        if (dc_wanted(rs) && !rs->rasterizerDiscardEnable && !dc_patch_stage(d, &ci[i], &t[i]))
            fprintf(stderr, "vulkan_error:: depthClamp: pipeline not emulated\n");
        t[i].rs = *rs;                      /* the driver lacks the feature */
        t[i].rs.depthClampEnable = VK_FALSE;
        ci[i].pRasterizationState = &t[i].rs;
    }
    VkResult r = next(d, cache, n, ci, a, out);
    PFN_vkDestroyShaderModule drop =
        (PFN_vkDestroyShaderModule)wsi_below_dc_lookup(d, "vkDestroyShaderModule");
    for (uint32_t i = 0; i < n; i++) {
        if (t[i].mod) drop(d, t[i].mod, NULL);
        free(t[i].st);
        free(t[i].code);
    }
    free(t);
    free(ci);
    return r;
}

static PFN_vkVoidFunction wsi_dc_lookup(const char* n) {
    if (!wsi_dc_on && !wsi_af_emu && !wsi_cs_emu) return NULL;
    if (wsi_cs_emu && !strcmp(n, "vkCreateComputePipelines"))
        return (PFN_vkVoidFunction)wsi_cs_CreateComputePipelines;
    if (wsi_af_emu && !strcmp(n, "vkCreateGraphicsPipelines"))
        return (PFN_vkVoidFunction)wsi_af_CreateGraphicsPipelines;
#define DC(f) if (!strcmp(n, "vk" #f)) return (PFN_vkVoidFunction)wsi_dc_##f
    DC(CreateShaderModule); DC(DestroyShaderModule);
    if (wsi_dc_on) { DC(CreateGraphicsPipelines); }
#undef DC
    return NULL;
}
static PFN_vkVoidFunction wsi_af_next(VkDevice d, const char* n) {
    if (!strcmp(n, "vkCreateShaderModule")) return (PFN_vkVoidFunction)wsi_dc_CreateShaderModule;
    if (!strcmp(n, "vkDestroyShaderModule")) return (PFN_vkVoidFunction)wsi_dc_DestroyShaderModule;
    return wsi_below_dc_lookup(d, n);
}
#endif
