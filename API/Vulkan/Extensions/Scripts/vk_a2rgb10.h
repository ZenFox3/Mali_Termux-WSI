/* A2R10G10B10 SNORM / USCALED / SSCALED vertex formats, for drivers that only have
 * the A2B10G10R10 versions. The pipeline uses the ABGR format and the vertex shader
 * swaps R and B (Vulkan has no component swizzle for vertex attributes).
 * B10G11R11_UFLOAT vertex buffers, if missing, are read as R32_UINT and decoded in the
 * shader (VK_EMU_B10G11R11=0 off).
 * Vertex buffers only: no images, no texel buffers.
 * VK_EMU_A2RGB10=0 off, VK_EMU_A2RGB10_DUMP=prefix writes prefix.spv.
 * Uses the shader module copies kept by vk_depth_clamp.h. */
#ifndef WSI_VK_A2RGB10_H
#define WSI_VK_A2RGB10_H
#include "vk_a2rgb10_spirv.h"

#define AF_N 4
static const VkFormat af_from[AF_N] = { VK_FORMAT_A2R10G10B10_SNORM_PACK32,
    VK_FORMAT_A2R10G10B10_USCALED_PACK32, VK_FORMAT_A2R10G10B10_SSCALED_PACK32,
    VK_FORMAT_B10G11R11_UFLOAT_PACK32 };
static const VkFormat af_to[AF_N] = { VK_FORMAT_A2B10G10R10_SNORM_PACK32,
    VK_FORMAT_A2B10G10R10_USCALED_PACK32, VK_FORMAT_A2B10G10R10_SSCALED_PACK32,
    VK_FORMAT_R32_UINT };

