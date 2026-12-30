/* Core alphaToOne for drivers without it: the fragment shader is patched (vk_a2o_spirv.h)
 * and the pipeline is created without it. VK_EMU_ALPHA_TO_ONE=0 turns it off.
 * Not covered: dynamic alphaToOne state, outputs that are not vec4 (or arrays of vec4). */
#ifndef WSI_VK_ALPHA_TO_ONE_H
#define WSI_VK_ALPHA_TO_ONE_H
#include "vk_a2o_spirv.h"

static int wsi_a2o_on;
static ln_mod* a2o_mods;
static pthread_mutex_t a2o_mu = PTHREAD_MUTEX_INITIALIZER;

static int wsi_a2o_can(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_ALPHA_TO_ONE");
    if (off && off[0] == '0') return 0;
    PFN_vkGetPhysicalDeviceFeatures get = (PFN_vkGetPhysicalDeviceFeatures)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures");
    if (!get) return 0;
    VkPhysicalDeviceFeatures f;
    get(pd, &f);
    return !f.alphaToOne;
}

/* everything below: line emulation and the rest, so their module records stay complete */
static PFN_vkVoidFunction a2o_next(const char* n) {
    PFN_vkVoidFunction f = wsi_ln_lookup(n);
    return f ? f : ln_next(n);
}

static VkResult VKAPI_CALL wsi_a2o_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci,
        const VkAllocationCallbacks* a, VkShaderModule* out) {
    VkResult r = ((PFN_vkCreateShaderModule)a2o_next("vkCreateShaderModule"))(d, ci, a, out);
    if (r) return r;
    ln_mod* m = calloc(1, sizeof *m);
    uint32_t* code = malloc(ci->codeSize);
    if (m && code) {
        memcpy(code, ci->pCode, ci->codeSize);
        m->h = *out; m->code = code; m->len = ci->codeSize / 4;
        pthread_mutex_lock(&a2o_mu); m->next = a2o_mods; a2o_mods = m;
        pthread_mutex_unlock(&a2o_mu);
    } else { free(m); free(code); }
    return r;
}

static void VKAPI_CALL wsi_a2o_DestroyShaderModule(VkDevice d, VkShaderModule h,
        const VkAllocationCallbacks* a) {
    pthread_mutex_lock(&a2o_mu);
    for (ln_mod** p = &a2o_mods; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            ln_mod* m = *p;
            *p = m->next; free(m->code); free(m);
            break;
        }
    pthread_mutex_unlock(&a2o_mu);
    ((PFN_vkDestroyShaderModule)a2o_next("vkDestroyShaderModule"))(d, h, a);
}

/* patched copy of the fragment stage module, or VK_NULL_HANDLE */
static VkShaderModule a2o_module(VkDevice d, const VkPipelineShaderStageCreateInfo* fs, uint32_t samples) {
    uint32_t* code = NULL;
    size_t len = 0;
    pthread_mutex_lock(&a2o_mu);
    for (ln_mod* m = a2o_mods; m; m = m->next)
        if (m->h == fs->module) {
            code = wsi_a2o_patch_fs(m->code, m->len, fs->pName, samples, &len);
            break;
        }
    pthread_mutex_unlock(&a2o_mu);
    VkShaderModule out = VK_NULL_HANDLE;
    if (code) {
        VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = len * 4;
        ci.pCode = code;
        PFN_vkCreateShaderModule mk = (PFN_vkCreateShaderModule)a2o_next("vkCreateShaderModule");
        if (mk(d, &ci, NULL, &out)) out = VK_NULL_HANDLE;
        free(code);
    }
    return out;
}

static VkResult VKAPI_CALL wsi_a2o_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    typedef struct {
        VkPipelineMultisampleStateCreateInfo ms;
        VkPipelineShaderStageCreateInfo* st;
        VkShaderModule fs;
    } a2o_tmp;
    VkGraphicsPipelineCreateInfo* ci = malloc((n + 1) * sizeof *ci);
    a2o_tmp* t = calloc(n + 1, sizeof *t);
    if (!ci || !t) { free(ci); free(t); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    memcpy(ci, in, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) {
        const VkPipelineMultisampleStateCreateInfo* ms = ci[i].pMultisampleState;
        if (!ms || !ms->alphaToOneEnable) continue;
        t[i].ms = *ms;
        t[i].ms.alphaToOneEnable = VK_FALSE;
        ci[i].pMultisampleState = &t[i].ms;
        t[i].st = malloc((ci[i].stageCount + 1) * sizeof *t[i].st);
        if (!t[i].st) continue;
        memcpy(t[i].st, ci[i].pStages, ci[i].stageCount * sizeof *t[i].st);
        for (uint32_t k = 0; k < ci[i].stageCount; k++) {
            if (t[i].st[k].stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
            uint32_t samples = ms->alphaToCoverageEnable ? (uint32_t)ms->rasterizationSamples : 0;
            t[i].fs = a2o_module(d, &t[i].st[k], samples);
            if (!t[i].fs) {
                fprintf(stderr, "vulkan_error:: alphaToOne: fragment shader left unchanged\n");
                continue;
            }
            t[i].st[k].module = t[i].fs;
            t[i].ms.alphaToCoverageEnable = VK_FALSE;   /* done by the sample mask */
            ci[i].pStages = t[i].st;
        }
    }
    VkResult r = ((PFN_vkCreateGraphicsPipelines)a2o_next("vkCreateGraphicsPipelines"))
        (d, cache, n, ci, a, out);
    for (uint32_t i = 0; i < n; i++) {
        if (t[i].fs)
            ((PFN_vkDestroyShaderModule)a2o_next("vkDestroyShaderModule"))(d, t[i].fs, NULL);
        free(t[i].st);
    }
    free(t);
    free(ci);
    return r;
}

static PFN_vkVoidFunction wsi_a2o_lookup(const char* n) {
    if (!wsi_a2o_on) return NULL;
#define A2O(f) if (!strcmp(n, "vk" #f)) return (PFN_vkVoidFunction)wsi_a2o_##f
    A2O(CreateShaderModule); A2O(DestroyShaderModule); A2O(CreateGraphicsPipelines);
#undef A2O
    return NULL;
}
#endif
