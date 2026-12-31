/* maxComputeWorkGroupInvocations above the driver limit, on by default:
 *   unset = 1024 reported and emulated, VK_EMU_WORKGROUP=N another value, 0 = off
 * Only shaders without shared memory, barrier() or subgroup operations work; a
 * pipeline that needs more than the driver limit and uses them fails to create.
 * VK_EMU_WORKGROUP_DUMP=prefix writes prefix.spv.
 * Uses the shader module copies kept by vk_depth_clamp.h. */
#ifndef WSI_VK_WORKGROUP_H
#define WSI_VK_WORKGROUP_H
#include "vk_workgroup_spirv.h"

static uint32_t wsi_cs_hw;   /* driver limit while emulating */

static uint32_t wsi_cs_want(void) {
    const char* e = getenv("VK_EMU_WORKGROUP");
    long v = e ? atol(e) : 1024;
    return v > 0 && v <= 4096 ? (uint32_t)v : 0;
}

static void wsi_cs_limits(VkPhysicalDeviceLimits* l) {
    uint32_t want = wsi_cs_want();
    if (want <= l->maxComputeWorkGroupInvocations) return;
    l->maxComputeWorkGroupInvocations = want;
    for (int i = 0; i < 3; i++)
        if (l->maxComputeWorkGroupSize[i] < want) l->maxComputeWorkGroupSize[i] = want;
}

static void wsi_cs_device(VkPhysicalDevice pd) {
    PFN_vkGetPhysicalDeviceProperties get = (PFN_vkGetPhysicalDeviceProperties)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceProperties");
    VkPhysicalDeviceProperties p;
    wsi_cs_hw = 0;
    if (!get) return;
    get(pd, &p);
    if (wsi_cs_want() > p.limits.maxComputeWorkGroupInvocations)
        wsi_cs_hw = p.limits.maxComputeWorkGroupInvocations;
}

static uint32_t* cs_code(const VkPipelineShaderStageCreateInfo* s, size_t* len, const char** why) {
    uint32_t id[64], val[64], n = 0;
    const VkSpecializationInfo* sp = s->pSpecializationInfo;
    for (uint32_t i = 0; sp && i < sp->mapEntryCount && n < 64; i++) {
        const VkSpecializationMapEntry* m = &sp->pMapEntries[i];
        if (m->size != 4) continue;
        id[n] = m->constantID;
        memcpy(&val[n++], (const char*)sp->pData + m->offset, 4);
    }
    uint32_t* out = NULL;
    *why = NULL;
    if (s->module) {
        pthread_mutex_lock(&dc_mu);
        for (dc_mod* m = dc_mods; m; m = m->next)
            if (m->h == s->module) {
                out = wsi_cs_rewrite(m->code, m->len, id, val, n, wsi_cs_hw, len, why);
                break;
            }
        pthread_mutex_unlock(&dc_mu);
    } else {
        const VkShaderModuleCreateInfo* inl = (const void*)s->pNext;
        if (inl && inl->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
            out = wsi_cs_rewrite(inl->pCode, inl->codeSize / 4, id, val, n, wsi_cs_hw, len, why);
    }
    return out;
}

static VkResult VKAPI_CALL wsi_cs_CreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkComputePipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    PFN_vkCreateComputePipelines next =
        (PFN_vkCreateComputePipelines)wsi_below_dc_lookup(d, "vkCreateComputePipelines");
    PFN_vkDestroyShaderModule drop =
        (PFN_vkDestroyShaderModule)wsi_af_next(d, "vkDestroyShaderModule");
    VkComputePipelineCreateInfo* ci = malloc((n + 1) * sizeof *ci);
    VkShaderModule* mod = calloc(n + 1, sizeof *mod);
    uint32_t** code = calloc(n + 1, sizeof *code);
    VkShaderModuleCreateInfo* inl = calloc(n + 1, sizeof *inl);
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!ci || !mod || !code || !inl) goto done;
    memcpy(ci, in, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) {
        size_t len = 0;
        const char* why = NULL;
        code[i] = cs_code(&ci[i].stage, &len, &why);
        if (why) {
            fprintf(stderr, "vulkan_error:: workgroup emulation: shader %s\n", why);
            for (uint32_t k = 0; k < n; k++) out[k] = VK_NULL_HANDLE;
            r = VK_ERROR_INITIALIZATION_FAILED;
            goto done;
        }
        if (!code[i]) continue;
        const char* dump = getenv("VK_EMU_WORKGROUP_DUMP");
        if (dump && *dump) {
            char path[512];
            snprintf(path, sizeof path, "%s.spv", dump);
            FILE* f = fopen(path, "wb");
            if (f) { fwrite(code[i], 4, len, f); fclose(f); }
        }
        inl[i].sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        inl[i].pCode = code[i];
        inl[i].codeSize = len * 4;
        if (ci[i].stage.module) {
            PFN_vkCreateShaderModule mk =
                (PFN_vkCreateShaderModule)wsi_af_next(d, "vkCreateShaderModule");
            if ((r = mk(d, &inl[i], NULL, &mod[i]))) { mod[i] = VK_NULL_HANDLE; goto done; }
            ci[i].stage.module = mod[i];
        } else {
            inl[i].pNext = ((const VkShaderModuleCreateInfo*)ci[i].stage.pNext)->pNext;
            ci[i].stage.pNext = &inl[i];
        }
    }
    r = next(d, cache, n, ci, a, out);
done:
    for (uint32_t i = 0; i < n; i++) {
        if (mod && mod[i]) drop(d, mod[i], NULL);
        if (code) free(code[i]);
    }
    free(ci); free(mod); free(code); free(inl);
    return r;
}
#endif