/* bit k set: af_from[k] is missing and af_to[k] can stand in for it */
static int wsi_af_mask(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_A2RGB10");
    const char* off_rg11 = getenv("VK_EMU_B10G11R11");
    int allow = (off && off[0] == '0' ? 0 : 7) | (off_rg11 && off_rg11[0] == '0' ? 0 : 8);
    PFN_vkGetPhysicalDeviceFormatProperties get = (PFN_vkGetPhysicalDeviceFormatProperties)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFormatProperties");
    int mask = 0;
    for (int k = 0; get && k < AF_N; k++) {
        VkFormatProperties a = {0}, b = {0};
        get(pd, af_from[k], &a);
        get(pd, af_to[k], &b);
        if (!(a.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) &&
            (b.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) mask |= 1 << k;
    }
    return mask & allow;
}

static void wsi_af_format_props(VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties* p) {
    for (int k = 0; k < AF_N; k++)
        if (fmt == af_from[k] && (wsi_af_mask(pd) & (1 << k)))
            p->bufferFeatures |= VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
}

typedef struct {
    VkPipelineVertexInputStateCreateInfo vi;
    VkVertexInputAttributeDescription* attr;
    VkPipelineShaderStageCreateInfo* st;
    VkShaderModuleCreateInfo inl;
    VkShaderModule mod;
    uint32_t* code;
} af_tmp;

static void af_patch(VkDevice d, VkGraphicsPipelineCreateInfo* ci, af_tmp* t) {
    const VkPipelineVertexInputStateCreateInfo* vi = ci->pVertexInputState;
    int pick = -1;
    for (uint32_t k = 0; k < ci->stageCount; k++)
        if (ci->pStages[k].stage == VK_SHADER_STAGE_VERTEX_BIT) pick = (int)k;
    if (pick < 0 || !vi) return;
    uint32_t n = vi->vertexAttributeDescriptionCount, locs = 0, ulocs = 0;
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < AF_N; k++)
            if (vi->pVertexAttributeDescriptions[i].format == af_from[k] &&
                (wsi_af_emu & (1 << k)) && vi->pVertexAttributeDescriptions[i].location < 32) {
                locs |= 1u << vi->pVertexAttributeDescriptions[i].location;
                if (k == 3) ulocs |= 1u << vi->pVertexAttributeDescriptions[i].location;
            }
    if (!locs) return;
    t->attr = malloc(n * sizeof *t->attr);
    t->st = malloc(ci->stageCount * sizeof *t->st);
    if (!t->attr || !t->st) return;
    memcpy(t->attr, vi->pVertexAttributeDescriptions, n * sizeof *t->attr);
    memcpy(t->st, ci->pStages, ci->stageCount * sizeof *t->st);

    const VkPipelineShaderStageCreateInfo* s = &ci->pStages[pick];
    const VkShaderModuleCreateInfo* inl = NULL;
    size_t len = 0;
    int err = 1;
    if (s->module) {
        pthread_mutex_lock(&dc_mu);
        for (dc_mod* m = dc_mods; m; m = m->next)
            if (m->h == s->module) {
                t->code = wsi_af_rewrite(m->code, m->len, s->pName, locs, ulocs, &len, &err);
                break;
            }
        pthread_mutex_unlock(&dc_mu);
    } else {
        inl = (const VkShaderModuleCreateInfo*)s->pNext;
        if (inl && inl->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
            t->code = wsi_af_rewrite(inl->pCode, inl->codeSize / 4, s->pName, locs, ulocs, &len, &err);
    }
    if (t->code) {
        const char* dump = getenv("VK_EMU_A2RGB10_DUMP");
        if (dump && *dump) {
            char path[512];
            snprintf(path, sizeof path, "%s.spv", dump);
            FILE* f = fopen(path, "wb");
            if (f) { fwrite(t->code, 4, len, f); fclose(f); }
        }
        VkShaderModuleCreateInfo mci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        mci.pCode = t->code;
        mci.codeSize = len * 4;
        if (inl) {
            t->inl = *inl;
            t->inl.pCode = t->code;
            t->inl.codeSize = len * 4;
            t->st[pick].pNext = &t->inl;
        } else {
            PFN_vkCreateShaderModule mk =
                (PFN_vkCreateShaderModule)wsi_af_next(d, "vkCreateShaderModule");
            if (mk(d, &mci, NULL, &t->mod)) { t->mod = VK_NULL_HANDLE; return; }
            t->st[pick].module = t->mod;
        }
        ci->pStages = t->st;
    } else if (err) {
        fprintf(stderr, "vulkan_error:: vertex format emulation: vertex shader not rewritten\n");
        return;                              /* leave the pipeline as the app made it */
    }
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < AF_N; k++)
            if (t->attr[i].format == af_from[k] && (wsi_af_emu & (1 << k))) t->attr[i].format = af_to[k];
    t->vi = *vi;
    t->vi.pVertexAttributeDescriptions = t->attr;
    ci->pVertexInputState = &t->vi;
}

static VkResult VKAPI_CALL wsi_af_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    /* next: the depthClamp hook if on, so it sees the rewritten shader */
    PFN_vkCreateGraphicsPipelines next = wsi_dc_on ? wsi_dc_CreateGraphicsPipelines :
        (PFN_vkCreateGraphicsPipelines)wsi_af_next(d, "vkCreateGraphicsPipelines");
    VkGraphicsPipelineCreateInfo* ci = malloc((n + 1) * sizeof *ci);
    af_tmp* t = calloc(n + 1, sizeof *t);
    if (!ci || !t) { free(ci); free(t); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    memcpy(ci, in, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) af_patch(d, &ci[i], &t[i]);
    VkResult r = next(d, cache, n, ci, a, out);
    PFN_vkDestroyShaderModule drop =
        (PFN_vkDestroyShaderModule)wsi_af_next(d, "vkDestroyShaderModule");
    for (uint32_t i = 0; i < n; i++) {
        if (t[i].mod) drop(d, t[i].mod, NULL);
        free(t[i].attr);
        free(t[i].st);
        free(t[i].code);
    }
    free(t);
    free(ci);
    return r;
}
#endif
